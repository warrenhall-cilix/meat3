# WDB HUD

The WDB HUD shows what the GPUs and the layer are doing, inside the game. It is built in two parts:

- **HUD-1: statistics and logging.** A sampler thread reads the amdgpu sysfs files, the process's own DRM fdinfo (NVIDIA
  cards: NVML, "NVIDIA: NVML") and the layer's state, and logs `HUD_STATS` / `HUD_LAYER` lines.
- **HUD-2: the drawn overlay** (font8x8, public domain), on top of the same samples, drawn into the presented image of
  device A at the real present (see "Drawing").

Code: `src/layer/hud/` (`parse.{h,cpp}`: pure parsers; `sampler.cpp`: registry, device hooks, sampler thread, the overlay
batch; `layout.{h,cpp}`: the overlay's text layout, placement and glyph batch, pure; `color.{h,cpp}`: colour encoding,
pure; `render.cpp`: swapchain / present hooks and the Vulkan objects; `shaders/`: `hud.vert`, `hud.frag`, `build_hud.sh`;
`hud.h`: interface). Layer state comes from `mirror::hud_snapshot` (`src/layer/mirror/stats.cpp`, AFR state in its AFR block). Tests:
`tests/unit/test_hud_parse.cpp`, `tests/unit/test_hud_draw.cpp` and `scripts/test-hud-lavapipe.sh`.

## Knobs

| Knob | Default | Values |
|---|---|---|
| `WDB_HUD` | unset (off) | unset / `0` / `off`: off. `log`: `HUD_*` log lines only. `compact` (3 lines), `full` (about 44x15 cells): the drawn overlay plus the log lines. `1`: legacy alias of `compact` (kept for old launch lines; write `compact`) |
| `WDB_HUD_POS` | `top-right` | `top-right`, `top-left`, `bottom-left`, `bottom-right`, or `x,y` in pixels from the top-left corner |
| `WDB_HUD_SCALE` | `auto` | `auto` or `1`-`4` |
| `WDB_HUD_PERIOD_MS` | `500` | sampling period, `100`-`5000` ms. Log lines are written at most once a second whatever the period |
| `WDB_TEST_SYSFS_ROOT` | unset | testing: read `<root>/bus/pci/devices/<bdf>/` instead of `/sys/bus/pci/devices/<bdf>/` |
| `WDB_TEST_HUD_BDF` | unset | testing: the PCI address of a device the layer cannot query (`A=0000:03:00.0,B=0000:0a:00.0`; either part optional) |

A malformed value logs a `WARN` and uses the default (for `WDB_HUD`: off). The Stage 1 kit (`run_stage1.sh`) sets
`WDB_HUD=compact` explicitly on its mirror smoke steps and in the printed Darktide launch lines. `run_stage0.sh` is left
alone: its runs are the recon baselines that MangoHud already instruments, and they should not gain a sampler thread.

### Off means off (invariant H1)

With `WDB_HUD` unset or `0` the layer is exactly what it was without the HUD: no thread, no dispatch-table (`fwd`) change,
no change to what `vkGetDeviceProcAddr` returns, no extra entry points, no `HUD_` line. `scripts/test-hud-lavapipe.sh`
step 2 proves it (thread list, GDPA pointers, `SWAPCHAIN_CREATE` usage against the pre-HUD baseline) and step 3 shows
the recon log is unchanged.

### Swapchains

The swapchain usage the overlay needs (`COLOR_ATTACHMENT`) is decided at swapchain creation from the `WDB_HUD` value at
that moment (`hud::mode_now()`), and logged whenever it is added (`HUD_SWAPCHAIN ... usage_added=1`). A later change
never recreates a swapchain: a swapchain created while the HUD was not drawing stays without a HUD, and the first present
of it after drawing was switched on logs a one-time `WARN HUD_SWAPCHAIN ... hud=none reason=created_without_drawing`. With
`WDB_HUD` unset no swapchain is touched.

## Drawing (HUD-2)

### Where

Below recon and below the mirror, at the real present of device A (invariant H2):

- Non-mirror (recon or pass-through): at `vkCreateDevice` the HUD copies the next layer's device table into its own
  front table with `vkCreateSwapchainKHR`, `vkDestroySwapchainKHR` and `vkQueuePresentKHR` replaced, and points
  `DeviceData::fwd` at it; recon's hooks forward into the HUD. With recon off the layer's `vkGetDeviceProcAddr` returns the
  HUD's three entry points (only when `WDB_HUD` was not off at start: invariant H1).
- Mirror: `fwd` is unchanged; the mirror's swapchain and present commands (`src/layer/mirror/sync.cpp`) call out to the
  HUD with A's real (unwrapped) handles and A's next-layer table. Everything the HUD makes exists on A only; it never
  becomes a wrapped handle and never reaches B (B never draws or presents; `b_calls_after_degrade` is not touched).
