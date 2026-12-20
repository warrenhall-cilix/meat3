# Stage 2b rulings, addendum 4 (2026-11-18, after the first Direct3D 12 runs and the mismatched pair)

## 41. Automatic dependency synchronisation must not depend on seeing reads

The dependency recon cannot see reads made through descriptors when the application indexes a large descriptor array
in the shader (vkd3d-proton does this for every Direct3D 12 game; the recon's own line says `blind=descriptor_reads`).
A temporal history that is written as a render target in one frame and only sampled in the next is then never seen
being read, and `WDB_AFR_DEPSYNC=auto` would not select it: device B's frames would be wrong in exactly the games the
feature exists for. Ruling: when the recon reports that it is blind to descriptor reads in a process, automatic
selection switches to a conservative rule that needs no read to be seen: at a change of frame owner, an image written
during the outgoing owner's frame is synchronised UNLESS the learning window showed that every later frame's first
visible access to it is a full overwrite (a clear, a load operation that discards, a whole-image copy into it). An
image that some later frame leaves untouched, or first touches by anything other than a full overwrite, is treated as
read. The cost is transfers that were not needed (an image written every other frame and never read); the audit
(`WDB_AFR_AUDIT`) measures whether the choice was right in either direction, and the frozen profile lines written at
exit let a user trim it. The rule is reported in `AFR_DEP_INIT` / `AFR_DEP_AUTO` (`rule=reads|conservative`).

## 42. Address replay across drivers is tried once, on a mismatched pair only, with RADV as device B

Direct3D 12 needs device B's buffers at device A's addresses. On a mismatched pair with separate address spaces the
layer may try it behind a test knob (`WDB_TEST_XREPLAY=probe`, off by default): only when the pair is a test-mode
pair, the topology is TwoCard, both devices report the capture / replay feature, and device B is RADV (it refuses
cleanly); device B is given device A's device address for the block; the probe runs once per process and compares
both of B's addresses with A's exactly. Any refusal, then or later, is today's fallback (B records only). The probe
never runs with NVIDIA's driver as device B.

## 43. Images that are only presented are not synchronised by the conservative rule

Under the conservative rule (41) vkd3d-proton's own back buffers (ordinary images that it copies to the real swapchain
image at present) look like "written, then untouched in the next frame" and would be selected: one full-resolution
image per change of owner for nothing. Ruling: an image whose contents were copied or blitted into a presentation
image in the frame that wrote it is a "presented image"; the conservative rule does not select it unless a later frame
is SEEN reading it. The risk (a game that samples its previous back buffer through a descriptor under a sequential flip
model) is accepted and is what the audit exists to catch; `WDB_AFR_DEPSYNC_PRESENTED=sync` forces the old behaviour.

## 44. The conservative rule is the default of automatic selection, on every device

The recon never sees a read made through a descriptor, in any binding form (its own line has always said
`blind=descriptor_reads`): not only bindless arrays (vkd3d-proton) but also the small per-draw sets DXVK and native
engines use. A history that is rendered in one frame and only sampled in the next is invisible to `rule=reads`
everywhere; the three original test scenes passed only because each also reads its history in a visible way (a blit,
a blend that loads). Ruling: `WDB_AFR_DEPSYNC=auto` uses the conservative rule (41) from the first frame on every
device, together with what the recon does see; "blind" is no longer a condition. `rule=reads` remains as a test knob
only. The cost is over-selection, bounded by ruling 43 (presented images), by the learning window (images always
overwritten first are dropped) and measured per game by the measure-only run.

## 45. Smoothness on two separate devices: what was measured, and the direction

Measured on a real pair (RTX 5080 as A on NVIDIA's driver, an integrated GPU as B, per-device load calibrated to equal
frame times; 4 sweeps x 12 configurations x 3 runs, true on-screen timing): alternate frames nearly double the frame
rate (about 1.95 x mirror) but reach the screen IN PAIRS in every configuration (on-screen alternation 1330-1987 per
mille). The "image" policy at depth 3 (ruling 35's candidate) is REFUTED on this pair: it evens the releases and not
the screen, and adds 8-22 ms of age to A's frames. Mechanism: B's frame k is ready just after A's frame k+1 was
kicked; everything the layer then submits on A (copy-in, and on this driver apparently the present too) waits behind
A's in-flight frame, so B's image completes together with A's next frame; and the application, throttled by the
deferred queue, is released in pairs, which locks the two devices in phase.
Direction (to be settled by experiment, in this order):
(a) AMD first, because it is the target: on RADV a second queue is not serialised behind the graphics queue (probe on
    the reference machine). The same sweep on the RX 9070 XT + integrated GPU pair with the layer's own present queue
    decides whether copy-in and present can land mid-frame there and give an even cadence with release pacing.
(b) Serialised drivers (NVIDIA): no hold on a busy queue can help if presents are serialised too. Candidates are
    display-side: a FIFO present mode (the display paces a pair across two refreshes), and scheduled presents
    (VK_EXT_present_timing target times issued while the queue is still free). Whether a bare present of a complete
    image is delayed by a backlog is the first thing to measure.
(c) The default stays `release` / depth 2 / application queue until (a) or (b) shows something better on screen.
The pacer's GPU-bound test (1100 per mille) is seldom met under AFR on a real pair (the pacer rarely metered under the
default): its inputs are to be re-examined with the pair's data.

## 46. The own present queue is the default on RADV (ruling 34 amended)

