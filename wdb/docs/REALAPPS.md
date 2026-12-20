# Real programs through the layer (lavapipe sweep)

`scripts/test-realapps-lavapipe.sh` runs third-party open-source Vulkan programs through the layer on lavapipe in Docker. Before
it, only the project's own programs (wdb_smoke, the kit), vkcube and small Direct3D test programs through DXVK and vkd3d-proton had
run through the layer. This file records what the sweep ran, what it found and what is still open.

## How to run it

    scripts/test-realapps-lavapipe.sh [--steps 1,2,3,4,5] [--only triangle,vkmark,godot] [--keep]

It is not part of the standard loop list: it needs the network on its first run and about 2.5 GB of disk in `build-realapps/`
while it runs, and it refuses to start on this Mac with less than 10 GB free. The third-party trees are deleted at the end unless
`--keep` is given. The script header lists the cases, the pass rules and the knobs. Nothing third-party is committed: the script
fetches each program at a pinned commit (Sascha Willems' examples with their glm and asset submodules, vkmark, the
godot-demo-projects demo) or a pinned release with its SHA-512 (the Godot editor binary). A whole run (build cached) takes about
ten minutes with `WDB_REALAPPS_JOBS=5`.

Every layer case runs on the two-device software ICD (`tests/twin_icd`), so device B executes. The cases per program:

| Case | What runs |
|---|---|
| `ref` | no layer; a program that fails here is EXCLUDED |
| `mirror` | `WDB_MODE=mirror` |
| `both` | afr, `WDB_AFR_EXEC=both`, `WDB_AFR_VERIFY=1` at tolerance 0: every frame B hands over is compared bit for bit with A's own |
| `owner` | afr at the defaults (`WDB_AFR_EXEC=owner`, `WDB_AFR_DEPSYNC=auto`) with `WDB_AFR_AUDIT=10` and `WDB_AFR_REPORT=1` |
| `both-dl`, `owner-dl` | `both` and `owner` with `WDBTWIN_DEVLOCAL=1`: the twin ICD shows a discrete card's memory types (below) |
| `ref-vvl`, `mirror-vvl`, `both-vvl` | the Khronos validation layer on a subset of 20 examples; a message id the layer runs print and the reference does not fails the case |

`ref`, `mirror`, `both` and `owner` run with `WDB_TEST_MEM=shadow_cached`, as the AFR bench does. Lavapipe has only `HOST_CACHED`
memory types. The layer treats such memory as memory the CPU reads back (`afr_host_read`), so on lavapipe alone every command
buffer that writes a buffer runs on both devices in owner mode, and a buffer written by the GPU never goes stale on the other
device. The `-dl` cases remove that masking. `WDBTWIN_DEVLOCAL=1` makes both twins show type 0 `DEVICE_LOCAL` only, type 1
`HOST_VISIBLE | HOST_COHERENT` (upload) and then lavapipe's own types (`HOST_CACHED`, readback), as RADV does on a discrete card.
The `-dl` cases run without `shadow_cached`. Owner-mode routing in the `-dl` cases is what the card would see. In the plain
`owner` case it is not.