- Recon logs what the application asked for (`SWAPCHAIN_CREATE usage=` is the application's usage) and its present;
  the HUD's submit is invisible to it.

### Swapchain creation (the application's thread)

When the HUD draws now, the swapchain gets `COLOR_ATTACHMENT` (`supportedUsageFlags` always includes it), unless the
device's HUD is disabled (`HUD_DISABLED`), or the swapchain is protected, uses
`VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT`, a shared present mode or `imageArrayLayers > 1`, or no queue
family of the device with `GRAPHICS` can present to the surface, or it is `CONCURRENT` without that family in its list
(then `mode=skip reason=...` and no usage added). A create that fails after the usage was added is logged too
(`reason=create_failed result=<VkResult>`). After the create:
the swapchain images, and per image a view (`imageFormat`), a framebuffer, a command buffer recorded once, a fence
(created signalled), a binary semaphore and a 16 KiB slice of one `HOST_VISIBLE | HOST_COHERENT` buffer (persistently
mapped, `VERTEX | INDIRECT`; the memory type comes from A's real memory properties through the instance table, not the
budget-scaled view). The render pass and pipeline are cached per device and format. Command buffers get the loader's
dispatch pointer through `pfnSetDeviceLoaderData` (captured from `VK_LOADER_DATA_CALLBACK` at `vkCreateDevice`). They are
recorded for the first of the device's queue families with `GRAPHICS` that can present to the surface. Per swapchain
also one barrier command buffer (all earlier commands and their memory writes before the overlay's colour output), used
for presents without wait semaphores.

The command buffer: a render pass with one attachment (`loadOp=LOAD`, `storeOp=STORE`, initial and final layout
`PRESENT_SRC_KHR`; dependency in `COLOR_ATTACHMENT_OUTPUT -> COLOR_ATTACHMENT_OUTPUT` with colour read / write, out to
`BOTTOM_OF_PIPE`), render area and scissor = the panel's rectangle widened to the render-area granularity (the rest of
the image is not loaded or stored: no decompression round trip there), a full-image viewport, the palette in push
constants, and `vkCmdDrawIndirect` from the image's slice:
one instanced quad per glyph cell, the 8x8 font a constant array in the fragment shader (no descriptors, no textures).
The colour write mask is RGB: the image's alpha is left alone. The panel background darkens what is under it (alpha
0.6, blended where the format supports blending, else opaque).

### The present path

`filter_present` (invariants H4, H5): the present's swapchains are looked up in an immutable table behind an atomic
pointer (rebuilt under the device's HUD mutex at each swapchain create / destroy; a replaced table is freed once no
present is looking at it), so the present path takes no lock and shares none with the sampler. The overlay goes on the
first HUD swapchain of the present (one fence per submit; more than 8 swapchains in one present: none). Hidden
(`WDB_HUD` switched to `log` or `0`), nothing published yet, or an empty panel: nothing is submitted and the image is
not touched. The image's fence is polled; when it has not signalled (the previous overlay of that image is still on
the GPU) nothing is drawn this frame. Otherwise: when the sampler has published a newer batch, it is copied into the
slice (a seqlock check; a torn copy draws nothing) and placed for this swapchain's extent; when the panel's rectangle
changed (the first draw, or `WDB_HUD` / `WDB_HUD_POS` / `WDB_HUD_SCALE`), the image's command buffer is re-recorded for
it; the fence is reset; then one `vkQueueSubmit` on the application's present queue waits for the application's wait
semaphores at `COLOR_ATTACHMENT_OUTPUT` (none: the barrier command buffer goes first) and signals the image's semaphore,
and the present goes down with a copy of its `VkPresentInfoKHR` (thread-local storage) that waits for that semaphore
instead; everything else, `pNext` included, is unchanged. A failed submit presents the original info and disables the
HUD on that device (`HUD_DISABLED reason=submit res=...`). A present on a queue family other than the recorded one
draws nothing (`HUD_SKIP`, once).

After the present (`after_present`): when it failed with anything but `SUCCESS`, `SUBOPTIMAL`, `OUT_OF_DATE`,
`SURFACE_LOST` or `FULL_SCREEN_EXCLUSIVE_MODE_LOST` (after which the spec still runs the present's semaphore waits) or
`DEVICE_LOST` (nothing runs again), the
HUD's semaphore may stay signalled: it is retired (destroyed with the swapchain) and the image gets a new one. After 8
replacements, or when a new one cannot be made, the swapchain's overlay is turned off (`WARN HUD_SWAPCHAIN ... hud=off`).

The sampler thread builds the overlay (layout, text formatting) and publishes it per device (double buffer plus
seqlock); the present thread never formats (invariant H6). It also keeps a ring of the last 256 present timestamps
(fps, frame time) and of the present path's cost.

### Layout

Cells are 8x10 pixels times the scale; `WDB_HUD_SCALE=auto` is `clamp(round(height / 720), 1, 4)` (2 at 1440p). The panel
sits at `WDB_HUD_POS` with a margin of one cell width (kept inside the image). At 2560x1440 the full panel is 704x300
pixels.

- `full`: a title line (`WDB mirror D0` and fps / frame time), a column per GPU (A, and B in mirror mode) with busy, gfx /
  umc activity, sclk / mclk, VRAM, edge / junction / memory temperature, power, fan and the process's own DRM usage (`=A`
  for B in same-device mode), then the layer block (mirror: topology, `b_exec`, host rung, dirty backend, B state and lag,
  degrade events, budget; recon: the budget).