Measured on the reference RX 9070 XT (Mesa 26.2.4): a full-size copy on the second queue family does not wait behind
the graphics backlog (0.34 ms behind 28.6 ms, three runs; no cost to the backlog), and in the GPU-bound sweep the own
queue brings on-screen alternation from 454-2009 per mille to 27-119 and halves the on-screen frame age, at an
unchanged frame rate (one card as both devices: it shows device A's queue scheduling, not two-card parallelism).
Ruling: `WDB_AFR_PRESENT_QUEUE=auto` resolves to `own` when device A's driver is RADV and A has a queue family other
than the application's that supports transfer and can present to the surface; on NVIDIA's proprietary driver (measured
serialised) and on every unmeasured driver it stays `app`. The per-swapchain fallback to `app` stays. To be rechecked
on a pair of physical devices with A on RADV.

## 47. A thread that is ended inside the layer must not abort the process (ruling 33 completed)

On RADV the test that ends a thread inside a layer call the way Wine does (a signal handler calling pthread_exit) still
aborts often (6 of 6 under isolation): the signal lands on a non-call instruction of a layer frame that has cleanups,
or the thread sits in a libc lock. Unwind-table tricks cannot cover every instruction. Ruling: the layer DEFERS the
thread-ending signal while a thread is inside a layer critical section: a thread-local depth counter set by the entry
guards; a chained handler for the signal Wine uses that, when the counter is non-zero, records "pending" and returns;
the guard's exit re-raises it for the thread once the counter returns to zero. Blocking driver calls made by the layer
(waits, presents) are left interruptible (counter dropped around them; those frames are already unwind-transparent).
The handler chain respects whatever the application installed before or after the layer. The cost per call is one
thread-local increment and decrement. Proven when the thread-exit scenario and the Proton exit rows show no abort in
many runs on both drivers.

## 48. Host memory shared between two cards: a GPU-side dma-buf probe, and host pointers without exact flags

Measured on two AMD devices (RX 9070 XT + integrated GPU, one driver): the CPU cannot touch device B's mapping of a
dma-buf exported by device A (SIGBUS at every size, type and direction); every GPU path through the same import works.
The layer's probe did that CPU read inside the application's vkCreateDevice and would have crashed every game on two
cards; it now reads in a forked child (fixed), and the result is "dma-buf: no", so the mirror falls to the host-pointer
rung, which in turn never matched (RADV offers host-pointer imports only into a cached type, the rung demanded exact
flags): upload memory ended up SHADOWED (dirty tracking and write-back on every submit). Ruling:
(a) the dma-buf host rung is probed through the GPU when there are two physical devices: device B copies its import
    into a buffer it owns and the layer compares that; the CPU never touches the import. The rung needs nothing else
    from the CPU on B (the application maps A's memory only). When the GPU-side probe passes, dma-buf is the preferred
    rung: device A's allocation stays exactly what the application asked for.
(b) the host-pointer rung may import into a memory type whose flags differ from the requested type only by HOST_CACHED
    (on either device), when no exact type exists; never across classes.
(c) the statistics say per process how many upload allocations were shared, by which rung, and how many were shadowed.

## 49. The frame handover between two cards: use the direct route and remove the fixed wait

Measured on the same pair at 2560x1440: the layer's handover costs 2.9 ms per frame (about 2.1 ms of it waiting),
while the standalone benchmark moves the same frame in 0.86 ms end to end when device A reads device B's exported
buffer directly. Ruling: the transport's choice of route and its waits are re-examined on a pair of physical devices:
the route is chosen by measurement at device creation among those the self-test proves (B exports and A copies from
it directly; A exports and B writes into it; the system-memory staging used today), and the handover's waits (the
fence wait on B, the wake-up of the present thread, the copy-in submit) are timed leg by leg and the avoidable part
removed. The target on two discrete cards is a handover within twice the bus time of the frame.

## 50. The frame transport must not make device A wait for device B's later work; ruling 46 is conditional on it

Measured on two physical AMD devices (RX 9070 XT as A, integrated GPU as B, RADV on both), 294 runs: with the
transport's dma-buf route (B exports, A imports and copies) device A's copy of B's frame k completes only when B's
NEXT frame has finished rendering (copy-in 10.5 ms behind a 0.3 ms-old image; B's frames reach the screen 22 ms old
against A's 11 ms), on either present queue. With the host-pointer route the copy completes 0.44 ms after B's render
and the own present queue then gives an on-screen alternation of 150-190 per mille (app queue: 637-659; one device
alone: about 30) at no cost in frame rate and with equal p99. On the dma-buf route the own queue is a regression
(-13 to -18 per cent frame rate, worse tail). The likely mechanism is implicit synchronisation on the shared buffer
(B's every submission leaves a fence on it that A's driver waits for); it is to be proven, not assumed.
Ruling:
(a) a transport route is acceptable on two physical devices only if a copy on the consumer does not wait for the
    producer's unrelated later work (and, for a route the producer writes into, the producer's write does not wait
    for the consumer's in-flight frame). The self-test at device creation measures this for each proven route (a
    long unrelated job on the other device, a copy timed against it) and the route is chosen as the fastest one that
    does not block; a blocking route is used only when nothing else works, and the log says so.
(b) ruling 46 is amended: WDB_AFR_PRESENT_QUEUE=auto resolves to "own" on RADV only when the chosen route does not
    block (or the two devices are one physical device); otherwise "app".
(c) the product default on RADV is then: pace auto, policy release, depth 2, own queue. The image policy at depth 3
    is not the default anywhere (least paired on a blocking route, worse tail; unnecessary on a non-blocking one).
(d) vsync-locked presentation (FIFO) is even in every configuration and is the documented fallback for a pair that
    cannot be made even otherwise, at 80-94 ms of on-screen age at depth 2-3 on a 75 Hz output.

## Outcomes of rulings 48-50 (measured on the RX 9070 XT + integrated GPU pair, 2026-11-18)

- The mechanism is proven (tools/probes/isync_probe, hostshare --cross-sync): between two amdgpu devices, a device
  that has IMPORTED the other's dma-buf waits, in every submission it makes, for every job the exporter has in
  flight, whether or not the submission touches the shared buffer. Nothing in user space removes it (per-slot memory,
  exporting from the consumer, VRAM export, opaque fd, the sync-file ioctls: all tried). A host allocation imported
  by both devices does not block.
- 48: on two physical devices game upload memory is shared by HOST POINTER (cached import when no exact type
  exists); the dma-buf host rung is never used there (forced, it halves the frame rate: 78.8 against 167.9 fps).
  Memory in the ReBAR class and memory allocated with a device address (every DXVK / vkd3d-proton upload heap) stays
  shadowed.
- 49: the direct transport routes are not built: both block. The 2.1 ms of handover waiting was the implicit
  synchronisation; on the host-pointer route a 2560x1440 handover is about 1.3 ms against 0.71 ms of bus time.
- 50: built. The self-test measures blocking between two physical GPUs; auto picks host pointer and, on RADV, the
  own present queue (present_queue_why=auto_radv_nonblocking). With no overrides: on-screen alternation 151-199 per
  mille (old default 895-1422; one device about 30), p95 4.0-6.75 ms, p99 equal or lower, frame rate equal (-3 per
  cent at 1440p), device B's on-screen age 12 ms instead of 21-23 ms, device A's time per frame 7.1 ms instead of
  11.1 ms.

## 51. The remaining pairing: a half-period offset between the two devices' frame starts, behind a knob

With the default of ruling 50 the two devices' images still complete in pairs (the application, throttled at depth
2, starts A's frame k and B's frame k+1 within half a millisecond) and only the pacer's hold spaces the releases:
about 160 per mille remains, with an occasional release slipping a whole period (p99 two periods). Depth 3, the
image policy and the latency gates do not break the lock. Ruling: the layer may delay the start of ONE device's
frames by half the measured pair period (at the same gate the latency modes use: the application's acquire or
present return for that device's frame), so the two devices run half a period apart and their images complete
evenly; the pacer then has little to hold. WDB_AFR_PHASE=off|half|<per mille of the period>, default off until two
equal cards have been measured; the offset follows the pacer's measured period, is dropped whenever the pacer is
not GPU-bound or the pattern is not ab, and is bounded (never more than one period, never accumulating). It is
judged by on-screen alternation, p95 / p99 and on-screen age per device against the default.

## 52. meat3 may hold both cards' clocks up while the Baconator is on

Measured: under alternate frames the display card idles part of each period and its core clock drops about 17 per
cent (3050 to 2540 MHz; busy 69 per cent), which costs the same in time per frame and would cap the gain of two
equal cards near 1.6 times at light load. The layer cannot change that; meat3's root daemon can. Ruling: an
experimental option on the Baconator page, off by default: while the master switch is on, the daemon sets each
participating AMD card's performance level to the highest (the amdgpu sysfs control), remembers what was there and
restores it when the switch goes off, when the option is cleared, and when the daemon stops or crashes on restart;
it never touches a card that is not part of the pair, never a non-AMD card, and refuses when the control is absent.
Its effect is measured on the day (clock and busy per card, frame rate with and without).

## 53. Device A by default is the discrete card that drives a display (amends ruling 38)

On two identical cards the kit's stage 3 chose the card with connected display connectors while the layer and meat3
chose the firmware's primary adapter (boot_vga); when those differ a game started from meat3 renders on the card
without the monitor and every frame crosses to the other card once more. Ruling: without WDB_GPU_A, among several
discrete GPUs the order is: the one with connected display connectors (the most, if both have some); then the boot
display device; then the lowest PCI address, with a warning. The layer, meat3 (daemon, GUI, CLI) and every kit script
use this one order and say in their log or status line which rule decided.

## Outcomes of rulings 51-53 (2026-11-18)

51 (branch w6-phase, b4484d7; measured on the RX 9070 XT + integrated GPU pair, 189 runs). `WDB_AFR_PHASE` is built
behind its knob and stays `off`. No setting brought on-screen alternation under 100 and none beat the default: default
157-174 per mille; `half` 253-483 with up to 20 per cent of the frame rate lost; start spacing
(`WDB_TEST_AFR_PHASE_MODE=space`) 196-372 at no cost in frame rate. Cause on this pair: the application has one
thread, so a held start moves the pair as a whole; and the two devices' frame times are unequal (A 5.8-8 ms, B
11.4 ms), so even starts do not give even completions. It is the pacer, not the offset, that produces the default's
160. To re-measure on two equal cards, in this order: `space` against the default; `half`; FIFO on the 165 Hz output.
Two findings carried forward as work, not rulings: the completion time the layer has for A's frames is bounded by the
in-order present thread (so the phase signal is weak), and the pacer's service estimate for A (5.7 ms) disagrees with
what A's frames take (11.0 ms).

