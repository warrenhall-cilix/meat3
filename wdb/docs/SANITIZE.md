# Sanitizers and the validation layer on the layer's own work

How the layer is checked by AddressSanitizer + UndefinedBehaviorSanitizer (with leak checking), by ThreadSanitizer, and
by the Khronos validation layer (VVL) on the calls WDB itself makes on device A. Bench: `scripts/test-sanitize-lavapipe.sh`
(lavapipe in Docker, arm64 Debian trixie, as the mirror and AFR benches). Findings and their analysis:
`docs/stage2b/background/sanitizer-findings.md`. Dated 2026-11-17, written against Stage 2a (commit a0de37f).

## 1. Running it

```
scripts/test-sanitize-lavapipe.sh                 # all three steps
scripts/test-sanitize-lavapipe.sh --steps 2       # ThreadSanitizer only
scripts/test-sanitize-lavapipe.sh --steps 1 --only 1.5,1.7
```

Builds go to `build-san-asan`, `build-san-tsan` and `build-san-plain` (four jobs: `WDB_SAN_JOBS`); logs to
`build-san-logs/<asan|tsan|vvl>/<run>/` (stdout, stderr, the layer log, the sanitizer reports `san.<pid>`, VVL's
`vvl.txt`, in step 3 the call trace `sync-trace.txt` and `vvl-unexplained.txt`), with every report classified in `build-san-logs/reports-<asan|tsan>.txt` and the full text of every layer
report in `build-san-logs/findings-<asan|tsan>.txt`. lavapipe runs with `LP_NUM_THREADS=2`. The image is the AFR bench's
plus Debian's `-dbgsym` packages for Mesa, the loader, libX11 and libxcb (version-locked), so driver frames have names.

State at a0de37f (2026-11-17): steps 1 and 2 pass (no sanitizer report with a layer frame); step 3 fails at 3.8 on one
layer defect, `VUID-VkPresentInfoKHR-pImageIndices-01430` after a failed AFR handover under `exec=owner`
(sanitizer-findings.md item 1). The same sub-check also carries one test-tool error (item 2,
`VUID-VkImageViewCreateInfo-image-04441` in `vvl-stall-degrade-after_degrade`), listed in the FAIL row's detail; once item
1 is fixed, 3.8 becomes a WARN for it, and still FAILs on any hard check. Both stay visible until they are fixed; the bench
is not to be relaxed for them.

State on 2026-11-18 (worktree s2c-vvl, on 5edcdf6): both fixed (item 1 by ruling 28, item 2 in `Ctx::image2d`). The deferred
present at depth 2 brought two messages of VVL 1.4.309, both proven false positives (sanitizer-findings.md section 7) and
allowed only under the conditions of section 4.1; step 3 passes with every sub-check PASS.

## 2. The sanitizer build (`-DWDB_SANITIZE=<list>`)

`cmake/flags.cmake`. `WDB_SANITIZE` is the `-fsanitize=` list (`address,undefined` or `thread`); empty is the normal
build and nothing changes for it. A sanitizer build:

- compiles every target with `-fsanitize=<list> -fno-omit-frame-pointer -g` (and `-fno-sanitize-recover=undefined`);
- links libstdc++ / libgcc **dynamically** (`WDB_STATIC_RUNTIME` is empty; the normal build's
  `-static-libstdc++ -static-libgcc` are in that variable in every target that had them). The sanitizer runtime is a
  shared library that replaces `operator new` / `delete`, `malloc` and the libc / pthread calls it intercepts. A
  statically linked libstdc++ binds the layer's `operator new` / `delete` inside the module, out of the runtime's sight;
- keeps the layer's version script (the loader must see the same three exported entry points: step N.1 checks it) but
  drops `--exclude-libs,ALL`.

Every target must take those flags from `${WDB_STATIC_RUNTIME}`, never spell `-static-libstdc++ -static-libgcc` itself: a
literal flag gives that target a private libstdc++ in the sanitizer build (alloc-dealloc mismatches go unseen, exceptions
cross two runtimes). Step N.1 fails when any link line of the sanitizer build's `build.ninja` carries either flag, so a
target added later with the old link line is caught on the next run.

The sanitizer runtime has to be the first library of a process. The instrumented tools (`wdb_smoke`, `vkcheck`, ...)
load it themselves (it is their `DT_NEEDED`). An uninstrumented program that loads the instrumented layer (vkcube,
vulkaninfo, a game) needs `LD_PRELOAD=<the libasan / libtsan the layer links>` (step N.8 runs vkcube that way).