- `compact`: three lines of a fixed width (30 cells; a value too wide for its field saturates, e.g. `>999`, so the
  panel never changes size with the values and the present path never re-records for it): one per GPU (busy, sclk, junction temperature, power, VRAM used), then fps and
  frame time (mirror: B's state; recon: a `recon budget` line before it).
- AFR (`WDB_MODE=afr`, both modes): the title reads `WDB afr D<n>`, and the AFR lines and the frame-owner strip follow at
  the bottom (below).

A missing value shows an em dash (font slot 0x7F). Colours: labels grey, values white, GPU headers cyan; B's state green
when healthy, yellow when degraded, red when lost; the junction temperature yellow from 95 C and red from 105 C.

### AFR: the AFR lines and the frame-owner strip

When the instance runs `WDB_MODE=afr`, the panel gains rows at its bottom (a fixed number, whatever the values and
whether AFR is on: the panel never changes size with them). `full` (44 x 20 cells in mirror same-device mode; 704 x 400
pixels at 2560x1440):

    AFR on pattern ab exec owner          (off: "AFR off <reason> pattern ab exec owner", the reason in yellow;
                                          "AFR - pattern - exec -" when the device has no AFR state)
    fps A 30.1 B 29.9                     frames presented per second that each device rendered
    handover 1.02/4.10 ms fail 0          B -> A handover per image, p50 / p99 since start; failures (yellow when > 0)
    cb skip A 50% B 50%                   of ALL command buffers submitted under an owner route (not render-only:
                                          transfer / compute ones both devices run count too), the share each device left out
    ############################################   the frame-owner strip

`compact` gains two rows (30 x 5 in mirror mode): `AFR on A 30 B 30 ho  4.10ms` (fps per device and the handover p99;
off: `AFR off <reason>`; no AFR state on the device: `AFR -`) and the strip.

The **frame-owner strip** has one cell per presented frame across the panel's width (44 frames in `full`, 30 in
`compact`), newest at the right: device A's frames cyan, B's green, and yellow for a frame the pattern gave to B that A had
to take (AFR off, or no proxy for the swapchain; `owner_forced_a` in `AFR_STATS`). Yellow does not by itself mean a
handover failed: when AFR never started (`AFR_INIT state=off`, e.g. `reason=hetero|record_only|no_host_mirror`) every
frame the pattern gives to B is yellow from frame 0; the AFR line's reason says which case it is. A cell is a solid 7x8 block, font slot
0x01 (blank in font8x8_basic, set by `shaders/build_hud.sh`), so neighbouring frames are one pixel column apart; a frame
not recorded yet is an empty cell. It is placed and scaled with the panel like any text. The strip is laid out by the
sampler like the rest of the panel, so it moves once per sampling period (100-500 ms), not per frame.