52 (branch w6-clocks, 9c5ec4c; this Mac only). Built as ruled, with one mechanism:
`power_dpm_force_performance_level=high` on the cards of the pair, the previous level saved to
`/run/meat3/clock_hold.json` before the first write and restored exactly; a card set to `manual`, already at
`high`, or carrying meat3's clock pin is left alone; a level changed by someone else while held is left and not
restored over. `meat3-baconator hold-clocks on|off`; status shows level, sclk and busy per card. Proven against fake
sysfs trees only: the effect and its cost in idle power and noise are measured on the day.

53 (branch w6-pick-a, 51a0770; in join-f fe0c02a). One order in the layer, meat3 and the kit: most connected display
connectors, then boot_vga, then lowest PCI address; rule name `connected_display`; VRAM is no longer part of the
kit's order. The layer is held to the shared table by recorded expectations in its unit test, the kit and meat3 by a
cross-check over 11 fake trees.

## 54. Without a profile, a game's cross-frame images are synchronised: `WDB_AFR_DEPSYNC` defaults to `auto`

Measured (kit fe0c02a on the RX 9070 XT + integrated GPU pair, three Proton versions): a Direct3D 12 program that
reads a history target shows wrong pixels at frame 9 under exec=owner with the default `off`, 3 of 3, and is exact
(30 of 30 readbacks) with `auto`. Nearly every current game carries history (temporal anti-aliasing, upscalers,
exposure). A wrong picture is the worse failure on a first run than a slower one. Ruling: the default becomes `auto`
in the layer and in meat3 (page, CLI, per-game profile default); `off` stays selectable and is what a game with a
complete profile or no history uses for speed. The cost of `auto` (per image, at 1440p and 2160p, per frame and in
frame rate, with and without history) is measured on the pair and written beside the knob; if it is large, the
overlapped, GPU-waited copy of ruling 37 is the next build. Benches that test the `off` behaviour say `off`
explicitly. The kit's Direct3D configurations follow the default and keep one named negative control.

## 55. Vsync is the owner's choice: a present-mode override, default "the game decides"

The owner asked for an explicit no-vsync option. Until now the layer left the present mode to the application.
Ruling: `WDB_VSYNC=app|off|on`, default `app`. `off` asks for IMMEDIATE, then MAILBOX if the surface does not offer
it, else leaves the application's mode with one WARN; `on` asks for FIFO. The override covers the swapchain's create
info, the list of modes of VK_EXT_swapchain_maintenance1 and the per-present mode switch (DXVK and vkd3d-proton switch
vsync that way), and it is applied only when the layer is active for the process. The chosen and the effective mode
are logged at swapchain creation. meat3 carries it as a setting of the Baconator page (Vsync: game decides / off /
on), in the CLI and per game. The day measures both: off (on-screen alternation 150-200 today) and on (30-44).