A case passes when the exit status equals the reference's, with no timeout, a final `MIRROR_STATS` with `b_state=healthy`, no
`MIRROR_B_DEGRADED`, no `MIRROR_LEAK` and no `ERROR` line in the layer log. Two `ERROR` lines are caused by this environment and
are allowed, as in the mirror bench: `MIRROR_ASSERT shadow_gpu_write ... reclassified=1` (from `shadow_cached`), and
`MIRROR_WB fallback=all_pages` when the log says `MIRROR_DIRTY backend=fullcopy` (Docker Desktop's VM has no userfaultfd). Under
afr a case also needs `AFR_INIT state=on`, no `AFR_OFF` and `handover_fail=0`; `both` needs `verify_mismatch=0` and
`verify_ok > 0`; `owner` needs `AFR_AUDIT_STATS mismatch=0`. Programs that need an extension the layer hides run as "hidden"
probes: they must end as they do without the layer, with no crash and no hang.

## What ran (2026-11-19, final run on the commit that adds this text)

(The rows of computecloth and computecullandlod note the results on branch w9-bufwrite, DECISIONS ruling 60, run of the compute
examples, vkmark and Godot on 2026-11-19: 43 PASS, 1 FAIL, computecullandlod `both-dl` for P1; section "Command buffers on both
devices" below.)

- Sascha Willems' examples at `6e1cc299`: 88 built (none failed to build): 78 for the six cases (3 of them excluded), 8 hidden
  probes, 2 headless examples (ref and mirror). 60 frames at 640x360. Slow examples stop at the benchmark's 10 s instead (computeparticles about 30 frames,
  computenbody and computecullandlod about 10).
- vkmark at `83a128d6`: the 13 scenes of its default list, 2 s each (12 000 to 19 000 frames per afr case).
- Godot 4.7.2 (arm64, Forward+ on Vulkan): the `3d/platformer` demo with temporal anti-aliasing on, 60 frames.
- The validation subset: 20 examples.

Totals over 90 programs: 502 PASS, 4 FAIL, 2 KNOWN, 14 HIDDEN (7 probes x 2 cases), 3 EXCLUDED, 28 INFO (reference rows of the
probes and the validation subset). All six cases passed for 72 examples, vkmark and Godot. `RESULTS.txt` of the run and the logs
of every case that did not pass are kept outside the repository, in the lead's scratchpad under `realapps/final/`.

| Program | ref | mirror | both | owner | both-dl | owner-dl | vvl |
|---|---|---|---|---|---|---|---|
| 72 examples (list below), vkmark, Godot | PASS | PASS | PASS | PASS | PASS | PASS | PASS (those in the subset) |
| computecloth | PASS | PASS | PASS | PASS | PASS | **FAIL**: audit 4/5 (R1); PASS since ruling 60 (5/5 audits, buffers compared equal) | not in subset |
| computecullandlod | PASS | PASS | PASS (failed in 2 of 5 earlier runs: P1) | PASS | **FAIL**: `MIRROR_ASSERT shadow_gpu_write ... reclassified=0`, verify frame 1 (U3, P1); since ruling 60 FAIL for verify frame 1 only (P1) | **FAIL**: the same `MIRROR_ASSERT` (U3); PASS since ruling 60 | both-vvl **FAIL**: verify frame 1 (P1); no new message |
| oit | PASS | PASS | PASS | KNOWN: audit 5/5 on one image (A1) | PASS | KNOWN (A1) | PASS |
| bufferdeviceaddress | PASS | HIDDEN (U1) | not run | HIDDEN (U1) | not run | not run | not in subset |
| raytracingbasic, rayquery, descriptorbuffer, shaderobjects, hostimagecopy | PASS | HIDDEN (U2) | not run | HIDDEN (U2) | not run | not run | not in subset |
| texturesparseresidency | PASS | HIDDEN (U2) until ruling 61; PASS since (2026-11-19, w9-sparse e7f1381, steps 1, 2, 6) | PASS (verify_ok=30, mismatch=0) | PASS (audits 5, dsync 8) | PASS (verify_ok=30) | PASS | not in subset |
| descriptorheap | rc 249 (lavapipe lacks the extension) | same as ref | not run | same as ref | not run | not run | not in subset |
| conservativeraster, fragmentshaderbarycentrics, variablerateshading | EXCLUDED: rc 249, lavapipe lacks the extension | | | | | | |
| computeheadless, renderheadless | PASS | PASS | (no swapchain) | | | | |

The 72 examples that passed every case: triangle, trianglevulkan13, pipelines, descriptorsets, dynamicuniformbuffer,
pushconstants, specializationconstants, inlineuniformblocks, pushdescriptors, descriptorindexing, texture, texturearray,
texturecubemap, texturecubemaparray, texture3d, texturemipmapgen, gltfloading, gltfskinning, gltfscenerendering,
vertexattributes, multisampling, multisamplingalphatocoverage, offscreen, radialblur, bloom, hdr, deferred, deferredmultisampling,
deferredshadows, shadowmapping, shadowmappingcascade, shadowmappingomni, ssao, subpasses, inputattachments, stencilbuffer,
computeshader, computeparticles, computenbody, indirectdraw, instancing, occlusionquery, pipelinestatistics, conditionalrender,
multithreading, dynamicrendering, dynamicrenderingmultisampling, dynamicrenderinglocalread, dynamicrenderingsecondary,
dynamicstate, timelinesemaphore, tessellation, terraintessellation, geometryshader, displacement, parallaxmapping,
particlesystem, sphericalenvmapping, distancefieldfonts, textoverlay, imgui, pbrbasic, pbrtexture, pbribl, vulkanscene,
viewportarray, multiview, negativeviewportheight, debugutils, graphicspipelinelibrary, meshshader, gears. In that run computeparticles and
computenbody passed `owner-dl` only because nothing the audit compared depended on their particle buffers (R1); since ruling 60
their compute command buffers run on both devices and the audit compares the buffers.

## Defects and unsupported patterns, most likely on the two-card day first

**R1, fixed by running the writing work on both devices (DECISIONS ruling 60, docs/AFR.md 5.4): state that the GPU keeps in
device-local buffers from one frame to the next was not synchronised under `WDB_AFR_EXEC=owner`.** The pattern is a compute pass
(or any shader) that writes a buffer in `DEVICE_LOCAL` memory through a storage descriptor, read by a later frame: particle
positions, a cloth or physics state, GPU-driven culling or LOD state kept across frames, an exposure value. Under owner mode the
command buffer that writes it was ordinary render work, so it ran only on the frame's owner, and the other card kept its own copy,
which advanced only on its own frames. The dependency synchronisation copies images only (docs/AFR.md section 17); the dependency
report could not name such buffers and the audit compared images only. Measured before the fix in the `-dl` cases, where the work
stayed on one device (`AFR_STATS cbs_both=0`):
- computecloth: two storage buffers of 230 400 bytes (the cloth's particles, read and written in turn every frame; `AFR_DEP_TOP`
  ids 21 and 22, `class=persistent`, `frames_w=60`). The audit found the depth image after the frame different on A and B in 4 of
  5 audits (`AFR_AUDIT_RES ... class=stale_propagated`): two different cloths were presented in turn. In the plain `owner` case the
  same frames passed, because lavapipe's memory put the compute on both devices (`cbs_both=55`).
- computeparticles: the particle storage buffer (8 MiB; the compute pass integrates it every frame). The compute command buffers
  ran only on the owner (`cbs_both=0`, `b_cbs_skipped=22`). The particles are drawn straight into the swapchain image, so the
  audit had nothing to compare and the case passed. By construction each card integrated its own particles on every other frame.
- computenbody: the particle storage buffer (786 432 bytes), the same as computeparticles.

Now (`WDB_AFR_BUFWRITE=both`, the default): a command buffer with a draw or dispatch whose pipeline may write a storage buffer
runs on both devices (`AFR_BOTH_REASON reason=buf_storage cmd=vkCmdDispatch`). In all three examples that is exactly the compute
command buffer of each frame; the graphics command buffer stays on the owner (`AFR_BUFW owner_only_pct=50.0`: one of the frame's two
render command buffers). The audit now compares the written storage buffers too (docs/AFR.md 18.5): computecloth `owner-dl` passes
with 5 of 5 audits equal, 10 buffer comparisons, none different; computeparticles `owner-dl` 3 of 3 audits, 6 buffer comparisons,
none different; computenbody's run is still too short for an audit (9 frames). `WDB_AFR_BUFWRITE=owner` restores the old routing
for measuring what the safety costs; with it the AFR bench's `afr_bufstate` (step 26, a compute step advancing a device-local
buffer every frame) shows the half-speed state on every B frame and the audit reports the buffer (`AFR_AUDIT_BUF ...
result=differ`). Cost: the compute pass runs on both cards; per-program counts are in "Command buffers on both devices" below.
Likelihood on Saturday that a game hits this now: it renders correctly; a game whose main command list carries such a dispatch
gains little from AFR (watch `AFR_BUFW owner_only_pct`).