Every run uses `wdb_smoke --no-fork`, one scenario per process: the forked children leave through `_exit`, which skips
LeakSanitizer's exit-time check.

## 3. What counts as the layer's

`scripts/sanitize/classify.py` splits each report file into reports and classes each:

- **layer**: a frame of a relevant stack is in `libVkLayer_wdb_afr.so`. Relevant: for ThreadSanitizer the access /
  lock-acquisition stacks (not the "allocated by", "thread created by" or "mutex created at" stacks); for ASan and UBSan
  every stack; for leaks the allocation stack. Every application call passes through the layer, so this also catches a
  driver problem reached through the layer's forwarding; each such report is analysed, never dropped. Fails the run.
- **suppressed**: no layer frame, and a rule of `scripts/sanitize/tsan-driver.supp` names a frame (ThreadSanitizer). The
  rules are applied by the classifier and never at run time: TSan matches a run-time suppression against any frame of
  any stack, so a `race:libvulkan_lvp.so` suppression would also hide a race between the layer and the driver.
- **other**: neither (the test tool's own, or a driver report no rule names yet), and every ThreadSanitizer report one of
  whose access stacks TSan could not restore (`[failed to restore the stack]`, or an access section with no frames): the
  missing access may be the layer's, so no driver rule may suppress it (`note=unrestored-stack`). A **WARN** of its
  sub-check: someone must look at it, but it does not fail the bench. TSan runs with `history_size=7` (the largest) to keep
  such reports rare.

Leaks are suppressed at run time by `scripts/sanitize/lsan.supp`, whose entries may only name allocations the layer
cannot own (a pattern naming lavapipe would hide a Vulkan object the layer creates and never destroys, since that
allocation is made inside the driver under a layer frame). Each entry carries its proof.

Step N.2 runs the tool without the layer: what is reported there is by construction not the layer's. A sanitizer stopping
a process there is a WARN; a crash without a report, a missing `SMOKE` line or a failed scenario is a FAIL.

**Results.** A sub-check FAILs on any hard check (a layer report, a crash, a timeout, a missing `SMOKE` line, a wrong AFR
state, a missing `DIAG vvl_loaded=1`); it is a WARN only when nothing hard failed and something needs a look (class=other,
an application's validation error). A WARN never hides a FAIL in the same sub-check.

## 4. The validation layer and the layer's own calls

**In the normal arrangement VVL already sees WDB's own work.** WDB is an implicit layer; a VVL enabled through
`VK_INSTANCE_LAYERS` is placed *below* it. The loader (1.4.309 on the bench) orders application, implicit layers,
environment-enabled explicit layers, application-enabled explicit layers, driver: the loader's
`docs/LoaderApplicationInterface.md`, "Overall Layer Ordering", and `loader_enable_instance_layers` in `loader/loader.c`
("Add any implicit layers first", then "Add any layers specified via environment variable next"). Step 3.2 records the device
chain from `VK_LOADER_DEBUG=layer` on every run: application, WDB, the trace layer (4.1), VVL, driver.
VVL therefore validates exactly what reaches device A: what WDB itself sends through its next-layer dispatch table
(`md.tab[0]`): the handover's copy-in and verify command buffers, its pools, fences and semaphores, the usage it adds to
swapchains, the HUD's pass, the topology probes, and under the deferred present the forward submit, the present thread's
copy-ins, stale barriers and real presents; and the application's calls as WDB forwards them (unwrapped handles, rewritten
create infos, submits with command buffers left out or replaced by the xfer variant under `exec=owner`). It never sees an
application call as the application made it: under the deferred present the application's `vkQueuePresentKHR` is not passed
down at all (the forward submit consumes its semaphores; the present thread presents later), and VVL validates that real
present. Proven by the layers' own logs: the positive control below, and at depth 2 VVL names the present thread's ring-entry
command buffers (the `a_in` handles of `AFR_RING` lines) and its presents. The mirror bench's 5.3 has been doing this all
along; what was missing was AFR and the failure paths.

Positive control (3.2): with best-practices validation on, VVL reports the layer's own failed dma-buf probe allocation on A
(`BestPractices-Error-Result vkAllocateMemory ... VK_ERROR_OUT_OF_DEVICE_MEMORY`, next to the layer's
`MIRROR_ICD_DIAG probe name=dmabuf result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY`); no application call fails that way.

**The oracle (3.3): VVL above WDB.** A second manifest for the same library without `enable_environment` /
`disable_environment` makes WDB an explicit layer; with no implicit WDB manifest installed and
`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation:VK_LAYER_WDB_afr` (and `VK_LAYER_PATH` naming the manifest's directory and
the system's explicit layer directory) the chain is application, VVL, WDB, driver, and VVL sees the application's calls
only (3.3 checks that the probe allocation is not reported). The bench re-runs every run that has a validation error under
the oracle and compares per VUID, with VVL's duplicate-message limit off: one only the normal chain reports is the layer's
(FAIL); one both report as often is the application's (WARN); one both report but the normal chain more often
(`VVL_MIXED`) is a WARN: the application's, and the extra ones may be the layer's. That last case is not a FAIL because
threads and stalls make some counts vary between runs; a person compares the objects the messages name. Every run in
step 3, normal and oracle, must print `DIAG vvl_loaded=1`, or it fails: an empty `vvl.txt` is otherwise
indistinguishable from a clean run.

The alternatives considered for reaching the layer's own A calls (a debug mode that issues them a second time through a
validated path, a standalone program replaying the handover sequences against VVL) are unnecessary: they would validate a
copy of the code, and the normal order already validates the code itself. What step 3 does not cover: device B (next
section), and what lavapipe does not exercise (a present queue family other than the graphics one, CONCURRENT
swapchains, multi-layer swapchains, the dma-buf transport).

### 4.1 The call trace and the documented exceptions

Some messages are about sequences VVL sees completely and gets wrong. Neither the oracle nor a reading of the code can
separate them from a real ordering defect of the layer, so the benches prove each such message on the run itself:

- **`VK_LAYER_WDB_sync_trace`** (`scripts/sanitize/sync_trace_layer.cpp`, one file, built by the benches with the system
  compiler into `<build>/sync_trace/`, explicit manifest written next to it) is named before VVL in `VK_INSTANCE_LAYERS`, so it
  sits between WDB and VVL and writes (to `$WDB_SYNC_TRACE`) the calls VVL validates, with VVL's handle values: submits with
  their waits, stages, command buffers and signals, presents, acquires, fence waits, command-buffer begins, image barriers,
  swapchain images. Nothing else; every call passes through unchanged.
- **`scripts/sanitize/vvl-exceptions.tsv`** is the one list of allowed messages (ID, conditions, evidence), used by
  `test-sanitize-lavapipe.sh` step 3 and `test-afr-lavapipe.sh` steps 17 and 18.
- **`scripts/sanitize/vvl_check.py`** judges every message of a run: a listed one whose conditions all hold in that run is an
  exception (`VVL_MSG ... class=exception:<id>`); everything else is unexplained. The afr bench fails any unexplained message;
  step 3 hands the unexplained ones to the oracle comparison (a message only the normal chain reports fails as the layer's).

The conditions (all must hold): `deferred_present` (the run has a swapchain with depth >= 1 and deferred presents);
`overlap_gpu` (a device ran ruling 57's overlapped copy: `AFR_DEP_SYNC_TOTAL wait=gpu overlapped>0`); `write_before_present`
(every present of the message's swapchain image comes after every traced write of it since its acquire, through submitted
semaphore waits and host waits);
`chain_clean` (no traced use of a swapchain image fails the chain check, 4.2);
`acquire_waited` (the trace shows every present's acquire semaphore waited before the present, and the message names such an
image and semaphore); `use_after_acquire` (every present and layout-transition write of a swapchain image comes after the
acquire that returned it after its previous present, with no present in between, and its batch reaches that acquire's signal
through submitted semaphore waits; the message's present or command buffer is one of those checked uses). Today's entries,
VX1 `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait` and VX2 `SYNC-HAZARD-WRITE-AFTER-PRESENT`, are false
positives of VVL 1.4.309, both fixed upstream since: sanitizer-findings.md section 7. An entry is added only with that kind of
proof (the mechanism in VVL's source at the image's version, and an experiment that removes the message without changing a
driver call), and removed when the image's VVL no longer reports it. One entry has less: VX3 `SYNC-HAZARD-PRESENT-AFTER-WRITE`
(2026-11-19, sanitizer-findings.md section 9), seen once in 32 runs of the overlapped copy (`WDB_AFR_DEPSYNC_WAIT=gpu`, AFR
bench 24.8), is admitted on its trace alone: the conditions `overlap_gpu` (the run used the overlapped copy) and
`write_before_present` (every present of the named swapchain image is reached, through submitted semaphore waits and host
waits, from every write of that image since its acquire) must hold, with `deferred_present` and `chain_clean`. Its mechanism in
VVL's source was not traced and no upstream build was run against it; both are still owed.

### 4.2 The negative controls (3.9; the AFR bench's 17.8)

`WDB_TEST_AFR_BREAK=<copyin_no_wait|write_after_present|present_no_acquire_wait>` (test only, off by default, docs/AFR.md
knob table) makes the layer commit one real ordering fault of its own, once per process from frame 10: the present thread's
copy-in submitted without waiting on the forward submit's semaphore; an extra layout transition on a swapchain image after
its real present; a real present of an image whose acquire semaphore is never waited. Each run is a normal-chain run with
the trace and deferred presents (afr_draw, owner ab, depth 2), so the exceptions' conditions are really tried, and
`vvl_check.py --expect-fault <IDs>` must reject the fault by name: a wanted message unexplained (or, for `copyin_no_wait`,
the chain check's `VVL_CHAIN_FAIL`, because on one queue submission order already orders that copy-in and VVL rightly says
nothing) and no message of the run excepted. The run must also log `AFR_TEST_BREAK kind=<k>`. Results and the checker fix
the first run forced: stage2b/background/sanitizer-findings.md section 8.

Since then a failed chain check fails every validation run by itself (`VVL_CHAIN_FAIL`), whether or not VVL reported
anything, and the trace layer also records `vkCmdPipelineBarrier2` barriers and render-pass / dynamic-rendering attachments
(`ATTACH` lines), which the chain check treats as writes. VX1 needs `chain_clean` too. Making the chain check fatal on
every run showed it incomplete: in 3.5 (exec=both, depth 0) the Stage 2a inline handover's copy-in waits no semaphore and is
ordered by the host's wait for the verify submit's fence, so "reaches" now also follows host waits: a submit or present made
by a thread after that thread saw a fence signalled (`WAITFENCES ... all=1` or a single fence, `FENCESTATUS ok`) or waited a
queue or the device idle is ordered after the batches covered.

## 5. Validation under B (DESIGN.md WP10)

Device B is created by `icd.cpp` loading the ICD directly (`bring_up_cand`: `vk_icdNegotiateLoaderICDInterfaceVersion`,
`vk_icdGetInstanceProcAddr`, the ICD's `vkCreateInstance`; `icd_create_device`: the ICD's `vkCreateDevice` and
`vkGetDeviceProcAddr`; dispatch tables from `vkuInitInstanceDispatchTable` / `vkuInitDeviceDispatchTable` on the ICD's
entry points; every dispatchable object's first word set to one shared trap table, `prepare_icd_dispatchable`). No layer
can be between WDB and B today. Putting VVL there means WDB acting as a loader for a one-layer chain:

1. **Load and negotiate.** Read `VkLayer_khronos_validation.json` (library path), `dlopen` the library (the loader may
   already have it loaded for A: then the process has one copy of VVL serving two chains, see 4), call
   `vkNegotiateLoaderLayerInterfaceVersion` (interface 2) for its `pfnGetInstanceProcAddr` / `pfnGetDeviceProcAddr` /
   `pfnGetPhysicalDeviceProcAddr`.
2. **Instance.** Call VVL's `vkCreateInstance` with a `VkLayerInstanceCreateInfo` chain in `pNext`:
   `VK_LAYER_LINK_INFO` whose `pfnNextGetInstanceProcAddr` is the ICD's `vk_icdGetInstanceProcAddr` and
   `pfnNextGetPhysicalDeviceProcAddr` its `vk_icdGetPhysicalDeviceProcAddr`; `VK_LOADER_DATA_CALLBACK` with a
   `pfnSetInstanceLoaderData`. Enable `VK_EXT_debug_utils` (VVL provides it, the ICD does not: `filter_instance_extensions`
   must add VVL's instance extensions to the ICD's list) and chain a `VkDebugUtilsMessengerCreateInfoEXT` whose callback
   logs `MIRROR_B_VALIDATION` lines and counts them into `MIRROR_STATS`. Build `bring.itab` from VVL's GIPA instead of the
   ICD's; physical devices then come from VVL (they are the ICD's handles; VVL does not wrap dispatchable handles).
3. **Distinct dispatch words.** VVL keys its per-instance and per-device state by the object's first word (the loader's
   dispatch pointer). With today's single trap table every B instance, device, queue and command buffer has the same key,
   and a second B instance or device (an application with two devices) would alias VVL's state. The trap table must become
   one per B instance (instance and its physical devices) and one per B device (device, queues, command buffers), each
   still a table of traps: `prepare_icd_dispatchable(obj, table)`.
4. **Device.** VVL's `vkCreateDevice` with a `VkLayerDeviceCreateInfo` chain: `VK_LAYER_LINK_INFO` with the ICD's GIPA
   and its `vkGetDeviceProcAddr`, and `VK_LOADER_DATA_CALLBACK` with a `pfnSetDeviceLoaderData` that writes the device's
   trap table (VVL calls it for command buffers it makes itself, e.g. GPU-assisted validation). `md.icd_b.table` comes from
   VVL's `vkGetDeviceProcAddr`. The WP12 GOT window (isolate.cpp) is around the ICD's `vkCreateDevice`, which VVL now
   calls: the window must stay open across VVL's call (it is a per-thread routing of the driver's import, so this works,
   but invariant 21's "only for this call" now includes VVL's own work inside vkCreateDevice).
5. **Everything else is unchanged**: every B call already goes through `md.tab[1]` / `dtab(&md, 1)`, so VVL would see
   all of them, including the layer's own B work (the stall gadget, the AFR proxies, copy-out command buffers, staging
   buffers, B fences). Teardown: VVL's `vkDestroyDevice` / `vkDestroyInstance` through the same tables, then `dlclose`.
6. **Opt-in**: a knob (say `WDB_B_VALIDATION=1`) so the normal bring-up stays exactly as it is.

Cost: about 200 lines in a new `icd_layers.cpp` (manifest, negotiation, the two link chains, the callbacks, the
messenger), the per-object trap tables in `icd.cpp` / `icd.h`, and the knob. The hard part is not the plumbing but
reading the results: B legitimately differs from what an application would do (layouts used as the application states
them on a proxy image, A8; sync-only batches; command buffers left out under `exec=owner`; work dropped after a degrade),
so the first runs will need a reviewed list of expected VUIDs. Not built (2026-11-17): it changes B's bring-up, which
only real hardware can fully test, it is a stretch item, and step 3 already validates the half of the handover that
faces the display.

## 7. On a real driver (RTX 5080, 2026-11-18)

The bench above runs lavapipe in Docker. The same ASan + UBSan build runs natively on a real machine (results:
`docs/stage2b/background/sanitizer-findings.md`, "Real driver (RTX 5080)"). Build: `cmake -S . -B build-asan -G Ninja
-DCMAKE_BUILD_TYPE=RelWithDebInfo -DWDB_SANITIZE=address,undefined && ninja -C build-asan`; a private manifest for
`build-asan/libVkLayer_wdb_afr.so` named by `VK_IMPLICIT_LAYER_PATH` (an installed WDB of the same layer name is then not
seen); `wdb_smoke --no-fork`, one scenario per process, with the bench's `ASAN_OPTIONS` / `UBSAN_OPTIONS` / `LSAN_OPTIONS` and
two additions without which a real driver's leak reports cannot be attributed:

- **`fast_unwind_on_malloc=0`** (and `malloc_context_size=64`). The default frame-pointer unwinder stops at the first frame
  built without frame pointers. NVIDIA's libraries are, so every allocation made inside the driver had a one- or two-frame
  stack ending in `libnvidia-glcore`, and a layer frame further up (the call the layer forwarded) was invisible: the
  classifier said "not the layer's" for reports it never saw whole. With the DWARF unwinder the same run showed seven
  reports with a layer frame. (The lavapipe bench keeps the fast unwinder. Whether Debian's lavapipe keeps frame pointers
  was not checked; where it does not, the bench's "no leak with a layer frame" covers allocations made by the layer's own
  code but not allocations the driver makes under a call the layer forwards. Not changed in the bench here: it would need
  a bench run to see what it then reports.)
- **`LD_PRELOAD=<libasan>:nodlclose.so`** (`scripts/sanitize/nodlclose.c`, `cc -shared -fPIC -O2 -o nodlclose.so
  nodlclose.c`). The loader `dlclose`s the layer and the ICD at `vkDestroyInstance`; LeakSanitizer's check runs at exit,
  when those modules are unmapped, so their frames print as `<unknown module>` and match neither the layer nor a driver
  rule. The shim makes `dlclose` a no-op for the process. libasan must still come first in `LD_PRELOAD` (the tools load it
  as their first `DT_NEEDED` anyway).

A real driver allocates inside calls the layer forwards and some of those allocations are never freed; `classify.py`
rightly calls each such report the layer's (a layer frame is on the stack). `scripts/sanitize/alloc_site.py <findings file>`
then splits them by the frame that made the allocation: `owner=layer` (the layer's own code allocated: a layer leak; exit
status 1) or `owner=driver` (a driver module allocated and the layer frame only forwarded the call). An `owner=driver`
group is the driver's only after the same scenario without the layer (`WDB_ENABLE=0`) shows the same allocation under the
application's own call, by size and count; the RTX 5080 results record that comparison.