## Outcomes of ruling 54 and of the handover question (round h, 2026-11-18)

- Ruling 54 is built (w7-depdefault 9928dde): `auto` is the default in the layer and in meat3 and does nothing in
  mirror mode, with exec=both, with AFR off or without a transport. Direct3D 12 history is exact with the default.
- Its cost on the RX 9070 XT + integrated GPU pair is large: afr_gamelike loses 53 / 59 / 68 per cent of its frame
  rate (no history / one history image / five cross-frame images), the same at 1440p and 2160p. Two causes: the
  integrated GPU copies at about 10 GB/s (1.5 ms per 1440p image), and the conservative rule selects images nothing
  reads (2 against 0 needed, 3 against 1, 6 against 4), because a barrier with a generic read mask counts as a read.
- Rulings 49 and 50 credited the 2.1 ms handover wait of the full-size step to the dma-buf route's implicit
  synchronisation. That was wrong (w7-handover eab30c7): the wait is the same on every route and is B still
  rendering (about 1.08 ms) plus B's copy-out on the integrated GPU (about 1.08 ms). The transfer itself is about
  1.5 ms on this pair and 0.62 ms with one RX 9070 XT as both devices. Ruling 50's choice of the host-pointer route
  stands on the self-test's blocking result, not on this number.
- The FIFO `VK_ERROR_DEVICE_LOST` from the present wait is a Mesa 26.2.4 defect in the X11 WSI (fixed upstream in
  26.2.6); the layer now reads it as a timeout (`wait_lost_timeouts`).

## 56. Dependency selection: an image that every frame overwrites before anything can read it is not transferred

The conservative rule (rulings 41 and 44) stays the base: the layer cannot see reads made through descriptors, so an
image that could have been read is transferred. Amendment: a barrier's access mask alone is not a read. An image is
left out when the layer can prove from what it does see that its old contents cannot be used: in every frame observed
since the image was created (at least three), the image's first use in the frame discarded or fully replaced the
contents (a transition from `UNDEFINED`, a render pass with load operation CLEAR or DONT_CARE over the full extent, a
full-extent clear or copy destination) and before that use the image was never in a layout a shader or a copy could
read from. One frame that breaks the pattern promotes the image for good; the frame that broke it may be stale once,
which the audit (`WDB_AFR_AUDIT`) reports. The proof is per image and is redone after the image is recreated.
`WDB_TEST_DEPSYNC_RULE=conservative` keeps the old selection for comparison. The exact rule becomes what `auto` means
only if every bench, the audit and the Direct3D programs on the pair stay exact; otherwise it stays behind the test
knob and the report says why. The overlapped, GPU-waited copy of ruling 37 waits for two equal cards to be measured.

## 57. The overlapped dependency copy is built before the two cards arrive, behind a knob (amends 37 and 56)

The owner asked for it ahead of time. Ruling 56's last sentence ("waits for two equal cards to be measured") now
applies to the default only, not to the build. The copy at a change of owner no longer has to be waited for on the
CPU inside the present: the application goes on recording the next frame while the copy runs, and that frame's first
submit on the receiving device is ordered behind the copy on the GPU side. `WDB_AFR_DEPSYNC_WAIT=cpu|gpu`, default
`cpu`. What can be shown now: it is bit-exact (every bench, the audit, the Direct3D programs on the pair), a failed
or late copy degrades exactly as the CPU-waited one does, and what it costs on the mismatched pair (estimate: about
7 per cent better there). What cannot: its gain on two equal cards; the day measures `cpu` against `gpu`, and the
default changes only on that evidence. Built on top of the exact selection (w8-depsel), after it.

## 58. Transfers between the cards may be packed, losslessly, behind a knob (experiment)

The owner asked whether frames could be compressed on their way between the GPUs. Measured: a 1440p image (14.7 MB)
crosses twice (B to host memory, host memory to A) in 0.62 ms with one RX 9070 XT at both ends on x16, about
49 GB/s, which is the bus; a card's own memory is ten or more times faster. So work done on the card to send fewer
bytes can pay. Ruling: an experiment, `WDB_AFR_XFER_PACK=off|auto`, default `off`. Lossless only (the bit-exact
verification and the audit must keep passing; a lossy mode is a later, separate decision). Two steps, in this order:
(1) send only what carries information: no alpha for an opaque presented image, no padding channels, the used extent;
(2) a compute-shader coder made of fixed-size blocks so it runs in parallel at memory speed (per block: a base and a
bit width, raw fallback), with the size pass and prefix sum it needs. Not block texture formats (lossy, slow to
encode) and not the video encoder (lossy, milliseconds). It is judged on one RX 9070 XT as both devices, where the bus
is the limit: bytes sent, time per transfer with and without, and the frame rate; it ships in a kit only as an
off-by-default knob. A single-hop route (card to card without host memory) is the other way to halve the bus time and
is compared in the same table if the kit's peer-to-peer probe shows a usable route.

## Outcomes of rulings 55-56 (lanes w8-vsync, w8-depsel and w8-svc, 2026-11-18)

Measured on the tester's PC: the RX 9070 XT as device A and the CPU's integrated GPU as device B, KDE on Wayland through XWayland.
Tables: docs/AFR.md 20.1 (vsync), docs/AFR.md 17 and the w8-depsel bench steps 19.16-19.20 (selection), docs/AFR.md 19.4
and pacing study 16.6 (true completion times).