Sources: `mirror::hud_snapshot` fills the AFR fields of `hud::LayerSnap` (`afr_*`) from the device's AFR state (on / off
and the reason, pattern, exec) and `afr::stats()` (process-wide cumulative counters: frames per device, handovers and their
failures, the handover histogram, command buffers executed / skipped per device). The sampler turns the counters into
rates over about the last second (`layout::CounterWindow`). The owners come from `hud::note_frame_owner`, which AFR's
`end_present` calls once per present (for a deferred present: the present thread, right after the real present) with `kFrameOwnerA`, `kFrameOwnerB` or `kFrameOwnerForcedA`: one `fetch_add` on a
process-wide 64-bit counter and one relaxed store of a 16-bit entry (the owner and the counter's lap) into a 128-entry
ring. That is everything the AFR work adds to the present path: no lock, no allocation, no formatting, no thread-local
state, safe from any thread (the real present may run on a layer thread). The sampler copies the ring with relaxed loads;
a slot that was claimed but not yet written still carries the previous lap and is shown as no frame
(`layout::strip_from_ring`). With two AFR devices in one process the ring and the counters are shared.

### Colour

The palette is pre-encoded on the CPU per swapchain (`color.h`, unit-tested), from the format and colour space:

| Swapchain | `mode=` | Values written |
|---|---|---|
| UNORM format, `SRGB_NONLINEAR` | `unorm` | sRGB code values |
| `*_SRGB` format, `SRGB_NONLINEAR` | `srgb` | linear (the hardware encodes) |
| `A2B10G10R10` / `A2R10G10B10`, `HDR10_ST2084` | `pq` | sRGB -> linear -> BT.2020 -> nits (UI white = 200 nits) -> PQ (white = 0.58) |
| `R16G16B16A16_SFLOAT`, `EXTENDED_SRGB_LINEAR` | `scrgb` | linear BT.709, white = 2.5 (200 / 80 nits) |
| anything else | `unorm` | as `unorm`; logged once (`HUD_COLOR ... reason=unknown_colour_space`) |

### Budget

The present path's own cost (the HUD's work plus the driver's `vkQueueSubmit`) is the game's cost: the game is likely
CPU-bound. Target on RADV at 2560x1440: p50 <= 25 us, p99 <= 60 us. `HUD_LAYER` reports it each second
(`present_cpu_p50_us` / `present_cpu_p99_us`, and the submit alone as `present_submit_*`); `WARN HUD_BUDGET` is written
once when the p99 over a 10 s window exceeds 100 us. On lavapipe the submit renders on the CPU in the calling thread, so
its figures (hundreds of us) say nothing about RADV; the HUD's own share there is the difference, about 5-10 us.

### Limitations

- Only swapchains made through `vkCreateSwapchainKHR` get an overlay (not `vkCreateSharedSwapchainsKHR`), and only the
  first HUD swapchain of a present.
- Protected swapchains, shared present modes and array swapchains get none.
- A swapchain created while the HUD was not drawing never gets one (no recreation).
- A present on a queue family other than the one the command buffers were recorded for draws nothing.
- At most 32 application wait semaphores per present (more: no overlay that frame).
- The image's own fence gates the overlay: when the GPU is far behind, frames go without it rather than wait.
- A swapchain with `DEFERRED_MEMORY_ALLOCATION`, or `CONCURRENT` without the overlay's queue family, gets none.

### Invariants (HUD)

- H1. Off means off (above).
- H2. Below recon and the mirror: recon logs what the application did; the HUD's objects live on A only, created and
  used through A's next-layer table, never wrapped, never on B.
- H3. Swapchain usage is decided once, at creation, from the mode at that moment; `COLOR_ATTACHMENT` is logged whenever
  it is added; a swapchain is never recreated, and one made without the overlay keeps none (one WARN).
- H4. The present path does not block, allocate, format or do I/O once warm (one-time `HUD_SKIP` / `HUD_DISABLED` / WARN
  lines aside), takes no lock and shares none with the sampler (the swapchain table is read through an atomic pointer;
  the sampler reads atomic counters); it never waits for the GPU. Exceptions, all rare: re-recording an image's command
  buffer when the panel's rectangle changes, and replacing a semaphore after a failed present. AFR's `note_frame_owner` (one
  `fetch_add` and one relaxed store, from any thread) is the only present-path work the frame-owner strip adds.
- H5. The VkResult the application sees is the present's own, never the HUD's (the HUD can only add a
  `VK_ERROR_DEVICE_LOST` the driver returns); a failed HUD submit presents the original and disables the HUD.
- H6. Only the sampler formats; it publishes per device through a double buffer and a seqlock (every word copied with
  relaxed atomic loads and stores inside the sequence check: race-free, TSan-clean); a torn copy draws nothing.
- H7. Every HUD command buffer gets the loader's dispatch pointer (`pfnSetDeviceLoaderData`) before it is used.
- H8. Teardown: the HUD's device hook runs first in `vkDestroyDevice`; a destroyed swapchain's HUD objects are freed
  after the HUD's own fences (at most 2 s; leaked on timeout, never freed under the GPU); its semaphores go to a
  per-device graveyard (at most 64, oldest destroyed first, all at device destroy). Every HUD entry point is behind the
  exception firewall (invariant 16).

## Threads and cost

The game is likely CPU-bound: on its threads only the device hooks below, the swapchain create / destroy hooks and the
present path ("Drawing") run.

- `vkCreateDevice` (after recon and mirror): the device is added to the HUD registry; its PCI address is resolved once
  (below); the sampler thread starts with the first device.
- `vkDestroyDevice`: the HUD's hook runs **first**, before recon or mirror teardown, and removes the device from the
  registry under the registry mutex. The sampler holds the same mutex while it takes the layer snapshots, so it never
  reads the state of a device that is being torn down. No I/O happens under that mutex.

The sampler thread `wdb-hud` runs at `SCHED_BATCH` with nice 19 (set on its own tid). Not `SCHED_IDLE`: under full-core
load an idle-class thread can be starved indefinitely, and the sampler writes to the log ring; preempted between reserving
a record and committing it, it would stall the log writer and make the game threads' lines drop (the recon log's no-drop
rule), and preempted inside the registry mutex it would stall `vkDestroyDevice`. Under that mutex it only copies
(the device list and the layer snapshots); formatting and logging happen after it is released. The thread is created
with every signal blocked but the synchronous fault signals (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS), as are the
log writer, the uffd handler and the B `DeviceWaitIdle` helper, so process-directed signals (Wine's among them)
are delivered to the application's threads. It keeps the sysfs files open and reads each with one `pread` at
offset 0 into a stack buffer (sysfs regenerates the content on every read at offset 0); `pp_dpm_*` is read only when
`gpu_metrics` cannot give the clock. An NVIDIA card is read by a second, helper thread (`wdb-hud-nvml`, "NVIDIA: NVML")
so that a blocking NVML call never holds the sampler for more than its bounded wait. It pins the layer library (`RTLD_NODELETE`) so a `dlclose` by the loader cannot
unmap its code; when the library cannot be pinned there is no sampler (`HUD_INIT sampler=off reason=pin_failed`, no
`HUD_STATS`).

## Device to sysfs mapping

By PCI address (`<root>/bus/pci/devices/<bdf>/`, checked against `enumerate_gpus`):

| Mode | A | B |
|---|---|---|
| mirror | device A's identity (`VK_EXT_pci_bus_info`, from the B bring-up) | device B's identity; in same-device mode the same card as A |
| recon | `VK_EXT_pci_bus_info` through `vkGetPhysicalDeviceProperties2` of the instance table (the next layer's: nothing the application sees changes), only when the device supports the extension and the instance and device are Vulkan 1.1+ | - |
| fallback | `WDB_TEST_HUD_BDF` | `WDB_TEST_HUD_BDF` |

Recon devices are labelled by card in order of first appearance (`A`, `B`, ...). A device with no address gets
`bdf=-` and all sysfs fields `-`.

## Sources

| Field | First choice | Fall-back |
|---|---|---|
| `busy` | `gpu_busy_percent` | `gpu_metrics` `average_gfx_activity` |
| `vram_used_mib`, `vram_total_mib` | `mem_info_vram_used` / `mem_info_vram_total` | - |
| `sclk_mhz`, `mclk_mhz` | `gpu_metrics` `current_gfxclk` / `current_uclk` | the starred level of `pp_dpm_sclk` / `pp_dpm_mclk` (read only then) |
| `t_edge_c`, `t_junc_c`, `t_mem_c` | hwmon `temp*_input` by `temp*_label` (`edge`, `junction`, `mem`) | `gpu_metrics` `temperature_edge` / `_hotspot` / `_mem` |
| `power_w` | hwmon `power1_average`, else `power1_input` | `gpu_metrics` `average_socket_power` |
| `fan_rpm` | hwmon `fan1_input` | `gpu_metrics` `current_fan_speed` |
| `gfx_act`, `umc_act`, `throttle`, `link` | `gpu_metrics` only | - |
| `proc_*` | `/proc/self/fdinfo` of the process's own `/dev/dri` fds | - |

### gpu_metrics

Only `struct gpu_metrics_v1_3` is accepted: `format_revision` 1, `content_revision` 3, `structure_size` >= 120 and at
least `structure_size` bytes read. Fields are read with `memcpy` at fixed byte offsets (natural alignment, as the kernel
lays the struct out; no packed struct). All-ones (`0xFFFF`, `0xFFFFFFFF`, ...) means the ASIC does not report the field.

The offsets were derived from upstream `drivers/gpu/drm/amd/include/kgd_pp_interface.h` (`struct gpu_metrics_v1_3`,
`NUM_HBM_INSTANCES` = 4, no packing pragma) and are tied to a mirror struct by `static_assert(offsetof(...))` in the
unit test:

| Field | Offset | Field | Offset |
|---|---|---|---|
| `temperature_edge` / `_hotspot` / `_mem` | 4 / 6 / 8 | `current_gfxclk` / `_socclk` / `_uclk` | 54 / 56 / 58 |
| `average_gfx_activity` / `_umc_` / `_mm_` | 16 / 18 / 20 | `throttle_status` (u32) | 68 |
| `average_socket_power` | 22 | `current_fan_speed` | 72 |
| `energy_accumulator` (u64) | 24 | `pcie_link_width` / `_speed` (0.1 GT/s) | 74 / 76 |
| `system_clock_counter` (u64) | 32 | `firmware_timestamp` (u64) | 96 |
| `average_*clk_frequency` | 40-52 | `voltage_soc` / `_gfx` / `_mem` | 104 / 106 / 108 |
| | | `indep_throttle_status` (u64) | 112 |

Units as amdgpu fills v1_x for discrete GPUs: degrees C, percent, W, MHz, RPM. These are to be confirmed on the
RX 9070 XT from the `hud-fixtures/` capture of `run_stage1.sh`.

### fdinfo

`/proc/self/fd` is rescanned for `/dev/dri/*` links every 10 s (and when the set of cards changes); the matching
`/proc/self/fdinfo/<n>` files stay open and are re-read every cycle. Only `drm-driver: amdgpu` counts. Card: `drm-pdev`,
else the fd's character device through `<root>/dev/char/226:<minor>/device`. Each re-read checks `drm-pdev` again: an fd
number closed and reused for another card since the scan is credited to that card (or to none when it is not shown) and
triggers a rescan, never to the card cached for the number. Clients are deduplicated by
`drm-client-id`. Busy: the delta of `drm-engine-gfx` / `drm-engine-compute` (cumulative ns) over the interval, in percent
(raw in the log, so it can exceed 100 with several rings or clients; clamped to 0-100 for display); a counter that went
backwards contributes nothing for that interval; a new client counts from its second sample. VRAM: `drm-total-vram`, else
`drm-memory-vram` (`KiB`, `MiB` or no suffix). In mirror same-device mode A and B share the DRM client: B's `proc_*`
columns read `=A`.

### NVIDIA: NVML

A card whose PCI vendor (`<root>/bus/pci/devices/<bdf>/vendor`, read once when the card is first opened) is `0x10de`
is read through NVML instead of the amdgpu files and fdinfo, which it does not have (none of the amdgpu sources is
opened or logged for it). The amdgpu path is unchanged.

- **Loading.** `libnvidia-ml.so.1` is `dlopen`ed by soname (never linked, never `dlclose`d) by a helper thread of the
  sampler, `wdb-hud-nvml`, started at the first NVIDIA card (the same class as the sampler: `SCHED_BATCH`, nice 19, all
  but the fault signals blocked). Required: `nvmlInit_v2` and `nvmlDeviceGetHandleByPciBusId_v2`; every other entry point
  is optional (missing: that field is `-`, `reason=no_symbol`). No render, present or submit path ever calls NVML.
- **Bounded.** NVML calls can block (the driver's lock, a GPU that fell off the bus): only the helper makes them. Each
  sampler cycle posts one request (all NVIDIA cards in use) when the helper is idle and waits for the answer at most
  half a period (200 ms at most); a request still running is not replaced and not waited for again: its answer is
  taken by the first cycle after it arrives. A
  request unanswered for 2 s makes the source unavailable (`reason=timeout`) and the fields go to `-` by the staleness
  rule, while `HUD_STATS` / `HUD_LAYER` and the overlay keep their pace. NVML's own start (`nvmlInit_v2`, tens of ms) is
  inside the first request, so the first line or two can show `src=none`.
- **Matching.** `nvmlDeviceGetHandleByPciBusId_v2` with the card's address (`0000:01:00.0`): the same address the
  amdgpu path uses (device A, and device B when it is another card; a same-device B is A's card with `=A` process
  columns). A failed lookup is not retried (`reason=no_device_<error>`).
- **Degrading.** No library (pressure-vessel without the driver's NVML, a system without it): `reason=dlopen_failed`;
  a library without the two required entry points: `dlsym_<name>`; `nvmlInit_v2` failing: `init_<error>` (for example
  `init_driver_not_loaded`, `init_lib_rm_version_mismatch`, `init_no_permission`). These are final for the process.
  Error names are NVML's return codes in lower case (`not_supported`, `no_permission`, `gpu_is_lost`, ...; `err_<n>`
  for others). The kit's "unavailable:" summary (`run_stage1.sh` `hud_pv`) then reads `nvml:<reason>`.

| Field | NVML |
|---|---|
| `busy` | `nvmlDeviceGetUtilizationRates` `.gpu` (percent of the sample period in which a kernel ran) |
| `umc_act` | `nvmlDeviceGetUtilizationRates` `.memory` (percent of the period device memory was read or written) |
| `sclk_mhz`, `mclk_mhz` | `nvmlDeviceGetClockInfo` `NVML_CLOCK_GRAPHICS` / `NVML_CLOCK_MEM` |
| `vram_used_mib`, `vram_total_mib` | `nvmlDeviceGetMemoryInfo_v2` (`used` without the driver's reservation, as `nvidia-smi` shows it), else `nvmlDeviceGetMemoryInfo`; MiB truncated |
| `power_w` | `nvmlDeviceGetPowerUsage` (mW) |
| `t_gpu_c` (appended) | `nvmlDeviceGetTemperature` `NVML_TEMPERATURE_GPU` |
| `fan_pct` (appended) | `nvmlDeviceGetFanSpeed` (percent of the fan's maximum; 0 while a zero-RPM fan is stopped) |
| `proc_vram_mib` | this process's entry in `nvmlDeviceGetGraphicsRunningProcesses_v3` / `nvmlDeviceGetComputeRunningProcesses_v3` (in both: the larger, the same allocations); `-` when not listed (`reason=pid_not_listed`) or without a figure (`value_not_available`) |
| `gfx_act`, `t_edge_c`, `t_junc_c`, `t_mem_c`, `fan_rpm`, `throttle`, `link`, `proc_gfx_pct`, `proc_cmp_pct` | `-` (no NVML equivalent read) |

`HUD_SOURCE` for an NVIDIA card: `src=nvml` (the source as a whole: `ok`, or `unavailable` with the reasons above), then
one line per query on its first success or failure: `nvml_utilization`, `nvml_temperature`, `nvml_power`,
`nvml_clock_graphics`, `nvml_clock_memory`, `nvml_memory`, `nvml_fan`, `nvml_proc`.

The overlay: an NVIDIA column shows its one temperature and the fan in percent; the full panel's labels read `gpu C` and
`fan %` when every column is NVIDIA and keep the amdgpu labels (`edge/jct/mem C`, `fan rpm`) otherwise; compact shows the
GPU temperature where amdgpu shows the junction. The temperature turns yellow at 85 C and red at 90 C (GeForce cards slow
down at about 90 C; amdgpu's junction keeps 95 / 105 C).

Seen on the RTX 5080 (driver 615.78.08, `wdb_smoke present_static`, `WDB_HUD=1`), on the host and inside
pressure-vessel (SteamLinuxRuntime_sniper imports the driver's `libnvidia-ml.so.1`; the container shares the PID
namespace, so this process is found in the running-process list):

    HUD_STATS gpu=A bdf=0000:01:00.0 src=nvml busy=4 gfx_act=- umc_act=1 sclk_mhz=2902 mclk_mhz=17301 vram_used_mib=867 vram_total_mib=16303 t_edge_c=- t_junc_c=- t_mem_c=- power_w=39.9 fan_rpm=- throttle=- link=- proc_src=nvml proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=26 stale_ms=0 t_gpu_c=23 fan_pct=0

with `nvidia-smi` at the same second: 3 %, 23 C, 35.06 W, 2887 / 17301 MHz, 868 / 16303 MiB, fan 0 %, `wdb_smoke` 26 MiB.

### Staleness and failures

A field keeps its last value for max(2 s, 3 x period), then shows `-`. `stale_ms` is the age of the oldest value still
shown (`-` when none is). A card whose sysfs directory disappears has its fds closed (`src=none`) and is re-opened when it
comes back. The first failure of each source on each card logs one `HUD_SOURCE ... state=unavailable reason=...`; the
first success logs `state=ok`.

## Log lines

Missing values print as `-`. `HUD_STATS` and `HUD_LAYER` are exempt from the `WDB_LOG_MAX_MB` cap like `STATS`: they are
at most one line per card and device per second (about 1 KiB/s), and the end of a long session is where they matter.
The other `HUD_*` lines are one-off and are not exempt.

| Record | Fields |
|---|---|
| `HUD_INIT` | `mode` (log, compact, full) `draw` (none, overlay) `pos scale period_ms sysfs_root reload` (the WDB_CONFIG path or -); at the first device, only when the layer library could not be pinned: `sampler=off reason=pin_failed` |
| `HUD_THREAD` | `started sched=batch\|other nice=19\|0 period_ms` |
| `HUD_DEVICE` | mirror: `dev mode=mirror a_bdf b_bdf via same_device`; recon: `dev mode gpu bdf via` (`via`: mirror_identity, pci_bus_info, WDB_TEST_HUD_BDF, none) |
| `HUD_SOURCE` | `gpu bdf src state=ok\|unavailable [reason]`; `src`: gpu_metrics, gpu_busy_percent, mem_info_vram_used, mem_info_vram_total, pp_dpm_sclk, pp_dpm_mclk, hwmon_temp_edge, hwmon_temp_junction, hwmon_temp_mem, hwmon_power1_average, hwmon_power1_input, hwmon_fan1_input, fdinfo (`clients` on ok); NVIDIA cards: nvml, nvml_utilization, nvml_temperature, nvml_power, nvml_clock_graphics, nvml_clock_memory, nvml_memory, nvml_fan, nvml_proc ("NVIDIA: NVML") |
| `HUD_CONFIG` | `source=reload hud pos scale`, after a live reload changed something |
| `HUD_STATS` | `gpu bdf src=metrics\|sysfs\|none busy gfx_act umc_act sclk_mhz mclk_mhz vram_used_mib vram_total_mib t_edge_c t_junc_c t_mem_c power_w fan_rpm throttle=0x<8 hex> link=x<width>@<GT/s> proc_src=fdinfo\|none\|=A proc_gfx_pct proc_cmp_pct proc_vram_mib stale_ms`; an NVIDIA card: `src=nvml\|none`, `proc_src=nvml\|none\|=A`, and appended after `stale_ms`: `t_gpu_c fan_pct` (amdgpu lines do not carry them) |
| `HUD_LAYER` | `dev=D<n> mode=recon\|mirror\|afr topo b_exec host_rung dirty b_state degrade_events b_lag_p50_us b_lag_p99_us budget_pct hud_draw present_cpu_p50_us present_cpu_p99_us present_submit_p50_us present_submit_p99_us presents hud_swapchains fps`, then (appended) `afr=on\|off afr_off_reason afr_pattern afr_exec afr_fps_a afr_fps_b afr_handover_p50_ms afr_handover_p99_ms afr_handover_fail afr_a_skip_pct afr_b_skip_pct afr_strip` |
| `HUD_SWAPCHAIN` | at each `vkCreateSwapchainKHR` while the HUD is on: `dev sc format cs extent images usage_added=0\|1 mode=unorm\|srgb\|pq\|scrgb family`, or `images=- usage_added mode=skip reason=` (not_drawing, disabled, protected, deferred_memory_allocation, shared_present_mode, array_layers, no_graphics_queue, concurrent_family, or what failed: no_loader_data_callback, images, pipeline, command_pool, buffer, memory_type, memory, bind, map, view, framebuffer, command_buffer, loader_data, fence, semaphore, record, exception). `WARN HUD_SWAPCHAIN dev sc hud=none reason=created_without_drawing` once per swapchain, at its first present after drawing was switched on. `HUD_SWAPCHAIN dev sc=- format extent images=- usage_added=1 mode=skip reason=create_failed result=<VkResult>`: the create failed after the usage was added. `HUD_SWAPCHAIN dev sc semaphore_replaced present_result` (once per device) and `WARN HUD_SWAPCHAIN dev sc hud=off reason=semaphore\|record res`: after a failed present / a failed re-record |
| `HUD_COLOR` | once: `format cs mode=unorm reason=unknown_colour_space` |
| `HUD_SKIP` | once per device and reason: `dev reason=queue_no_graphics family`, `queue_family family recorded_for`, `queue_unknown`, `swapchains_per_present count`, `wait_semaphores count` |
| `HUD_DISABLED` | WARN, once per device: `dev reason=submit\|reset_fence res=<VkResult>` |
| `HUD_BUDGET` | WARN, once per device: `dev present_cpu_p99_us limit_us=100 window_s=10 presents` |

`HUD_STATS src`: `metrics` when `gpu_metrics` was parsed this cycle, `sysfs` when not, `none` when the card's directory is
not there; for an NVIDIA card `nvml` while NVML's last answer is not stale, else `none`. `HUD_LAYER`: recon fills `mode` and `budget_pct` only (100 unless `WDB_BUDGET_PCT` scales it); mirror fills
everything from the mirror device (topology, `b_exec`, host rung, the dirty backend (`none` for `direct_a`), B's state,
degrade events, B lag percentiles (`-` before the first sample), budget percentage). `hud_draw` is the HUD mode as of now.
The `present_*` fields cover the presents that drew an overlay since the previous line (`-` and `presents=0` when none);
`hud_swapchains` counts the device's swapchains with an overlay (`-` with no drawing state); `fps` is over the last second
of presents. The `afr*` fields are the AFR lines' values ("AFR: the AFR lines and the frame-owner strip"), all `-` outside
`WDB_MODE=afr`: `afr_off_reason` is `none` while on (the `AFR_OFF reason=` names otherwise); `afr=- afr_off_reason=-`
(with `afr_pattern=- afr_exec=-` and no rates) when the device has no AFR state (no mirror device state for it);
`afr_*_skip_pct` counts all command buffers submitted under an owner route, not only render ones; `afr_fps_*` and
`afr_*_skip_pct` are over about the last second (`-` before two samples, or with no command buffer submitted under an
owner route, e.g. `exec=both`); the handover percentiles (ms, 3 decimals; power-of-two bucket edges as in `AFR_STATS`) and
`afr_handover_fail` are since start; `afr_strip` is the strip's newest 44 frames, oldest first: `a`, `b`, `f` (the
pattern's B frame that A took) or `.` (none). Fields are only ever appended to this line.

Examples (fake sysfs on lavapipe, mirror same-device):

    HUD_STATS gpu=A bdf=0000:03:00.0 src=metrics busy=91 gfx_act=87 umc_act=34 sclk_mhz=2510 mclk_mhz=1258 vram_used_mib=4096 vram_total_mib=16368 t_edge_c=54 t_junc_c=70 t_mem_c=66 power_w=230.0 fan_rpm=1600 throttle=0x00000004 link=x16@16.0 proc_src=none proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=- stale_ms=0
    HUD_STATS gpu=B bdf=0000:03:00.0 src=metrics busy=91 ... proc_src==A proc_gfx_pct==A proc_cmp_pct==A proc_vram_mib==A stale_ms=0
    HUD_LAYER dev=D0 mode=mirror topo=SameShared b_exec=full host_rung=shadow dirty=fullcopy b_state=healthy degrade_events=0 b_lag_p50_us=- b_lag_p99_us=- budget_pct=50 hud_draw=log

## Live reload

Every cycle the sampler checks the modification time, change time and size of the `WDB_CONFIG` file (when `WDB_CONFIG` was given in
the environment) against the baseline it took when it started and, when it changed, re-reads only `WDB_HUD`, `WDB_HUD_POS` and `WDB_HUD_SCALE` from it. Environment
variables still win over the file. A knob no longer set anywhere returns to its default; a malformed value keeps the
current one and logs a `WARN`. The period, the sysfs root and the test addresses are not reloadable. The re-read applies
the same ownership and permission rule as the read at start (README, `WDB_CONFIG`): a file that is now refused logs
`HUD_CONFIG reload: WDB_CONFIG file '<path>' refused: <reason>; keeping the current settings` and changes nothing
(once per reason). A `chmod` or `chown` that fixes the file changes its change time, so the next cycle re-reads it.

- Switching to `0` at run time pauses the sampling and the `HUD_*` lines; the thread stays (idle) and resumes when the
  file switches the HUD back on.
- **A process that started with the HUD off has no thread and no hooks**, so a later change of the file cannot turn the
  HUD on: restart the game with `WDB_HUD` set.
- Moving between `log`, `compact` and `full` changes `hud_draw` at once, and what is drawn within one sampling period;
  for drawing, the swapchain rule above applies (`log` hides the overlay of an existing HUD swapchain, `full` / `compact`
  show it again).