**D2, fixed, layer: under afr the layer called the core `vkGetPhysicalDeviceProperties2` on an application instance created at
Vulkan 1.0.** The validation layer reported `UNASSIGNED-API-Version-Violation` for 20 of the 20 programs of the validation
subset, in `both-vvl` and not in `mirror-vvl`. The AFR transfer selection (`xfer_select.cpp` `query_host_align`,
`query_max_alloc`), the host-pointer alignment query in `memory.cpp` and the chaos pair's A queries (`hetero.cpp`) took the core
command whenever the dispatch table had it, while `on_instance_created` already knew that such an instance allows only the KHR
spelling (the layer adds `VK_KHR_get_physical_device_properties2` itself: `MIRROR_INSTANCE_EXT`). They now pick the spelling the
instance allows (`props2_pick`, `InstanceState::a_props2`). Regression test: `scripts/test-mirror-lavapipe.sh` 5.21 runs the
`api10_instance` scenario under afr with the validation layer and fails on any `API-Version-Violation`. After the fix, `both-vvl`
shows no new message for any of the 20 programs. Likelihood on Saturday: low. Drivers answer the core command anyway; only a
validation layer below this one reports it.

**U3, fixed (DECISIONS ruling 60, docs/AFR.md 5.4): the CPU read back what the GPU wrote into non-cached host-visible memory and
saw the layer's shadow instead.** computecullandlod keeps its draw statistics in a 28-byte buffer in `HOST_VISIBLE |
HOST_COHERENT` memory. The GPU clears it (`vkCmdFillBuffer`) and a compute shader writes it (storage binding 3), and the CPU reads
it through its mapping every frame. The layer treats non-cached host-visible memory as upload memory that the GPU only reads
(DESIGN.md invariant 18; readback memory is recognised by `HOST_CACHED`) and shadows it, so the CPU read the shadow, never the
GPU's bytes. The detector reported it, once per allocation: `MIRROR_SHADOW_UAV_BIND ... rw=unknown`, then `MIRROR_ASSERT
shadow_gpu_write ... cmd=vkCmdFillBuffer rung=shadow reclassified=0` (an ERROR, which failed `both-dl` and `owner-dl`).
Now the first sign that the GPU may write a shadowed allocation (a transfer into it, or a storage descriptor at a binding not
proven read-only) reclassifies it as memory the CPU reads back: `MIRROR_SHADOW_GPU_READBACK` (WARN, once per allocation, instead
of the assertion), and at every completion point the application can observe (fence waits and status, semaphore waits, queue and
device idle) A's bytes of the range the GPU may write are merged into the shadow as `vkInvalidateMappedMemoryRanges` does (bytes the
CPU changed since the last write-back are kept). A executes the writing work: ruling 60 runs the shader write on both devices and
the xfer variant replays the fill. computecullandlod `owner-dl` now has two such allocations (`MIRROR_SHADOW_GPU_READBACK_TOTAL
allocs=2 merges=50 bytes=1400`) and no ERROR line. Turning B off was not needed: the reclassification is sound because a correct
program reads GPU results only after such a completion point. Regression test: wdb_smoke `gpu_upload_state` (a dispatch writes
upload-class memory, the CPU reads it after each fence wait and writes a word of its own in between), AFR bench 26.7 on the twin
with `WDBTWIN_DEVLOCAL=1`, no layer, mirror and owner; with `WDB_TEST_MEM=no_gpu_readback` (the negative control) it fails.
Reworked on 2026-11-20 (review finding F3; DESIGN.md invariant 20a, AFR.md 5.4): in Cyberpunk 2077 the descriptor-time
reclassification merged vkd3d-proton's upload chunks at every completion point (6 to 11 s per frame). Now only a recorded write
(a transfer's bytes, or a draw or dispatch whose pipeline writes the binding) counts, per submit, merged once that submit is known
done; vkd3d-proton's UPLOAD-heap buffers (created without `TRANSFER_DST`) are never counted. What to read in a game's log to see
the merge's cost per frame (`MIRROR_GPU_WRITTEN merges_per_frame= merged_bytes_per_frame=`): AFR.md 5.4.
Not covered: a program that reads such memory while the GPU still writes it (no completion point in between) sees the bytes of
the last completion point; writes through device addresses are not detected. The DXVK bench's 6.3 (a D3D11 Map READ of a STAGING
texture under `WDB_TEST_MEM=shadow_cached`, which returned the shadow's stale bytes before) now reads the GPU's bytes in all but
0-1 of its readbacks per run (three runs on 2026-11-19: 1, 0, 1 mismatches); the cause of the remaining one is not determined (a
likely one: DXVK learns that the copy finished by polling a timeline value, `vkGetSemaphoreCounterValue`, which is not a merge
point), so 6.3 counts the mismatches without judging them. Look for `MIRROR_SHADOW_GPU_READBACK`; a
`MIRROR_ASSERT shadow_gpu_write` with `reclassified=0` now means the merge was impossible for that allocation.

**U1, unsupported by design, not graceful: a program that enables `VK_KHR_device_group` fails `vkCreateDevice`.** The layer hides
device groups (DESIGN.md D5). Sascha Willems' `bufferdeviceaddress` enables `VK_KHR_device_group` (with
`VK_KHR_buffer_device_address`) without checking that it is offered. It prints `Enabled device extension "VK_KHR_device_group" is
not present at device level` and exits with status 249 after `vkCreateDevice` returns `VK_ERROR_EXTENSION_NOT_PRESENT`. Without
the layer it runs. The layer behaves as documented (the extension is not listed); the program does not check. A game that enables
an extension without checking fails the same way, whichever hidden extension it is. The bench now runs it as a hidden probe.
Not fixed: whether to keep hiding `VK_KHR_device_group` (its commands are core in Vulkan 1.1) is a design decision. Likelihood on
Saturday: low. DXVK and vkd3d-proton check what is offered.

**U2, unsupported by design, graceful: ray tracing, descriptor buffers, shader objects, host image copy (sparse residency until
ruling 61).** Since ruling 61 (2026-11-19, DESIGN.md "D8 reversed: the sparse mirror") sparse is shown when A and B agree, which
the twin's two lavapipe devices do, and texturesparseresidency runs in every case of `scripts/test-realapps-lavapipe.sh` (moved
from the hidden probes to the example list).
Lavapipe offers them, so the probes run without the layer. With it, each program reports the missing extension or feature
(`VK_KHR_acceleration_structure`, `VK_EXT_descriptor_buffer`, `VK_EXT_shader_object`, `VK_EXT_host_image_copy`: status 249;
texturesparseresidency: "Sparse binding not supported", status 248) and stops, with no crash and no hang. This is the documented
behaviour (DESIGN.md, `codegen/ext_policy.txt`). Likelihood on Saturday: moderate for a DXR title through vkd3d-proton, which then
runs without DXR or refuses to start.

**A1, a diagnostic false positive: the audit reports an image whose values depend on the order of GPU atomics.** oit (order
independent transparency) clears an `R32_UINT` storage image of list heads and a node counter every frame. The fragment shader
appends nodes with `atomicAdd` and links them with `imageAtomicExchange`, so the head indices depend on the order in which
fragments run, which differs between two devices and between two runs. The audit compares that image between A and B and
reports `class=stale_propagated` in 5 of 5 audits. The presented frames are identical (`both` verifies 30 of 30 bit for bit). The
bench judges this KNOWN (`KNOWN_AUDIT` in the script). Effect on Saturday: none on rendering. The audit is off by default; with
it on, such an image is a false lead.

**D1, fixed (commit `2fbe962`): every Vulkan 1.0 program crashed inside `vkCreateInstance` in mirror and afr mode on a Mesa
system.** An application that asks for `apiVersion` 1.0 without `VK_KHR_get_physical_device_properties2` (Sascha Willems'
examples do) makes the layer add that extension for A's identity queries (`MIRROR_INSTANCE_EXT`). To check that the extension
was offered, `prepare_instance_create` (`src/layer/mirror/instance.cpp`) called the next layer's
`vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties")` before the instance existed. Mesa's
`VK_LAYER_MESA_device_select` (installed with lavapipe and with RADV, so present on the test machine) looks up its instance
record for any name other than the global creation commands and dereferences the missing record. The result was a segmentation
fault inside the application's `vkCreateInstance`, with an empty layer log. Fix: nothing is queried before the instance exists.
The extension is added, and when the chain answers `VK_ERROR_EXTENSION_NOT_PRESENT` the layer restores the chain link and creates
once more with the application's own create info (`src/layer/entry.cpp`). Regression test: wdb_smoke `api10_instance`,
`scripts/test-mirror-lavapipe.sh` 5.21 (passed on this commit). Every 1.0 program of the sweep now runs in mirror and afr.