- Ruling 55 is built (w8-vsync 36f773e): `WDB_VSYNC=app|off|on` in the layer and in meat3, default `app`, one
  `MIRROR_VSYNC` line per swapchain, bench step 23. It was measured on the pair. The surface offered
  `immediate,mailbox,fifo,fifo_relaxed` in every run and no mode was refused. wdb_smoke `afr_gpuload --gpu-load 50` at
  2560x1440, AFR on the pair: `off` gave 211.9-216.8 frames per second and an on-screen alternation of 183-203 per mille,
  whichever mode the program asked for; `on` gave 76.2-76.4 frames per second (the 74.89 Hz output the window was placed
  on) and an alternation of 34-54. The Direct3D programs through Proton Experimental (DXVK and vkd3d-proton) followed the
  knob in mirror and AFR mode: with `on` 165.5-167.6 frames per second on the 165 Hz output, with `off` uncapped. Both
  translation layers recreate the swapchain to change vsync (DXVK's log: `swapchainMaintenance1 : 0`), and
  `vsync_present_rewrites` was 0 in every run.
- Ruling 56 is built (w8-depsel e9b5cf2) and the exact rule is now what `auto` means: every bench, the audit and the
  Direct3D programs on the pair stayed exact. In the attachment-layout form of afr_gamelike (render targets go back to
  COLOR_ATTACHMENT after their last read) the exact rule leaves out what is not needed: 0, 2 and 5 images promoted
  against 2, 4 and 7 under the conservative rule, with 0, 2 and 5 needed. The cost against `off` fell from 54-68 per cent
  to 3-57 per cent at 1440p (no history: -3.0 against -54.3 per cent) and to 4-57 per cent at 2160p. In the
  shader-read form (render targets rest in SHADER_READ_ONLY between frames) the proof leaves out nothing it may not:
  an image resting in a readable layout could be read, so 2, 4 and 7 images stay promoted and the cost is unchanged.
  vkd3d-proton and DXVK leave their images in a readable layout, so the exact rule leaves out nothing for them: the
  Direct3D programs' selection was the same under both rules (d3d12_tri 2 images promoted, 318 images over 300 syncs;
  d3d11 none promoted), every program passed, and the `neg_depsync_off` control showed the expected mismatch at
  frame 9.
- True completion times (w8-svc 2e57915, `WDB_AFR_TRUE_DONE=1`, measurement only) show that on this pair A's frames
  complete early: A's frame k+1 truly completes 3.7-3.8 ms (720p, 12 ms load) or 1.6 ms (1440p) before B's frame k,
  in 143-147 of 299 frames. The true completions alternate at 1984-1989 per mille. The on-screen spacing is done by
  the pacer's hold of A (5.1-5.4 ms from B's release to A's release), not by the devices. AFR_LAT's `render_a` of
  about 11 ms is A's own work (about 7 ms) plus the present thread's late look (about 4.2 ms). The knob cost nothing
  measurable (frame rate within 0.4 per cent).

## Outcomes of rulings 57-58 (lanes overlap, harden and w8-pack, 2026-11-19)

