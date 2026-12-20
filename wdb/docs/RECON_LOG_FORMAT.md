# Recon log format (WDB_MODE=recon)

Every record is one line in the WDB log: `<mono ns> T<tid>/<thread> <LEVEL> <TAG> key=value ...`.
The thread id and name are the log prefix, so "thread" is not repeated in records. Values never
contain spaces except inside double quotes (`name="..."`, control characters and `"` replaced by `_`).
Lists are comma separated, `-` means empty, and `+N` at the end of a list means N more items not printed
(limits: 8 semaphores / command buffers / fences per list). Handles are `0x` hex.

Thread names are one token: whitespace and control characters in a thread name are replaced by `_` (`Job Worker` -> `Job_Worker`).

Log file: `layer-<name>-<pid>.log`. `<name>` is the basename of the `WDB_PROCESS` token that matched this process,
restricted to `[A-Za-z0-9._-]` (anything else becomes `_`, at most 64 characters), e.g. `layer-Darktide.exe-1234.log`; this
matters under Proton, where `/proc/self/exe` is `wine64-preloader`. Without a `WDB_PROCESS` match it is the basename of
`/proc/self/exe`, as before.

## Logger records and limits

Lines are written by one background thread (`wdb-log`) fed through a bounded lock-free ring; game threads never do I/O.