**P1, the program: computecullandlod writes a uniform buffer that an already submitted compute pass reads.** Each frame it
submits the culling compute pass, which reads `uniformBuffers[currentBuffer]` (the frustum planes), and only then writes that
buffer from the CPU (`updateUniformBuffer`) before submitting the graphics work. On frame 1 the buffer is written for the first
time, so whether the compute pass sees the zeros or the frustum depends on timing. The device that runs later sees the new value,
and AFR's verify finds frame 1 different (`AFR_VERIFY frame=1 result=mismatch`, in 7 of the day's 14 runs of the `both`-type cases,
and in every run under the validation layer, which slows the program; every later frame matches because the camera does not
move). The same race exists without the layer, on one device.
Not a layer defect. Since ruling 60 the race also shows in the buffer audit (docs/AFR.md 18.5) of the `owner-dl` case, in about
one run of three: frame 1's culling pass now runs on both devices, one of them may read zero frustum planes and then writes the
LOD fields of every record of the indirect draw buffer, while later passes write them only for visible objects. Records of
objects that are not drawn (`instanceCount` 0 on both devices) keep different `indexCount` / `firstIndex` for good:
`AFR_AUDIT_BUF ... size=5242880 ... diff_bytes=16 first_diff=0 diff_words=8 a=6801000000000000 77fa0000... b=0000...` (A: index count
360, first index 64119, instance count 0; B: zeros). Nothing that is drawn differs; the bench judges this KNOWN (`KNOWN_AUDIT_BUF`
in the script) when it is the only finding.

**Lavapipe:** conservativeraster, fragmentshaderbarycentrics and variablerateshading need extensions lavapipe does not offer
and fail without the layer (excluded). descriptorheap fails the same way with and without the layer.