Measured on the tester's PC: the RX 9070 XT as device A and the CPU's integrated GPU as device B (the pair, chaos test mode,
`WDB_TEST_CHAOS_B_MAX_MB=1024`), and the RX 9070 XT as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`).
Tables: docs/AFR.md 17.10 and 17.12 (the overlapped copy), 17.13 (its review), 21 and 21.1 (packed transfers).

- Ruling 57 is built (`WDB_AFR_DEPSYNC_WAIT=cpu|gpu`, default `cpu`). It stayed exact: in `afr_gamelike` with
  `WDB_AFR_AUDIT=10` (both layouts, both setups, rings of two and four) 11 of 11 audits were equal and 60 of 60 B frames
  equal the expected image in all eight runs, every sync overlapped and no `AFR_DEP_FAIL`. The Direct3D programs on the
  pair passed with `gpu` 3 of 3 (d3d12_tri: 300 syncs, 318 images, 2 promoted, every sync overlapped), and the
  `neg_depsync_off` control still failed as it must (`readback_mismatch_frame_9`).
- `gpu` against `cpu` in `afr_gamelike` at 2560x1440 and 3840x2160: on the pair +6.7 to +14.0 per cent in every scenario
  that syncs every frame (the ruling's estimate was about 7 per cent), and on one RX 9070 XT as both devices +2.7 to
  +16.2 per cent. Scenario t-a (8 syncs in 300 frames) moved by -0.6 to +0.9 per cent. The merged build (join-i) measured
  within 1.7 per cent of the lane's own build. The dependency step's part of the application's present fell from 3.6-18.8
  ms to 0.5-7.9 ms on the pair.
- With a ring of two, 277 to 296 of 300 presents waited for a free slot. A ring of three or four (`WDB_TEST_DSYNC_RING`)
  removed that wait (the present's part fell to 7-26 us) but moved the frame rate by only -2.2 to +3.1 per cent, so two
  stays the default and the deeper ring stays a test knob. The default stays `cpu` until two equal cards are measured.
- The review of the overlapped copy found nine items (docs/AFR.md 17.13). Eight are fixed with tests. F3 is open: the
  second-queue CPU wait can hold back a submit that the copy-out waits for, which costs one `WDB_WAIT_LIMIT_MS` and then
  turns AFR off.
- Ruling 58 is built (w8-pack 7ff62a0, merged in join-i): `WDB_AFR_XFER_PACK=off|raw|drop|auto`, default `off`,
  lossless. Step 1 (`drop`) leaves out the alpha of an opaque presented image; step 2 (`auto`) is a compute-shader block
  coder (64 texels per block, a base and a bit width per channel, a raw fallback per block). Blocks keep fixed slots, so
  no size pass or prefix sum is used; the ruling's dense two-level layout is not built. `auto` goes back to step 1 or raw
  for 120 transfers when the stream is not 15 per cent smaller than step 1 for 4 transfers in a row. Every failure
  leaves the channel raw with a counted reason; packing never turns AFR off. Under chaos exec with a budget on B's memory
  nothing packs (`why=budget`).
- Raw transfer time follows the bytes on this route (about 18-22 us per MB per leg on one RX 9070 XT). On one RX 9070 XT
  at x16 the coder cut the transfer legs by 32 per cent for the gradient image and 13 per cent for the scene image, and
  the frame rate moved by +33 per cent (gradient), +7 per cent (scene) and -10 to -13 per cent (noise). Step 1 alone
  saved no time at x16: the per-side scratch copies cost what the saved bytes gain. Short runs per block write at about
  19 GB/s instead of 55. On the pair the integrated GPU's encoder takes 2 to 10 ms, so packing lost time in every cell.
- Packing stayed exact everywhere: the self-test passed 52 of 52 cases on every device, verification was bit-exact,
  every B frame was right and every audit was clean.
- Not measured: two cards at x8, and real games. TWO_CARD_DAY row 21 asks for one game run with `auto` and one with `raw`.

## 59. Microstutter is judged by animation error, not by on-screen intervals alone

The owner asked how microstutter is handled. Until now the pacer was judged by how evenly frames reach the screen
(`AFR_SCREEN alt_pm`). The true-completion time lines show what that hides: the application starts frames in pairs
(B's frame, then A's 0.6-2.5 ms later) while the pacer shows them evenly, so the time from a frame's start to the
screen alternates (about 12.1 and 16.9 ms at 720p on the mismatched pair). A game that advances its world by the
time between frame starts then shows two nearly equal pictures, then a double step, at even intervals: judder that
the interval figure does not see. Ruling: (a) the layer measures it: per frame, the difference between the on-screen
interval and the start interval ("animation error"), and the start-to-screen latency per device, as appended
statistics and columns of the smoothness report; (b) the phase modes of ruling 51 (`half`, start spacing) are
re-measured with it, because ruling 51's outcome ("measured worse, stays off") was decided on screen intervals and
frame rate only; (c) the default becomes the configuration with the lowest 95th-percentile animation error whose frame
rate is within 2 per cent of today's default and whose on-screen 99th-percentile interval is within 15 per cent, on
every measured configuration; if none qualifies the default stays and the day decides on two equal cards with the same
table.

## Outcomes of ruling 59 (lane w9-judder, 2026-11-19)

Measured on the tester's PC: the RX 9070 XT as device A and the CPU's integrated GPU as device B, afr_gpuload, 1200 frames per
run, three runs per cell. Tables: docs/AFR.md 19.5 and pacing study 17.

- Ruling 59 (a) is built: `AFR_SCREEN` appends the animation error (`anim_err_us_p50|p95|p99`, `anim_pm_p50|p95`), the
  start-to-screen latency per device (`lat_a_*`, `lat_b_*`, `lat_ab_diff_us`) and `start_alt_pm`, with the frame's start
  taken at the return of the previous present; beside it the same error with the first acquire's return as the start
  (`anim_acq_*`, `acq_alt_pm`). Without present_wait the layer's release stands in. `smooth_report.py`, `log2summary.py`,
  `kit_report.py` and `run_smooth_pair.sh --phase` show them; `tools/judder_frames.py` prints the error per frame for the
  three start definitions. Start spacing became a setting, `WDB_AFR_PHASE_MODE=shift|hold|space`. Bench step 12.6.
  The cost was not measurable (frame rate within the runs' spread).
- What was measured: with IMMEDIATE, the default's animation error at p95 is two to three times one card's (700-1450 us
  against 350-450 us) and comes from the two devices' start-to-screen latencies differing by 0.25-1.0 ms. With the
  acquire's return as the start the error is much larger (p50 3-8.5 ms), because the application's B frame waits in its
  own fence wait for B's previous frame and its acquire lands next to A's. Start spacing (`space`) removes that (p50
  0.15-0.5 ms) but raises the error at the present's return and the on-screen p99 by 24 to 38 per cent. With FIFO every
  configuration is within 0.15 ms of one card.
- By rule (c) no configuration qualifies with a lower p95 than the default on every set: pace off fails the p99 condition,
  `half` the frame rate, `space` (either reference) and the image policy at depth 3 the p99 condition; the space hold at
  the present's return qualifies but held nothing on this pair and equals the default. The default stays
  (`WDB_AFR_PHASE=off`).
- The two start definitions rank start spacing in opposite order on this pair, so the day decides with a real game on two
  equal cards, with the same table (TWO_CARD_DAY rows 14 and 17), reading `anim_acq_*` beside `anim_err_*`.

## 60. A buffer the GPU writes in one frame and a later frame reads must be the same on both devices

Found by the sweep of real programs (REALAPPS R1, 2026-11-19): under `WDB_AFR_EXEC=owner` a shader or compute pass
that writes a device-local buffer through a storage descriptor runs only on the frame's owner. Dependency
synchronisation copies images only, so each device keeps and advances its own copy: a particle or cloth simulation
runs at half speed on each card, persistent GPU culling and exposure values flicker between two states. Direct3D
unordered-access buffers through DXVK and vkd3d-proton are the same pattern. Ruling: a correct picture comes before
the frame rate. Until buffers are synchronised the way images are (a later, larger piece of work), the layer makes
such writes happen on both devices: (a) where it is sound, only the writing work itself (a dispatch, or a draw with
a writable storage buffer) is executed on the device that does not own the frame, when everything it reads is
current there; (b) otherwise the whole command buffer runs on both devices, as it already does for a storage
descriptor that names readback memory (`AFR_BOTH_REASON reason=rb_storage`). `WDB_AFR_BUFWRITE=both|owner`, default
`both`; `owner` is today's behaviour, for measuring what the safety costs. The statistics say how many command
buffers and how much of each frame ran on both devices and why, so that a game that gains nothing can be seen to
gain nothing for this reason. The audit learns to compare such buffers. Second, smaller item from the same sweep
(U3): when the GPU writes into host-visible memory the layer shadows as upload memory, the layer must not copy the
shadow back over what the GPU wrote: it reclassifies the allocation as readback memory if that can be done soundly,
and otherwise turns B off for that device with one reason; it never corrupts the application's data.

## 61. Sparse resources are mirrored, not hidden (reverses design decision D8 for equal devices)

Found on 2026-11-19 with the target game on the reference machine: with the layer in mirror mode Warhammer 40,000:
Darktide does not start. vkd3d-proton answers "Feature level 0xc000 is not supported" (Direct3D feature level 12_0
needs tiled resources, which need Vulkan's sparse binding and sparse residency), the game's device creation fails
(`agsDriverExtensionsDX12_CreateDevice ... hr 0x80070057`) and it exits. In recon mode the same game runs and
makes about 900 `vkQueueBindSparse` calls with image binds and mip-tail binds in its first 2000 frames (texture
streaming). Design decision D8 ("hide sparse; confirm via Stage 0 run 2") was never confirmed, and it is now refuted.
Ruling: when device A and device B report the same sparse features, properties and per-format sparse properties, the
layer shows them to the application and mirrors sparse resources: sparse buffers and images exist on both devices, the
sparse requirement queries answer for the real image, and every `vkQueueBindSparse` is carried out on both devices
with each device's own memory, ordered on B before any B work that uses the bound pages; the binds are never
"owner only". What a bind makes resident is filled by the application's uploads, which the layer already replays on
both devices. Sparse images are not candidates for the frame handover or the dependency transfer. A failure of a bind
on B degrades B as any B failure does; A is never affected. Where the two devices do not report the same sparse
capabilities (a mismatched pair in the test mode), sparse stays hidden as before and the reason is logged once.
`WDB_SPARSE=mirror|hide`, default `mirror`; `hide` is the old behaviour.

## 62. The one-card isolation mode is not run on a real machine unless a person asks for it

On 2026-11-20 two machines reset hard while this project's tests ran on them with `WDB_TEST_ISOLATE=got` (one AMD
GPU opened as two devices, device B routed to a second amdgpu client and address space on the same render node):
the reference machine (RX 9070 XT) at about 03:07 UTC, and the owner's own PC (the integrated Radeon 610M) at 03:30:25
UTC. The second is documented to the command line: alternate frames with both devices executing and verification,
a 24 MiB shadowed upload allocation, the build before the readback fix, which reads 96 MiB of GPU memory per frame;
the journal stops with no kernel message and the machine booted again 43 seconds later. The same sequence's mirror
case and 24 isolation cases with the newer build had completed. The cause is not known; a kernel driver that resets
the machine is the likeliest reading. Ruling: (a) no lane, bench or agent runs `WDB_TEST_ISOLATE=got` on a real
machine; (b) the kit's isolation steps (stage 1 `smoke_mirror_iso`, stage 2 `smoke_afr_iso_*`, the game line with
isolation) do not run by default: they need `--with-isolation`, and the kit prints that the mode has reset two
machines; (c) the checklist for two cards does not use the mode at all (two cards do not need it); (d) game sessions
on one card stop at mirror mode. The knob stays in the layer for a later, attended investigation on a machine whose
owner agrees to it.

## 63. Which images a game really carries from frame to frame is learned by spoiling them, not guessed

Measured with three real engines on 2026-11-19/20: the cautious selection carries about 670 MB per frame in
Cyberpunk 2077, 190 to 320 MB in Unigine Superposition, and synchronising that at every change of owner makes
alternate frames slower than one card (Superposition on one card: 43 fps in owner mode against 114 with both devices
drawing everything; 16 ms of each present is the copy). The reason is known: Direct3D 12 and OpenGL keep a render
target's contents when it is bound, so a target the game simply draws over looks like a read of last frame's
picture, and the layer cannot see what a shader samples. Ruling: a learning run finds the truth. With both devices
executing every frame and the frame comparison on (`WDB_AFR_EXEC=both`, `WDB_AFR_VERIFY=1`), the layer spoils one
candidate image on device B at the frame boundary (fills it with a pattern no game would produce), for a number of
frames, and compares B's finished frame with A's. If B's frames stay equal, the frame never depended on that image's
old contents and it is not synchronised; if they differ, it is. Candidates are tried one at a time or in halves, and
the result is written as a dependency profile for that game (`WDB_AFR_PROFILE`), which owner mode then uses in place
of the cautious rule. `WDB_AFR_LEARN=1` (off by default); the run needs two devices that give bit-equal frames (two
identical cards, or one card where B may execute). A profile is evidence about the scenes that were played, not a
proof: the audit stays available, an image the profile leaves out that the audit finds different is promoted for
good, and the checklist says how long and what to play. Buffers are not part of this: ruling 60 keeps them equal.

## Outcomes of rulings 60-62 (lanes w9-bufwrite, w9-sparse, w10-readback and join-l, 2026-11-19 and 2026-11-20)

Sources: the lead's notes of the Darktide and Cyberpunk 2077 sessions on the reference machine (2026-11-19), the notes on the two
machine resets (2026-11-20), and the lanes' reports. Details: docs/AFR.md 5.4 and 5.5, DESIGN.md invariant 20a and "D8
reversed", REALAPPS.md.

- Ruling 60 (a and b) is built (w9-bufwrite, merged in join-k a672895): `WDB_AFR_BUFWRITE=both|owner`, default `both`. On the
  reference machine wdb_smoke `afr_bufstate` had 60 of 60 B frames right with `both` and 0 of 60 with `owner`, on the
  mismatched pair and on the RX 9070 XT as both devices, at the same frame rate; afr_gamelike, which writes no buffer on the GPU,
  kept its frame rate (AFR.md 5.5).
- Ruling 60's second item (U3) first shipped as a reclassification that merged the whole allocation from A's memory at every
  completion point. In Cyberpunk 2077 (vkd3d-proton, afr exec=both with the isolation mode on the reference machine, kit
  a672895) that made the game present 28 frames in 200 seconds: six upload-class allocations bound as storage buffers were
  merged about 18 times a second, about 15 MB each. With the merge switched off (`WDB_TEST_MEM=no_gpu_readback`) the game ran
  at speed: 30,622 frames, 15,311 handovers, no handover failure; with verification at tolerance 0, 636 of the B frames of the
  benchmark's 3D scene differed from A's (at tolerance 2: 432, none with more than 10 per cent of its pixels different), and
  the owner saw 3 or 4 black flickers. The suspected cause, GPU-written upload memory that the application reads through a
  stale shadow, was not proven.
- The readback lane (w10-readback, merged into join-l on 2026-11-20) replaced that merge: an allocation counts as GPU-written
  only on evidence in the recorded commands, the evidence is turned into byte ranges per submit, and those ranges are merged
  once, when a completion point the application can observe proves that submit done (DESIGN.md invariant 20a). Measured on the
  owner's PC (the integrated Radeon 610M as both devices, `WDB_TEST_MEM=shadow`): the Cyberpunk-shaped scenario
  `upload_storage_ro` merged nothing at 1, 8 and 24 MiB (the old build: 96 MiB and 234 ms per frame at 24 MiB), and
  `upload_partial` merged its 16 written bytes once per frame. The lane's review fixes (a failed submit unrecorded, a lost
  A, torn-down allocations, nothing merged of an allocation the application never mapped) were tested on lavapipe only.
  Not run since: a real game with the new merge.
- At the merge of join-l and w10-readback, sparse binds met the per-submit tracker: `vkQueueBindSparse` was invisible to it,
  so a completion learned through a bind did not reach the submits the bind waited for, and a binary signal a bind (or a
  present, or an acquire) consumed or replaced stayed remembered and could be taken for another signal, which could merge a
  submit's ranges while it still ran. Fixed on join-l: a bind is recorded on a queue of its own, and a binary semaphore a
  present waits for or an acquire signals is forgotten (unit tests in tests/unit/test_gpu_written.cpp).
- Ruling 61 is built (w9-sparse, merged in join-l): `WDB_SPARSE=mirror|hide`, default `mirror`. On the owner's PC
  wdb_smoke `--scenario sparse` passed in mirror, afr exec=both with verification and afr owner, with B executing, on the
  integrated Radeon 610M (RADV) and on the RTX 5080 (NVIDIA), each card as both devices: sparse_binds_a=8, sparse_binds_b=8,
  unbinds_b=2, 60 of 60 frames right, no kernel message. The Direct3D 12 program d3d12_tiled (a device at feature level 12_0,
  as the game creates it) passed every configuration through Proton 9.0 and Experimental on both drivers; with
  `WDB_SPARSE=hide` its device creation was refused with E_INVALIDARG (hr 0x80070057), as Darktide's was. The RTX 5080 and the
  610M together differ in their sparse properties (sparseResidency2Samples), so on that pair sparse stays hidden. Not run:
  Darktide itself with the layer in mirror mode since the change, and device B carrying out vkd3d-proton's binds on real
  hardware (on one card without isolation B only records for any application that uses buffer device addresses; covering
  it needs two cards).
- Ruling 62: the two resets. The reference machine (RX 9070 XT) stopped answering at about 03:07 UTC during the readback
  lane's runs with `WDB_TEST_ISOLATE=got` (which case was running is not known; the case log is on that machine). The owner's
  PC reset at 03:30:25 UTC, 12 seconds into the case `upload_storage_ro` 24 MiB, afr exec=both with verification, isolation
  on, the build before the readback fix, on the integrated Radeon 610M; the journal stops with no kernel message and the
  machine booted again 43 seconds later. In the same second another lane's log on that machine says "about to run build".
  Twenty-four isolation cases with the new build and the old build's mirror case at 24 MiB completed before it on that boot.
  The cause is not known.
- Ruling 62 is built in the kit (join-l, 2026-11-20): the isolation steps (stage 1 `smoke_mirror_iso`, stage 2
  `smoke_afr_iso_both` and `smoke_afr_iso_owner`, stage 2's printed RUN (c) game line) run or print only when the kit is
  started with `--with-isolation`, which first prints two lines saying that the mode reset two machines on 2026-11-20 and
  should be run only attended on a machine whose owner agrees. Without the option those steps are SKIPPED with that reason,
  tools/kit_report.py lists the skip as expected (`expected: isolation off (ruling 62)`), and a `WDB_TEST_ISOLATE` inherited
  from the caller's environment is removed (the summary says so). `scripts/run_translate_hw.sh` has no isolation
  configuration and removes an inherited `WDB_TEST_ISOLATE` unless given `--with-isolation`. docs/TWO_CARD_DAY.md does not
  use the mode; AFR_RUNBOOK.md, MIRROR_RUNBOOK.md, WP12_GOT_CORE.md, README.md and TWOCARD_RUNBOOK.md carry a warning where
  they describe it. The lavapipe benches keep their isolation cases: they run in Docker on lavapipe, a software renderer, where
  the mode finds no `amdgpu_device_initialize` slot and falls back (one device: `result=fallback reason=no_slot`; the twin ICD's
  two devices: `result=noop reason=two_card`), and no GPU is touched.

## 64. The learning run settles its uncertain images instead of carrying them

The owner asked on 2026-11-20 for the copy at a change of owner to be made smaller still ("Let's do 1 and 2, and also
have 6 as a toggle"). In Superposition 17 of the 41 MB left after learning are two 1920x1080 R8G8B8A8 targets judged
"uncertain": spoiled, up to 26 texels differ by 1, against a floor of 4 to 7 texels by 1 that the run's own control
trials produced. Ruling: (a) an uncertain image is tried again alone, with more frames, interleaved with control
trials of the same length, and judged by comparing the two sets of frames (the count and the size of the differences
with the image spoiled against the same with nothing spoiled), not against one early floor; several repeats; the
answer stays "uncertain" only if the repeats disagree; (b) the repair after a trial reaches as much of B's state as
the transport can carry (every image the selection could copy, not only the candidates), so that a spoiled image's
traces do not stay on B and raise the floor; what it cannot reach (buffers) is said in the log; (c) the profile keeps
needed and uncertain apart (`policy=transfer` with `evidence=uncertain` or an equal marking), and
`WDB_AFR_PROFILE_UNCERTAIN=transfer|discard` (default `transfer`) says what owner mode does with the uncertain ones.
Exactness stays the default: nothing is left out on a guess.

## 65. A needed image is learned level by level

The 22 MB image of the same run is a 1920x1080 R16G16B16A16_SFLOAT target with 11 mip levels. A game that reads back
only the base level, or only the last level (automatic exposure), does not need the rest. Ruling: for an image judged
needed that has more than one mip level or array layer, the learning run goes on inside it: it spoils subsets of its
levels (halving, as for groups of images) and of its layers when there are several, and the profile line names the
levels and layers that are needed (an optional field; a profile without it means all, and an old layer reading a new
profile must fail closed: transfer everything). Owner mode copies only the named subresources. If the transport
cannot carry a part of an image today, that is built; if it is not sound for some format or layout, the image stays
whole and the log says why.

## 66. Each card may keep its own history (`WDB_AFR_HISTORY=sync|own`, default `sync`)

What two-card drivers of the past did: nothing is copied; each card reads the history it wrote itself two frames ago.
It costs nothing and may shimmer or ghost, by game. Ruling: a switch, off by default, in the layer and as a meat3
setting next to "Vsync". With `own`, an image that would be synchronised at a change of owner is left alone if both
devices write it in their own frames (written in at least most of the frames each device owns: a history image);
an image written less often than that (rendered once at loading, refreshed every few seconds) is still synchronised,
because the other card would otherwise never have its contents at all. A profile can say the same for one image
(`policy=own`). The audit does not promote and does not count as a failure an image kept this way (it reports it as
`own_history`); `WDB_AFR_VERIFY` under this switch is expected to differ and says so once. The log gives per run the
images and bytes kept this way, so the gain is read next to the frame rate. Judged by eye in a game; no default
changes.