| Tag | Keys |
|---|---|
| `LOG_DROPPED` | `n=<count>` (WARN, from thread `wdb-log`, about once a second): lines dropped since the previous report because the ring was full |
| `LOG_TRUNCATED` | `max_mb=<n>` (WARN, once): the file reached `WDB_LOG_MAX_MB`; from here only `STATS` lines are written |
| `SIG_DEFER` | `result= where= signo= prev_flags= siginfo= onstack= wraps=` (INFO; at init, and when the wrapper around the application's SIGQUIT handler is re-installed at device / swapchain creation): ruling 47, every active mode; keys in MIRROR_LOG_FORMAT.md `SIG_DEFER` |

`WDB_LOG_MAX_MB` (default 1024, `0` = unlimited) caps the file. `WDB_RECON_SUBMIT_FRAMES` (default 1200, `0` = none) limits the
per-submit `SUBMIT`/`BATCH` (and `BIND_SPARSE`/`BIND_BATCH`) lines to the first N frames plus the `WDB_RECON_FRAMES` window; after
that only `FRAME_CMDBUFS`, `STATS`, `PRESENT` and `ACQUIRE` lines carry submit information (the aggregates still count every submit).
On exit the ring is drained with a bounded wait (200 ms).

`EXCEPTION where=<entry point> what="..."` (ERROR, at most 16 per process): the layer's own bookkeeping threw
and the call was forwarded unchanged.

Short names (stable for the life of the object, reused handles get a new name): semaphores `S<n>`,
fences `F<n>`, swapchains `SC<n>`, physical devices `PD<n>`, devices `D<n>`, queues `Q<n>` (per device;
`D<d>Q<n>` for device > 0), tracked images `I<n>`, swapchain images `SC<n>.<index>`.

Semaphore tokens: `S3:b` binary, `S3:t@120` timeline with value, `S3:?` type unknown (not created through
the layer); a trailing `/0x1000` is the stage mask (waits). Frame = number of vkQueuePresentKHR calls issued so far
(a present logs the frame it ends); commands recorded on other threads are tagged with the frame current at recording time.

## Setup

| Tag | Keys |
|---|---|
| `RECON` | `enabled cmds cmdbuf=interesting\|all\|off submit_frames=N frames=a-b\|- hide_policy hide_sparse hide=list probes=list` (config as parsed) |
| `INSTANCE` | `handle app app_ver engine engine_ver api flags layers=list exts=list pnext=[sTypes]` |
| `PDEV` | `id handle name type vendor device api driver_ver driver_name driver_info driver_id pci uuid luid_valid luid` |
| `PDEV_HEAP` | `pd idx size flags` |
| `PDEV_MEMTYPE` | `pd idx heap flags` |
| `PDEV_QFAM` | `pd idx count flags ts_bits granularity` |
| `PDEV_EXT` | `pd name spec policy=ALLOW\|HIDE\|LAYER_INTERNAL\|UNKNOWN\|UNREGISTERED` (unfiltered driver list) |
| `PDEV_GROUP` | `idx count subset_allocation pds=list` |
| `DEVICE_CREATE` | `pd flags queue_infos exts legacy_layers features pnext` (pd = the physical device the app picked) |
| `DEVICE_QUEUE_CREATE` | `idx family count flags priorities pnext` |
| `DEVICE_EXT` | `name policy hidden=0\|1` |
| `DEVICE_FEATURE` | `struct member origin=ext:<name>\|core:1.x\|unmapped policy hidden` (one line per enabled feature) |
| `DEVICE_CREATED` / `DEVICE_CREATE_FAILED` / `DEVICE_DESTROY` | `dev handle pd` / `res` / `dev frame` |
| `QUEUE` | `dev name family index flags handle` (first vkGetDeviceQueue/2 of a queue) |
| `HIDE` | `kind=ext\|feature\|feature_struct name where` (once per item). Members of `VkPhysicalDeviceVulkan1{1,2,3,4}Features` are cleared (`kind=feature`, `where` = that struct) when the extension they mirror is hidden |
| `HIDE_INCOMPLETE` | WARN, once per item: `kind=core_feature name where reason=no_source_extension_struct`. A `VkPhysicalDeviceVulkan1xFeatures` member that is enabled but cannot be mapped to an extension feature struct (e.g. `drawIndirectCount`), while a hidden extension was promoted to that core version |
| `HIDE_VIOLATION` | ERROR: the app enabled an extension hidden by WDB_HIDE; it was stripped from vkCreateDevice |

Config lines (untagged, every mode, before the process filter line): `config: <warning>` (WARN), `config: <note>` (INFO),
then, appended with config file sections (README.md "Config file sections"), one INFO
`config: process block [process <names>] (line N, matched '<basename>') applies` per block that applied, then one INFO
`config: NAME=value (env|file|process|default)` per known knob (`process`: set by a matching `[process ...]` block).

### Memory budget (`WDB_BUDGET_PCT`)

Only when `WDB_BUDGET_PCT` is set (1-100; recon mode, not the mirror overlay, which logs `MIRROR_BUDGET` itself): the heap
sizes and VK_EXT_memory_budget values the application sees are scaled exactly as mirror mode scales them (owner note 5: check that
the game runs with the reduced budget before any mirror run). Unset, recon does not touch the memory properties and logs none of
these lines. `PDEV_HEAP` always shows the driver's real sizes.

| Tag | Keys |
|---|---|
| `BUDGET src=config` | `pct` (once, at start-up). An invalid value is a WARN and nothing is scaled |
| `BUDGET src=props\|budget` | `pct heaps h<i>_real_size h<i>_size [h<i>_real_budget h<i>_budget h<i>_usage]`: what the application is shown against what the driver reports, for `vkGetPhysicalDeviceMemoryProperties*` (`props`: first four calls, then every 30 s) and the VK_EXT_memory_budget query (`budget`: at most every 2 s). The same fields as `MIRROR_BUDGET` |

## Objects

| Tag | Keys |
|---|---|
| `SEM_CREATE` | `name type=binary\|timeline initial handle pnext` |
| `FENCE_CREATE` | `name flags handle` |
| `SEM_DESTROY`, `FENCE_DESTROY` | DEBUG level |
| `SWAPCHAIN_CREATE` | `res sc handle flags surface min_images format colourspace extent layers usage sharing qfamilies transform alpha present_mode clipped old pnext` |
| `SWAPCHAIN_IMAGES` | `sc count images=SC0.0=0x..,...` |
| `SWAPCHAIN_DESTROY` | `sc presents` |
| `IMAGE_CREATE` | `name handle reason=swapchain_extent\|large_color format extent mips layers samples tiling usage flags pnext` (2D images equal to a swapchain extent, or COLOR_ATTACHMENT >= 1280x720) |
| `IMAGE_DESTROY` | `name` |
| `DEBUG_NAME` | `type handle [as=<short name>] name` (vkSetDebugUtilsObjectNameEXT, vkDebugMarkerSetObjectNameEXT) |

## Memory

`MEM_ALLOC dev mem size type heap props flags devmask dedicated=image:<name>|buffer:<h>|- pnext res` and
`MEM_MAP dev api mem type offset size flags placed ptr res` are logged per call while under 40/s each; above that they are
only counted. `MEM_TOTAL dev type allocs bytes frees freed_bytes live_bytes` every 5 s per changed type (and at device
destroy); `MEM_SUPPRESSED allocs maps` reports lines dropped by the limiter.

## Submission

(Past `WDB_RECON_SUBMIT_FRAMES` frames, outside the `WDB_RECON_FRAMES` window, `SUBMIT`/`BATCH`/`BIND_*` lines are not written; see above.)

`SUBMIT seq api q frame batches fence` heads each vkQueueSubmit / vkQueueSubmit2(KHR); one `BATCH` line per batch:

`BATCH seq i cbs [flags] waits=list signals=list cb_list=0x<cb>/r<rec>,... draws dispatches copies blits clears barriers renderings targets=<image>:<kinds>,...`

`cb_list` entries are `<command buffer>/r<recording sequence>` and match the `CMDBUF` line of that recording; the counters
are summed over the batch. `targets` lists tracked images touched (swapchain images are `SC<n>.<i>`), kinds joined by `+`:
`rt blit_dst copy_dst clear barrier to_present` (to_present = barrier to PRESENT_SRC_KHR). A non-success result adds
`SUBMIT_RESULT seq res` (WARN). `BIND_SPARSE` / `BIND_BATCH` (`buffer_binds opaque_binds image_binds waits signals`) likewise.
`SEM_SIGNAL sem res`, `SEM_WAIT any n sems timeout_ns res dur_us`, `FENCE_WAIT n all fences timeout_ns res dur_us` are
rate limited (200/s, but waits >= 2 ms are always logged). `QUEUE_WAIT_IDLE q res dur_us`, `DEVICE_WAIT_IDLE dev res dur_us`.
vkGetSemaphoreCounterValue is only counted (`sem_counter_calls` in STATS).

## Presentation

`ACQUIRE sc sem fence timeout_ns idx res dur_us outstanding frame`
`PRESENT frame q waits swapchains=SC0:<image index> results ids=<present ids> latency_us outstanding res dur_us pnext`
(`latency_us` = acquire to present of the first swapchain; `outstanding` = images acquired and not yet presented).

Display refresh (all read-only: recon enables no extension and makes no device change for these):

| Tag | Keys |
|---|---|
| `SURFACE_CAPS` | `pd surface api=caps\|caps2 res current_extent=WxH\|undefined min_extent max_extent min_images max_images` (the application's vkGetPhysicalDeviceSurfaceCapabilities{,2}KHR; `max_images=0` = no limit) |
| `SURFACE_PRESENT_MODES` | `pd surface res count modes=FIFO_KHR,MAILBOX_KHR,...` (the application's vkGetPhysicalDeviceSurfacePresentModesKHR, the call that returns the modes) |
| `DISPLAY_REFRESH` | `sc refresh_ns=<ns> hz res` or `sc refresh_ns=unavailable reason=display_timing_not_enabled\|no_entry_point` / `res=<error>`, once per swapchain after `SWAPCHAIN_CREATE` |
| `PRESENT_TIMING` | `sc why=periodic\|destroy present_mode extent presents samples median_ms p5_ms p95_ms p99_ms hz refresh_ns=<ns>\|unavailable` |

`SURFACE_*` lines are written only when the result for (query, physical device, surface) differs from the last one logged,
so polling the capabilities every frame adds no lines.

`DISPLAY_REFRESH` calls vkGetRefreshCycleDurationGOOGLE only when the application itself enabled `VK_GOOGLE_display_timing`
on that device (as listed in its `DEVICE_EXT` lines); otherwise `refresh_ns=unavailable`.

`PRESENT_TIMING` summarises the CPU time between successive vkQueuePresentKHR returns on one swapchain, over the last 1024
intervals (a fixed ring per swapchain, nothing allocated per present; intervals saturate at 4.29 s). `samples` = intervals in
the window, percentiles are nearest-rank, `hz` = 1000 / `median_ms`. It is written every 10 s for each swapchain that presented
since its previous line (emitted from the next submit/acquire/present, like `STATS`; not written while the window is empty) and
once at vkDestroySwapchainKHR (`why=destroy`, right after `SWAPCHAIN_DESTROY`). Read `hz` together with `present_mode`: with
`FIFO_KHR` (or `FIFO_RELAXED_KHR`) the pacing follows the display, so `hz` approximates the refresh rate when the game keeps up;
with `MAILBOX_KHR` or `IMMEDIATE_KHR` it is the uncapped present rate and says nothing about the refresh. A VRR display under
FIFO shows the rendered rate (up to the maximum refresh), not a fixed refresh. These lines are subject to `WDB_LOG_MAX_MB`
like any other non-`STATS` line.

## Command buffers

`CMDBUF cb rec draws dispatches copies blits clears barriers renderings targets dropped sc_touch=0|1` at
vkEndCommandBuffer (`dropped` = tracked targets beyond the 6 slots; `sc_touch=1` = a swapchain image is a target).
Which command buffers get a line is set by `WDB_RECON_CMDBUF`:

- `interesting` (default): only command buffers that write a swapchain image or a tracked large image (copy / blit / resolve /
  clear destination, or a beginRendering colour attachment; a barrier alone does not count), or that end while the current
  frame is inside `WDB_RECON_FRAMES`.
- `all`: every command buffer.
- `off`: no `CMDBUF` lines and no `FRAME_CMDBUFS` lines.

Unless `off`, one aggregated line per queue is emitted at each present (the line format of `CMDBUF` is unchanged in every mode):

`FRAME_CMDBUFS frame q submits cmdbufs draws dispatches copies blits barriers`

`frame` is the frame just presented; the totals cover everything submitted on `q` since the previous present (all submits, including
command buffers that got no `CMDBUF` line). Queues with no submits in the interval are omitted.
With `WDB_RECON_CMDS=1` and the frame inside `WDB_RECON_FRAMES=a-b` (inclusive; required, otherwise tracing stays off):
`CMD frame=<n> vkCmdXxx arg=value ...` for every vkCmd* (rendering of arguments is defined by src/generated/recon_cmds.h).

## Periodic

`STATS dt_ms frame presents fps submits acquires cmdbufs sem_counter_calls sem_waits sem_signals fence_waits queues=Q0:n,...
threads=T<tid>/<name>:n,... outstanding=SC0:n [host_sync_lines_suppressed]` once per second (emitted from the next
submit/acquire/present after the second elapses; there is no thread of its own). Counters are per interval.

## HUD lines

With `WDB_HUD` set (off by default) the log also carries `HUD_INIT`, `HUD_THREAD`, `HUD_DEVICE`, `HUD_SOURCE`,
`HUD_CONFIG`, `HUD_STATS` and `HUD_LAYER` lines, in recon and mirror mode alike: see `HUD.md`.