**Bench defects found and fixed on the way:** the judging step ended the whole run with status 141 and no table (a
`grep ... | head -1` under `pipefail` in an assignment; the pilot's run ended the same way). The two environment `ERROR` lines
above failed every layer case. vkmark ran each scene for one frame (`duration=0`). The `dsync=` field matched several fields.

## Cross-frame state in GPU-written buffers

See R1 (fixed by ruling 60). Under the card's memory types, the examples that keep state in GPU-written device-local buffers
(computecloth: two 230 400-byte particle buffers; computeparticles: an 8 MiB particle buffer; computenbody: a 786 432-byte
particle buffer) had that state unsynchronised in owner mode before the fix. Now their compute command buffers run on both
devices and the audit compares the buffers themselves (the bench's owner notes show `audit_bufs=<compared>/<different>`). On
plain lavapipe all three passed before as well, because every buffer is in `HOST_CACHED` memory and the layer runs the writing
command buffers on both devices (`rb_storage`). particlesystem (CPU-simulated particles uploaded each frame) and computeshader
(storage images, synchronised as images) are not affected.

## Command buffers on both devices (ruling 60's cost, counted on lavapipe)

Run of 2026-11-19 on branch w9-bufwrite (`--steps 1,2,4,5,6 --only` the compute examples, vkmark, Godot; 43 PASS, 1 FAIL:
computecullandlod `both-dl`, verify frame 1, the program's own race P1). `AFR_BUFW` of the process that rendered, under owner
mode at the defaults: render command buffers submitted, those that ran on the frame's owner only, those that ran on both devices,
of them those with a buffer-write reason, and those that ran on both devices for that reason alone (they would have run on the
owner only before ruling 60). `owner` uses lavapipe's own memory (every buffer is readback memory, so `rb_storage` already sent
the same command buffers to both devices); `owner-dl` the card-like memory types, where the count is what a card would see.

| Program | Case | Frames | Render cbs (per frame) | Owner only (share) | On both | With a buffer write | Only for that | Reasons (`AFR_BOTH_REASON`) |
|---|---|---|---|---|---|---|---|---|
| computecloth | owner-dl | 60 | 110 (1.8) | 55 (50 %) | 55 | 55 | 55 | `buf_storage` (vkCmdDispatch) |
| computeparticles | owner-dl | 31 | 56 (1.8) | 28 (50 %) | 28 | 28 | 28 | `buf_storage` |
| computenbody | owner-dl | 9 | 18 (2.0) | 9 (50 %) | 9 | 9 | 9 | `buf_storage` |
| computecullandlod | owner-dl | 12 | 22 (1.8) | 11 (50 %) | 11 | 11 | 11 | `buf_storage` |
| computeshader | owner-dl | 60 | 110 (1.8) | 110 (100 %) | 0 | 0 | 0 | none (storage images only) |
| vkmark (13 scenes) | owner-dl | 10 595 | 6 659 (0.6) | 6 659 (100 %) | 0 | 0 | 0 | none |
| Godot 3d/platformer, TAA | owner-dl | 61 | 109 (1.7) | 55 (50 %) | 54 | 54 | 0 | `rb_storage`, `buf_storage` (vkCmdDrawIndexed) |
| Godot 3d/platformer, TAA | owner | 61 | 109 (1.7) | 0 (0 %) | 109 | 54 | 0 | `rb_shadow`, `rb_storage`, `buf_storage` |
| computecloth, computeparticles, computenbody, computecullandlod | owner | | | 50 % | | all of them | 0 | `rb_storage`, `buf_storage` |

In the four compute examples that keep GPU state, the compute command buffer of every frame now runs on both devices; the graphics
command buffer stays on the owner. vkmark and computeshader write no buffer from a shader and are unchanged. Godot's frame already
ran on both devices for `rb_storage` (a storage descriptor names readback memory); its draws also write storage buffers, so with
the knob `owner` its main command buffer would still run on both for `rb_storage`: ruling 60 costs Godot nothing more. The
measured frame rates on the card are in docs/AFR.md 5.5 (the Direct3D test programs: no command buffer affected).

Godot's Forward+ frame with temporal anti-aliasing passes every case, `owner-dl` included. The dependency synchronisation copies
the TAA history (`RenderBuffer taa/history`, `taa/temp`, `taa/prev_velocity` in `AFR_DEP_TOP`) on 60 of 61 frames, 67 MB per
copy on average. In owner mode each frame's main command buffer still runs on both devices (`cbs_both=54`, `AFR_BOTH_REASON
reason=rb_storage`: a storage descriptor names a buffer in readback memory). The frames are correct, but Godot gets little of the
AFR speed-up; the same holds for any game that binds a readback buffer as a storage buffer in its main command buffer.

## API patterns

Known to work through the layer in mirror, afr both (verified bit for bit) and afr owner, on the twin ICD, with lavapipe's memory
and with a discrete card's memory types:
- an API 1.0 instance with the internal extension added, through Mesa's device_select layer (D1, D2 fixed);
- legacy render passes and subpasses, input attachments, dynamic rendering (also with multisampling, local read and secondary
  command buffers), multiview, viewport arrays, negative viewport height;
- descriptor sets, dynamic uniform buffers, push constants, push descriptors, inline uniform blocks, descriptor indexing,
  specialization constants, graphics pipeline libraries, dynamic state;
- textures of every kind the examples use (arrays, cube maps, cube map arrays, 3D, mip generation by blits), glTF loading and
  skinning;
- offscreen rendering, deferred shading (also multisampled), shadow maps (cascaded, omnidirectional), SSAO, bloom, HDR, PBR with
  image-based lighting;
- compute: storage images, compute culling into indirect draws with statistics read back from upload memory (U3, fixed),
  CPU-simulated particles, GPU-simulated particles and cloth kept in device-local storage buffers (R1, fixed: their compute command
  buffers run on both devices);
- indirect draws, instancing, occlusion queries, pipeline statistics, conditional rendering, timeline semaphores, multithreaded
  command buffer recording, tessellation, geometry shaders, mesh shaders, debug utils names, ImGui overlays;
- vkmark's 13 default scenes;
- Godot 4.7's Forward+ renderer with TAA (history images synchronised by the dependency synchronisation).

Known not to work:
- enabling a hidden extension without checking that it is offered (U1), and the hidden features themselves (U2).

## Sparse on real drivers (2026-11-20)

The first runs of the sparse mirror (ruling 61) on real GPUs, on the owner's PC: an RTX 5080 (NVIDIA 615.78.08) and the CPU's
integrated Radeon 610M (RADV, Mesa 26.2.5), CachyOS, kernel 7.3, KDE on Wayland with the monitors off. Layer: join-l f8e70be. No
isolation mode. Every case under `flock ~/wdb-test/.gpu.lock`, one at a time, the kernel log read after each: no amdgpu, NVRM,
Xid, reset, hang or OOM message in any of them.

`wdb_smoke --scenario sparse --frames 60 --width 640 --height 360 --present-mode immediate --no-bda` with `WDB_TEST_SAME_DEVICE=1
WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 WDB_TEST_MEM=no_shared WDB_AFR_TRANSPORT=memcpy WDB_BUDGET_PCT=50` (every allocation
B executes into is B's own: rungs shadow and readback):

| GPU (A and B) | mode | result | MIRROR_SPARSE | bind calls / binds A / binds B / unbinds B | frames | AFR |
|---|---|---|---|---|---|---|
| Radeon 610M | mirror | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | - |
| Radeon 610M | afr exec=both, verify | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | frames_b=30, verify_ok=30, mismatch 0 |
| Radeon 610M | afr exec=owner | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | frames_b=30, handover_fail=0 |
| RTX 5080 | mirror | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | - |
| RTX 5080 | afr exec=both, verify | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | frames_b=30, verify_ok=30, mismatch 0 |
| RTX 5080 | afr exec=owner | pass | shown=1 same_device | 5 / 8 / 8 / 2 | 60, bad=0 | frames_b=30, handover_fail=0 |

Every other `sparse_*` counter was 0 (no refusal, no missing B half, no failure, no requirement difference); no
`MIRROR_B_DEGRADED`; `b_state=healthy`. The cross-vendor pair (`WDB_TEST_CHAOS=1`, the RTX 5080 as A, the Radeon 610M as B,
mirror) hides sparse: `MIRROR_SPARSE shown=0 reason=mismatch detail=feature:sparseResidency2Samples`; the scenario skips.

`d3d12_tiled` through `scripts/run_translate_hw.sh --programs d3d12_tiled --frames 60` (one card as both devices; the Radeon 610M
with `VKD3D_FILTER_DEVICE_NAME=RADV DXVK_FILTER_DEVICE_NAME=RADV` in the environment). Proton 9.0-4f has vkd3d-proton
d686616d, Proton Experimental 11.0-20261105c has vkd3d-proton 563eb6ca:

| GPU | Proton | plain | sparse_hide | mirror | afr_both | afr_owner |
|---|---|---|---|---|---|---|
| RTX 5080 | 9.0 | pass, max 12_2, tier 3 | refused (expected) | pass, max 12_1, tier 3 | pass | pass |
| RTX 5080 | Experimental | pass, max 12_2, tier 4 | refused (expected) | pass, max 12_1, tier 4 | pass | pass |
| Radeon 610M | 9.0 | pass, max 12_2, tier 3 | refused (expected) | pass, max 12_1, tier 3 | pass | pass |
| Radeon 610M | Experimental | pass, max 12_2, tier 4 | refused (expected) | pass, max 12_1, tier 4 | pass | pass |

Every device was created at feature level 12_0 (`requested_fl=0xc000`); "max" is the highest level the device reported, "tier"
its `TiledResourcesTier` (the tier follows the vkd3d-proton version, not the driver); heap tier 2 everywhere. With the layer the
highest level is 12_1, without it 12_2: the mirror policy hides what 12_2 needs (ray tracing and mesh shaders), as before. In
every pass the texel of the mapped tile (1,1), the six readbacks and the remap of tile (0,0) at frame 30 were right. "Refused":
the Proton log's `Feature level 0xc000 is not supported`, `reason=create_device_fl_c000_hr_0x80070057`, exit 3, the runner's
`PASS (expected refusal)`, as the game was refused on 2026-11-19. In the layer's runs vkd3d-proton uses buffer device addresses,
so B is record-only on one card without isolation (`b_exec=record_only`, `AFR_INIT state=off reason=record_only`): B got the
binds' semaphores and none of the binds (`sparse_binds_b=0 sparse_skipped_record_only=5` with Proton 9, 4 with Experimental).
On the Radeon 610M vkd3d-proton could not create its swapchain (`Failed to create swapchain, vr -3`, with and without the layer;
the program draws offscreen and its readbacks do not depend on it).

The older programs once on the RTX 5080 with Proton 9: `d3d11` mirror and afr_both pass (afr_both: frames_b=30, verify_ok=30,
mismatch 0; DXVK uses no buffer device addresses, so B executes); `d3d12_tri` mirror and afr_both pass (afr_both: record-only B,
AFR off). The first d3d11 runs used the layer's default rung (`dmabuf`, one allocation imported by both devices while B executed
on the same card: against the hardware rule) and logged `MIRROR_MEM host rung dmabuf fell back to shadow for an allocation
(dmabuf_import_failed) type=4 flags=0x7 class=rebar`; both passed; they were repeated with `WDB_TEST_MEM=no_shared
WDB_AFR_TRANSPORT=memcpy` and passed again (every allocation shadow, verify_ok=30).

One runner fault was found and fixed: the `sparse_hide` control accepted any refusal of the 12_0 device. A first Radeon 610M run
with a device filter that matched no GPU failed with hr 0x887a0002 (DXGI_ERROR_NOT_FOUND: no adapter), and the control called it
the expected refusal. It now passes only on hr 0x80070057 (`tests/tools/test_run_translate_hw_sparse_control.py`).

## What was not covered

No real GPU: lavapipe on arm64 in Docker, two lavapipe devices behind the twin ICD. Nothing here measures timing, frame pacing or
speed-up. The `-dl` memory types imitate a discrete card's kinds of memory, not its sizes or ReBAR. Not run: a Direct3D game
through DXVK or vkd3d-proton (only the project's own small Direct3D programs ran, in the DXVK and vkd3d benches), Proton or Wine,
Wayland, more than one queue family (lavapipe has one, so no async compute), present modes other than the examples' own,
swapchain recreation on resize. Godot ran one demo for 61 frames. Ray tracing and the other hidden features ran only as probes.
The validation layer ran on 20 of the 79 examples.

## Unigine Superposition through Zink (2026-11-20)

The third real engine through the layer on real hardware, and the first native Linux one: the Unigine Superposition benchmark 1.1
(UNIGINE 2.5, OpenGL 4.4 core) on the owner's PC: RTX 5080 (NVIDIA 615.78.08) and the CPU's Radeon 610M (RADV, Mesa 26.2.5),
CachyOS, kernel 7.3, KDE on Wayland with the monitors off, the benchmark in an XWayland window. OpenGL does not pass through a Vulkan
layer, so the benchmark ran on Mesa's Zink (OpenGL on Vulkan): its frames are then Vulkan work the layer sees. Layer: join-l
f55f292 (and, for the read-back comparison, w10-readback 45662e3 built unchanged). Started over ssh, unattended, one case at a time
under `flock ~/wdb-test/.gpu.lock`, the kernel log read after each: no amdgpu, NVRM, Xid, reset, hang or OOM line after any of the 45
GPU cases (44 benchmark runs, one wdb_smoke run) or the 3 builds. No isolation mode (`WDB_TEST_ISOLATE`) was used.

### How it was run

The engine binary is started directly (not the Qt launcher) from `/opt/unigine-superposition/bin`, windowed, vsync off, sound off:

    ./superposition -video_app opengl -video_vsync 0 -video_mode -1 -video_fullscreen 0 -video_width 1280 -video_height 720 \
      -virtual_width 1280 -virtual_height 720 -project_name Superposition \
      -console_command "world_load superposition/superposition && render_manager_create_textures 1" -sound 0 -mode 0 -frame 900

`-mode 0` alone runs the whole benchmark (17 scenes, about 3.5 minutes at this size on the RTX 5080, then a result screen that waits
for a click; the result is also printed to stdout as `Benchmark results:` and a base64 block: minimum, maximum, average fps as
floats, the per-scene figures, the score). `-mode 0 -frame 900` renders frame 900 of the camera path in a loop until stopped (the
same frame every time: a stable load, used for every number below); `-mode 0 -scene <n>` loops one scene. Both run until the process
is stopped; `-stress_duration` made the free edition quit at once. The default preset is 1 (Medium), which renders at 1920x1080
whatever the window size (`render_virtual_resolution 1920 1080`; `-virtual_width 2560` gives `Benchmark failed (incorrect settings)`
and stays at 1920x1080): every figure here is a 1920x1080 Medium frame scaled into the window. Each case ran under `timeout -s INT`;
the engine aborts on SIGINT (SIGABRT, a core dump: the benchmark's own handler; use `-s KILL` to avoid the dumps).

Frame rate: MangoHud's log (`MANGOHUD=1 MANGOHUD_CONFIG=fps_only,autostart_log=25,log_duration=20,log_interval=0,output_folder=...`),
20 s after 20-25 s of loading. For native OpenGL its OpenGL hook (`LD_PRELOAD=/usr/lib/mangohud/libMangoHud_shim.so`; with
`no_display` it logs nothing); under Zink the OpenGL hook logs nothing, so its Vulkan layer (the system's `MangoHud.x86_64.json` copied
into the private manifest directory next to the layer's manifest). Zink: `__GLX_VENDOR_LIBRARY_NAME=mesa
MESA_LOADER_DRIVER_OVERRIDE=zink`, the GPU chosen by `VK_LOADER_DRIVERS_SELECT=*nvidia*` (or `*radeon*`), `MESA_SHADER_CACHE_DIR` in
the lane directory. The layer through `VK_IMPLICIT_LAYER_PATH=<private manifest dir> XDG_DATA_HOME=<empty dir>` (never the kit in
`~/.local`), `WDB_PROCESS=superposition WDB_GPU_A=0000:01:00.0 WDB_BUDGET_PCT=50`. The runner (`run.sh`), the case lists and every
log are kept with the lane's notes (scratchpad `tester/superpos/`).

### Results

| Case | Command (beyond the above) | fps | What the layer said |
|---|---|---|---|
| OpenGL, NVIDIA driver | - | 380 (full benchmark: avg 383.3, min 316.4, max 469.3) | - |
| OpenGL, radeonsi, Radeon 610M | `__GLX_VENDOR_LIBRARY_NAME=mesa DRI_PRIME=pci-0000_79_00_0` | 11.4 | - |
| Zink, RTX 5080 | Zink | 335.6 | - |
| Zink, Radeon 610M | Zink, `*radeon*` (with and without `DRI_PRIME`, `MESA_VK_WSI_DEBUG=linear`, `noshm`, `sw`) | does not start | - (not the layer: same without it) |
| recon | `WDB_ENABLE=1 WDB_MODE=recon` | 334.2 | clean; see below |
| recon, policy hidden | `+ WDB_HIDE=policy` | 339.9 | runs (Zink loses VK_EXT_descriptor_buffer and falls back) |
| mirror, one card | `WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_AFR_REPORT=1` | 215.9 (whole benchmark from the start: 214.5) | `SameShared app_bda=1 b_exec=record_only host_rung=direct_a`; b_state healthy, drops_unexpected 0, no ERROR |
| mirror, shadowed memory | `+ WDB_TEST_MEM=shadow` | 51.8 | read-back merge: 209 merges/s, 35 MB/s |
| as above, merge off | `WDB_TEST_MEM=shadow,no_gpu_readback` | 175.0 | `MIRROR_ASSERT shadow_gpu_write` (ERROR) for the three transform-feedback buffers |
| as above, w10-readback build | `WDB_TEST_MEM=shadow` | 174.8 | 0 merges in steady state (9 in the first seconds), no ERROR |
| chaos pair, mirror | `WDB_TEST_CHAOS=1 WDB_GPU_B=0000:79:00.0 WDB_TEST_CHAOS_B_MAX_MB=2048` | 217.7 | `TwoCard hetero=1 b_exec=record_only b_exec_reason=chaos_bda_unreplayed` |
| chaos pair, afr both + verify | `+ WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1` | 217.5 | `AFR_INIT state=off reason=hetero` (B records only) |
| one card, afr owner (defaults) | `WDB_TEST_SAME_DEVICE=1 WDB_MODE=afr` | 215.5 | `AFR_INIT state=off reason=record_only` |
| Zink, Radeon 610M, mirror | as the Zink row plus the layer | does not start | the same swapchain failure |

B executing on one card (RTX 5080 as A and B; `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=no_shared
WDB_AFR_TRANSPORT=memcpy`: every host-visible allocation is each device's own, rung shadow; the default would have been `dmabuf`,
`MIRROR_MEM_INIT host_rung_ceiling=dmabuf`, in a dry run). Forced because Zink enables bufferDeviceAddress, but a diagnostic build (a
counter in `hw_vkGetBufferDeviceAddress*`, not committed; it logs in the `bda` smoke scenario) saw **no** address query from Zink in
75 s of mirror mode or in any of these runs:

| Case | join-l fps | w10-readback fps | AFR |
|---|---|---|---|
| mirror | 62.3 (merges 249/s, 42 MB/s) | - | - |
| afr both, verify at tolerance 0 | 60.7 (merges 244/s) | 114.1 (0 merges) | verify_ok=1813 / 4301, verify_mismatch=0, handover_fail=0, presents_stale=0 |
| afr owner (defaults) + `WDB_AFR_AUDIT=10` | 24.0 | 28.7 | audits 151 / 205, all `result=ok mismatched=0 claim_broken=0` (each audit about 160 ms: the audit sets the rate) |
| afr owner (defaults) | 33.2 | 43.5 | handover_fail=0, presents_stale=0; the present takes 16.0 ms p50 (the dependency synchronisation) |

### What the engine asks of Vulkan through Zink (recon, RTX 5080)

- One queue does everything (family 0); Zink also creates a queue on family 5 and never submits to it. Presents come from Zink's
  flush thread (`zfq0`), acquires from its driver thread (`gdrv0`). Per frame 3 submits and 4 command buffers (p50; up to 233 / 386 in
  loading frames). Three swapchains: two FIFO ones destroyed at start, then IMMEDIATE (vsync 0). 194 allocations, every one with
  `MEMORY_ALLOCATE_DEVICE_ADDRESS`.
- Features: bufferDeviceAddress, the sparse features (sparseBinding, residency buffer, image 2D/3D, 2-16 samples, aliased) and 257 others
  enabled; **no** vkQueueBindSparse in any run. The only enabled extension the mirror policy hides is VK_EXT_descriptor_buffer; with
  `WDB_HIDE=policy` Zink takes its other descriptor path at the same speed. In mirror mode the device is created with 34 extensions
  (65 under recon): the policy's allow list; nothing failed.
- Transform feedback into host-visible memory (`MIRROR_UPLOAD_GPU_WRITE ... cmd=vkCmdBindTransformFeedbackBuffersEXT`, three to four
  allocations of 2-10 MB, type 4 = device-local host-visible).

### Findings

1. **The layer keeps B recording only for Zink although Zink never asks for an address (layer rule, not fixed).** Zink enables
   bufferDeviceAddress and allocates every block with `DEVICE_ADDRESS`, so `app_bda=1`: on one NVIDIA card `SameShared` gives
   `b_exec=record_only`, and on the chaos pair H11 gives `chaos_bda_unreplayed`, which `WDB_TEST_B_EXEC=full` deliberately cannot
   override. With B forced on one card the engine ran for thousands of frames with B executing and every verified frame exact. A
   rule that decides on the first `vkGetBufferDeviceAddress*` / opaque-capture query instead of the feature bit (B executes until the
   first query; that query degrades B, or ends AFR, before the address is returned to the application) would let B execute for Zink,
   and so for every OpenGL program through Zink, on both pairs. Not small: it moves a creation-time decision to run time, and the
   chaos pair's B is the integrated GPU that H11 protects from page faults. Not built; for the lead.
2. **Zink on the Radeon 610M cannot present to an XWayland window here (Mesa/RADV WSI with the NVIDIA-driven X server, not the
   layer).** `CreateSwapchainKHR failed with VK_ERROR_INITIALIZATION_FAILED` / `zink: could not create swapchain` with `DRI_PRIME` (also
   with `MESA_VK_WSI_DEBUG=linear` or `noshm`; `sw` gives `VK_ERROR_INVALID_EXTERNAL_HANDLE`), `GLXBadCurrentWindow` on
   `X_GLXSwapBuffers` without it; the same with and without the layer and MangoHud. Native OpenGL on the same GPU (radeonsi through
   PRIME) runs at 11.4 fps. So the one-card cases on the integrated GPU were not run.
3. **The join-l read-back merge bites on a real engine (layer; fixed on w10-readback).** Whenever host-visible memory is shadowed (B
   executing, or `WDB_TEST_MEM=shadow`), the transform-feedback buffers are reclassified (`MIRROR_SHADOW_GPU_READBACK`) and merged
   about 210-250 times a second (35-42 MB/s). Frame rate: 175 -> 52 in mirror with shadowed memory, 114 -> 61 in afr both. The
   w10-readback build merges nothing in steady state and runs at the speed of `no_gpu_readback`, without that knob's
   `MIRROR_ASSERT shadow_gpu_write` errors; its afr both frames verify exactly (4301 of 4301).
4. **Frame to frame the engine carries about 190 MB (persistent class).** `AFR_DEP_TOTAL`: `obs_p50=190001446` bytes, `e_read_img`
   181 MB per frame; the top 24 images are all persistent (197 MB) and all written and read in nearly every frame: 1920x1080 targets in
   R16G16B16A16_SFLOAT (one with 11 mips, 24.7 MB), B10G11R11_UFLOAT (one with 11 mips), R8G8B8A8_UNORM (five), R8G8_UNORM (three),
   R32_UINT, R16G16_SFLOAT, R16_SFLOAT (11 mips), R8_UNORM, a 1280x720 D24S8 and four 960x540 / 480x1080 targets. As with Cyberpunk, an
   OpenGL frame that draws over a target without clearing or invalidating it is a read of last frame's contents (Zink uses
   `LOAD_OP_LOAD` then). In owner mode the dependency synchronisation promoted 87 images (319 MB in all; reasons persistent 42,
   unknown 43, transient 2) and costs 16 ms in each present (memcpy transport, one card): owner mode (43.5 fps) is slower than both
   devices doing everything (114.1 fps). On two cards the copy crosses PCIe: 190 MB per owner change is about 6 ms at
   PCIe 5.0 x8 (about 30 GB/s), each frame.
5. **The buffer-write rule sends about 60 % of render command buffers to both devices.** `AFR_BUFW`: owner_only_pct 38.9-43.0,
   render 1.6 and owner-only 0.6-0.7 command buffers per frame; reasons (`AFR_BOTH_REASON`): `buf_xfer` (transform feedback,
   `vkCmdBeginTransformFeedbackEXT`) and `rb_storage` (a storage descriptor names a buffer in read-back memory).
6. **The benchmark aborts with a core dump when stopped with SIGINT (benchmark).** 35 dumps (about 300 MB each before compression,
   4.3 GB of zstd files left in `/var/lib/systemd/coredump`, root's directory) from this lane. Stop it with SIGKILL next time.
7. **`AFR_DEP_SYNC_TOTAL` is written only at device destruction (layer reporting gap, not fixed).** A program stopped from outside never
   writes it, so the dependency-sync cost per frame came from `AFR_DEP present_us` instead.

### What was not run

A frame rendered on the second GPU of another vendor (the chaos pair's B never executes: finding 1); any case on the integrated GPU
as A (finding 2); 2560x1440 rendering (the Medium preset renders 1920x1080; other presets were not tried); the full 17-scene benchmark
with the layer (one 150 s mirror run of it, the rest used frame 900); timing on two cards.
