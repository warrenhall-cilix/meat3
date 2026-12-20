# P5-recon: observe-only dependency recon (`WDB_AFR_REPORT`), build spec

Package of Stage 2b, ARCH D6. Written 2026-11-17 against the Stage 2a snapshot `scratchpad/wt/kit/wdb` (functions are
named; line numbers are approximate because reviewers are editing the same files). "A" is device 0, "B" device 1.
Everything here observes device A's recording and submission only. It never calls B, never changes a command, a
submit, a present, a wait result or a counter of `MIRROR_STATS` / `AFR_STATS`.

## 0. What the package delivers

1. A **record-time access log** per command buffer recording (`dep::DepLog`, hung off `CbState::dep`), filled by
   generated hooks in A's pass of every `mirror_vkCmd*` and by the hand-written command-buffer functions.
2. A **tracker** per device (`dep::Tracker`, `MDev::dep`) that applies each log at submit, in submit order, to the frame
   that is current, keeps per image subresource and per device-memory byte range the last GPU write and the first
   event of the current frame, and closes the frame at the application's present.
3. **Output**: one `AFR_DEP` line per frame, `AFR_DEP_TOTAL` + `AFR_DEP_TOP` (the table of the largest persistent
   resources) every `WDB_AFR_REPORT_PERIOD_S` and at device destroy, optional `AFR_DEP_RES` detail lines.
4. **`tools/log2summary.py`**: a section "AFR dependency recon" with the per-frame distributions, the table, the layer's
   own CPU cost, and a verdict "pure AFR / AFR with transfers / fixed temporal tail / no-go / inconclusive" from the
   cost model of `research/interframe-dependencies.md` section 3, with every threshold printed.
5. A `wdb_smoke` scenario `dep_history` with known inter-frame dependencies of every kind, which prints the expected
   per-frame numbers, and bench step 7 of `scripts/test-afr-lavapipe.sh`.

It works in `WDB_MODE=mirror` and `WDB_MODE=afr`, with `b_exec=full` and with `b_exec=record_only` (Darktide on one RX
9070 XT today: `app_bda=1` forces record_only, `facts.md` section 3). In `WDB_MODE=recon` it is off (one INFO line).

## 1. Model: what is measured and why it is the AFR question

The recon answers, for an application that is running normally (mirror, any `b_exec`): *if frames alternated between
two devices under AFR exec=owner with the D4 xfer variant, which bytes would the device rendering frame N+1 read
stale, and where in the frame are they written and read?*

### 1.1 Origin of a write

Every GPU write the layer can see gets an **origin**:

| Origin | Which writes | Why |
|---|---|---|
| `render` | attachments of render scopes (load / store / resolve, `vkCmdClearAttachments`), declared shader writes (barrier `srcAccessMask` with a shader-write bit: UAV / storage writes), transform-feedback writes, and any transfer write whose **source** unit was render-origin at that moment ("derived") | under AFR exec=owner these run on the frame's owner only (render scopes and draws / dispatches are not in the D4 xfer variant) |
| `replicated` | transfer commands (copies, blits, resolves, image clears, fills, updates, query-result copies, buffer markers) whose sources are not render-origin: uploads from host memory, clears to constants | D4 executes every transfer command outside render scopes on both devices, so the result is current on both |

Only render-origin content creates AFR dependencies. A replicated full overwrite makes a unit "current on both"
again. `kCbBoth` routing is deliberately ignored for origin: the recon models AFR proper (render work on the owner only)
and reports the command buffers that Stage 2a would still force onto both devices as a separate cost (section 6).

### 1.2 Units

- **Image unit** = one subresource (mip level, array layer) of a `VkImage`, aspects merged. When `mips * layers > 64`
  the unit is one mip level with all its layers (an event that covers only some layers of such a unit is *partial*).
- **Buffer unit** = a byte range of a `VkDeviceMemory` allocation (`bind_off + buffer offset`), never a `VkBuffer`:
  vkd3d-proton sub-allocates D3D12 buffers from global buffers that span an allocation (`interframe-dependencies.md`
  section 1), and two `VkBuffer`s bound to the same bytes alias. Units are segments of a per-allocation segment list
  split at every event boundary and merged at frame close (section 4.4).
- **Bytes of a unit**: images: A's `vkGetImageMemoryRequirements(...).size` (queried once, at bind) apportioned over
  units by texel count (`size * texels(mip) / total_texels / layers_per_unit_divisor`); format-agnostic, exact for
  single-subresource images. Buffers: the segment length.
- **Swapchain images are excluded** (they are the handover, not a dependency). Images with `samples > 1` are tracked
  like any other and flagged in the table (`samples=`): they cannot go through D3 image-to-buffer copies.

### 1.3 Event kinds (what the layer can see)

| Kind | Meaning | Sources (section 3) |
|---|---|---|
| `Read` | exact read: transfer source, attachment `loadOp=LOAD` (or `stencilLoadOp=LOAD`), read-only depth attachment, vertex / index / indirect / count / conditional-rendering / xfb-counter buffer, push-descriptor read | copies, blits, resolves, render scope begin, binds, indirect draws, push descriptors |
| `ReadDecl` | declared read that follows: image / buffer barrier whose `dstAccessMask` has a read bit (position = barrier, a lower bound of the read) | `vkCmdPipelineBarrier*`, `vkCmdWaitEvents*` |
| `ReadWin` | declared read that already happened: barrier whose `srcAccessMask` has a read bit (the read lies between the previous barrier and this one; position unknown) | same |
| `Write` | exact write, flags `Full` (covers the whole unit / the bytes) or partial | transfer destinations, store / resolve at scope end, `vkCmdClearAttachments`, xfb |
| `Discard` | contents become undefined: `oldLayout=UNDEFINED`, `loadOp` CLEAR / DONT_CARE / NONE over the full area, `initialLayout=UNDEFINED` of a render pass attachment | barriers, render scope begin |
| `UavWrite` | declared shader write: barrier `srcAccessMask` with SHADER_WRITE / SHADER_STORAGE_WRITE / MEMORY_WRITE (position = barrier, an upper bound of the write) | barriers |
| `Touch` | barrier with neither read nor write bits nor UNDEFINED: ignored | barriers |

Read bits: `INDIRECT_COMMAND_READ, INDEX_READ, VERTEX_ATTRIBUTE_READ, UNIFORM_READ, INPUT_ATTACHMENT_READ, SHADER_READ,
SHADER_SAMPLED_READ, SHADER_STORAGE_READ, SHADER_BINDING_TABLE_READ, COLOR_ATTACHMENT_READ, DEPTH_STENCIL_ATTACHMENT_READ,
TRANSFER_READ, MEMORY_READ, TRANSFORM_FEEDBACK_COUNTER_READ, CONDITIONAL_RENDERING_READ, ACCELERATION_STRUCTURE_READ`.
Write bits that make `UavWrite`: `SHADER_WRITE, SHADER_STORAGE_WRITE, MEMORY_WRITE` only (attachment, transfer and xfb
writes are recorded exactly by their commands; counting them again from barriers would only move their position).
For barriers the v1 `VkAccessFlags` and the v2 `VkAccessFlags2` are both mapped. A barrier yields at most three
events, in this order: `Discard` (old layout UNDEFINED), `UavWrite` / `ReadWin` (src side), `ReadDecl` (dst side).
`VkMemoryBarrier` (global) yields nothing: it names no resource (vkd3d-proton's buffer transitions are exactly this,
which is why buffer UAV writes are invisible, section 7).

### 1.4 Frame and position

- **Frame** = the interval between two calls of the application's `vkQueuePresentKHR` on the device (the AFR clock of
  Stage 2a, A2; the same count as `AfrDev::frame` when both start at device creation). A submit belongs to the frame
  current when its log is applied, which happens under the tracker lock at submit (section 4.2). A present call with
  several swapchains ends one frame. A present call that follows a present with no submit in between (vkd3d-proton's
  OUT_OF_DATE retries) closes an empty frame (`work=0`); log2summary leaves those out of the distributions and counts
  them. The research report's preferred boundary (the `S_complete` signal, `vkd3d-frame-structure.md` 8.2) is not used:
  the recon must use the clock AFR routes by, otherwise its numbers describe a different frame split.
- **Position** = the work ordinal inside the frame. Work commands: every draw, every dispatch, every transfer command,
  every render scope begin, `vkCmdClearAttachments`. Within a recording an event takes `pos` = the recording's work
  counter **before** the command's increment; scope-end writes take the counter at the end command (after the draws).
  At apply, `frame_pos = frame_work_at_cb_start + pos`; after the command buffer, `frame_work += log.work`. At close,
  `W = frame_work` and `quarter(pos) = min(3, 4 * pos / max(W, 1))`. Write positions are conservative-late (scope end,
  barrier after a UAV write), read positions conservative-early (scope begin, barrier before a read; `ReadWin` has
  bin `?`, which the verdict treats as quarter 0).
- This is position by **command count, not GPU time**: see Objection 4.

### 1.5 Per-unit state and the first event of a frame

```
struct UnitState {          // dep_logic.h, 24 bytes; frame numbers stored +1 (0 = never)
    uint32_t rw_frame;      // frame+1 of the last render-origin write still in the unit (0: none / replaced by replicated data or a discard)
    uint32_t rw_ord;        // frame position of that write
    uint32_t t_frame;       // frame+1 of the first non-Touch event of the current frame
    uint32_t t_ord;         // its position
    uint16_t t_age;         // cur - rw_frame at the first event (0 when rw_frame == 0); saturates at 65535
    uint8_t  rw_q;          // quarter of rw_ord (set at the close of rw_frame)
    uint8_t  t_rwq;         // rw_q seen by the first event
    uint8_t  t_kind;        // FirstKind: Read, ReadWin, Rmw, Uav, Over
    uint8_t  flags;         // kUnitPartialLayers (per-mip unit), kUnitListedW (written this frame, for close)
    uint16_t pad;
};
```

`apply_event(UnitState& u, cur, kind, flags, pos, src_render)` (pure, unit-tested):

1. If `u.t_frame != cur` and `kind != Touch`: first event of the frame. `u.t_frame = cur; u.t_ord = pos;
   u.t_age = u.rw_frame ? min(cur - u.rw_frame, 65535) : 0; u.t_rwq = u.rw_q;` and `u.t_kind` =
   `Read`/`ReadDecl` -> `Read`; `ReadWin` -> `ReadWin`; `Write` full (or partial-layer-free full) or `Discard` -> `Over`;
   `Write` partial -> `Rmw`; `UavWrite` -> `Uav`.
2. State effect: `Write`/`UavWrite` with render origin (event flag `Render`, or flag `Derived` and `src_render`):
   `rw_frame = cur, rw_ord = pos`. `Write` replicated and full: `rw_frame = 0`. `Write` replicated partial: unchanged.
   `Discard`: `rw_frame = 0`. Reads: unchanged.

`src_render` for a derived write is true when any unit the paired source event touched had `rw_frame != 0` before the
source event was applied (the tracker keeps it from the source event just applied; events of one copy region are
adjacent: source first).

### 1.6 Buckets (frame close)

At the close of frame n (`cur = n + 1`), for every unit on the frame's work list (section 4.4):

| Condition | Bucket | Meaning |
|---|---|---|
| `t_frame == cur`, `t_age == 1`, `t_kind` Read / ReadWin | `read` | written by render in n-1, observably read in n before being overwritten |
| `t_age == 1`, `t_kind == Rmw` | `rmw` | partially overwritten first: the rest is still n-1's data |
| `t_age == 1`, `t_kind == Uav` | `uav` | rewritten by a shader without a discard: full overwrite or read-modify-write, unknowable |
| `t_age == 1`, `t_kind == Over` | `over` | discarded or fully overwritten first: no dependency |
| `t_frame != cur` and `rw_frame == cur - 1` | `unk` | written in n-1, no visible event in n (may be read through descriptors / addresses) |
| `t_frame == cur`, `t_age >= 2`, Read / ReadWin / Rmw | `old_odd` (age odd) or `old_even` (age even) | read of render data written two or more frames ago; under pattern `ab` an odd age means the other device wrote it (Objection 2) |

"Observed dependency" = `read + rmw`; "possible dependency" = `uav + unk`; "no dependency" = `over`.
For `read` and `rmw` bytes the close adds to `e_wq[t_rwq]` and `e_rq[quarter(t_ord) or ?]`; for `uav` and `unk` to
`p_wq[t_rwq or rw_q]`. `e_late_early` += bytes with `t_rwq == 3` and read quarter 0 (or `?`). `tail` candidate:
the smallest `t_ord` among `read`/`rmw` units with `t_rwq == 3`; `tail_pm = (W - min_ord) * 1000 / W`.
Then for every unit with `rw_frame == cur`: `rw_q = quarter(rw_ord)`, `w_render += bytes`, and the resource is carried
to the next frame's list.

## 2. Knobs

Parsed once per instance in `mirror/instance.cpp` into `InstanceState::dep` (`dep::Options`, `dep.cpp
parse_options`); rows added to `common/config.cpp`'s knob table. A malformed value logs one WARN
(`dep: WDB_AFR_REPORT='yes' is not 0|1|2; using 0`) and keeps the default.

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_REPORT` | `0` | `0` off; `1` the recon (AFR_DEP per frame, totals, table); `2` also `AFR_DEP_RES` detail lines |
| `WDB_AFR_REPORT_TOP` | `24` | rows of `AFR_DEP_TOP`, 1..256 |
| `WDB_AFR_REPORT_PERIOD_S` | `60` | seconds between periodic `AFR_DEP_TOTAL`/`AFR_DEP_TOP`; `0` = only at device destroy |
| `WDB_AFR_REPORT_BUFFERS` | `1` | `0` tracks images only (the cost escape if buffer events are too expensive on a title) |

Nothing downstream reads the knobs: `device_created` makes `MDev::dep` or not, and every entry point tests `md.dep`
(invariant 11 style).

## 3. Where each observation comes from

### 3.1 The `dep` codegen directive

New directive in `codegen/mirror_overrides.txt`, parsed by `codegen/mirror.py` (`Overrides.dep`, resolved in
`Mirror._dep` like `_afr`):

```
#   dep <draw|dispatch|hook|none> <cmd-glob>...
#        Dependency recon (docs/AFR.md 2b, P5): A's pass calls, when the command buffer has an access log (CbState::dep),
#        dep::rec_draw(st) / dep::rec_dispatch(st) / dep::rec_<Name>(st, <the command's parameters>) (Name = the command
#        without "vk"; declared in generated/dep_hooks.h, implemented in src/layer/mirror/dep_record.cpp). Every generated
#        vkCmd* must be named by exactly one dep directive (none = touches no resource); the generator fails otherwise,
#        and a glob that matches nothing is an error.
```

Emission in the generated `mirror_vkCmd*` (function `cmd_body` of `mirror.py`, the block that emits `afr_note`):
in the `wd_d == 0` pass, after the `wd_uc.missing` check and next to the `afr_note` / `gpu_write_check` lines, i.e.
only when A executes the command with validated handles:

```
        if (wd_d == 0 && wd_st->dep) dep::rec_CopyImage(wd_st, commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
```

The hook receives the **application's** (wrapped) parameters; the log stores `Wrapped*` (resolved at apply).

In addition every generated `vkCmd*` gets, right after the `if (!wd_st) {...}` block:

```
    const dep::CmdClock wd_clk(wd_st);
```

`dep::CmdClock` (inline, `runtime.h`): `if (dep::LogHead* l = st->dep; l && ((++l->cmds & 63u) == 0)) { l_ = l; t0_ = mono_ns(); }`;
destructor `if (l_) { l_->sampled_ns += mono_ns() - t0_; ++l_->samples; }`. One load and a branch when off.
`generated/dep_hooks.h` (new generated file) declares every `rec_*` with `CbState*` first; `mirror_cmds.cpp`
includes it. `gen.py --check` covers both files.

### 3.2 Directive assignment (the intended list; the completeness check catches the rest)

| Directive | Commands | Hook behaviour (dep_record.cpp) |
|---|---|---|
| `draw` | `vkCmdDraw vkCmdDrawIndexed vkCmdDrawMultiEXT vkCmdDrawMultiIndexedEXT vkCmdDrawMeshTasksEXT` | `++draws; has_render; ++work`; bound graphics pipeline flags -> `uav_cmds`, `bda_cmds` |
| `dispatch` | `vkCmdDispatch` | same with the compute pipeline, `++dispatches` |
| `hook` | `vkCmdDrawIndirect{,Count,CountKHR,CountAMD} vkCmdDrawIndexedIndirect{,Count,CountKHR,CountAMD} vkCmdDrawMeshTasksIndirect{,Count}EXT vkCmdDispatchIndirect vkCmdDrawIndirectByteCountEXT` | as draw / dispatch plus `Read` of the argument range `[offset, offset + (n-1)*stride + size)` (size 16 / 20 / 12 / 12 by command; `n` = drawCount or maxDrawCount) and 4 bytes of the count buffer |
| `hook` | `vkCmdCopyBuffer{,2,2KHR}` | per region (max 64, then one bounding event without `Full`): `Read` src range; `Write Full Derived` dst range; `++work; ++xfer_cmds` |
| `hook` | `vkCmdCopyImage{,2,2KHR} vkCmdBlitImage{,2,2KHR} vkCmdResolveImage{,2,2KHR}` | per region: `Read` src subresources; `Write Derived` dst subresources, `Full` when the dst region covers the whole mip extent (offset 0, extent == mip extent; blits: both dst offsets cover it) |
| `hook` | `vkCmdCopyBufferToImage{,2,2KHR}` | `Read` buffer range `[bufferOffset, bufferOffset + bytes)` (bytes from rowLength / imageHeight / extent / layers and the texel block size of `vk_format_utils.h`; unknown format: open-ended, section 4.4); `Write Derived` image, `Full` as above |
| `hook` | `vkCmdCopyImageToBuffer{,2,2KHR}` | `Read` image; `Write Full Derived` buffer range |
| `hook` | `vkCmdClearColorImage vkCmdClearDepthStencilImage` | `Write Full` (replicated) on every range (`Full` per unit only if the range covers all aspects of the format) |
| `hook` | `vkCmdFillBuffer vkCmdUpdateBuffer vkCmdWriteBufferMarker{,2}AMD` | `Write Full` replicated range (`VK_WHOLE_SIZE` -> to the end of the buffer); marker: 4 bytes |
| `hook` | `vkCmdCopyQueryPoolResults` | `Write Full` replicated range (`(n-1)*stride + n*elem`, elem 4 / 8 by flags, +1 for availability); `++query_copies`; why bit `Query` |
| `hook` | `vkCmdBeginRendering{,KHR}` | `++work; has_render; in_render = 1`; per colour / depth / stencil attachment: resolve the view at apply (event `res` = view wrapper, flag `View`); unless `RESUMING`: `loadOp LOAD` -> `Read`; `CLEAR`/`DONT_CARE`/`NONE` with full render area -> `Discard`, partial area -> nothing (the store marks it written); attachments in a read-only layout -> `Read` and no store; the attachment list is kept in `DepLog::scope` for the end |
| `hook` | `vkCmdEndRendering{,KHR}` | per scope attachment with `storeOp STORE`: `Write Render` (`Full` when the render area was full); resolve views: `Write Render Full`; `in_render = 0`. A `SUSPENDING` scope records its writes here as well; the matching `RESUMING` begin skips its load ops |
| `hook` | `vkCmdBeginRenderPass{,2,2KHR}` | as BeginRendering with the attachments of the framebuffer (or `VkRenderPassAttachmentBeginInfo`) and the load ops / `initialLayout` of the render pass (`initialLayout UNDEFINED` -> `Discard`); render pass and framebuffer resolved at apply from the registry |
| `hook` | `vkCmdEndRenderPass{,2,2KHR}` | stores per `storeOp` / `stencilStoreOp`, resolve attachments of every subpass as `Write Render Full` |
| `none` | `vkCmdNextSubpass{,2,2KHR}` | input attachments are not tracked (rare; documented) |
| `hook` | `vkCmdClearAttachments` | `++work`; per cleared attachment of the open scope: `Write Render` (`Full` when one rect covers the full extent and all layers) |
| `hook` | `vkCmdPipelineBarrier{,2,2KHR} vkCmdWaitEvents{,2,2KHR}` | per image / buffer barrier: section 1.3; WaitEvents also sets why bit `Event` |
| `hook` | `vkCmdBindPipeline` | `DepLog::pipe_flags[bindPoint == COMPUTE]` = the pipeline wrapper's `kFlagPipeUav | kFlagPipeBda` |
| `hook` | `vkCmdBindVertexBuffers{,2,2EXT} vkCmdBindIndexBuffer{,2,2KHR}` | `Read` per buffer: exact when a size is given (`pSizes`, index `size`), else flag `OpenEnded` (section 4.4); deduplicated per recording (section 4.1) |
| `hook` | `vkCmdBindTransformFeedbackBuffersEXT` | `Write Render` ranges; `vkCmdBeginTransformFeedbackEXT`: `Read` 4-byte counters; `vkCmdEndTransformFeedbackEXT`: `Write Render` 4-byte counters |
| `hook` | `vkCmdBeginConditionalRenderingEXT` | `Read` 4 bytes |
| `hook` | `vkCmdBindDescriptorSets{,2,2KHR}` | `++bindless_binds` per set whose layout `DslInfo::bindless()` is true; nothing else (contents are not tracked, section 7) |
| `hook` | `vkCmdPushDescriptorSet{,KHR,2,2KHR}` | per descriptor: sampled / combined / input-attachment / storage image, uniform / storage buffer, uniform texel buffer: `Read` (view or range), `++push_reads`. A writable push binding adds no write event (a write through a descriptor has no extent or position; the closing barrier, when there is one, records it as `UavWrite`, and the pipeline's `kFlagPipeUav` counts the draw in `uav_cmds`) |
| `hook` | `vkCmdBeginQuery{,IndexedEXT}` | `++queries`; why bit `Query` |
| `hook` | `vkCmdWriteTimestamp{,2,2KHR}` | `++timestamps`; why bit `Timestamp` |
| `hook` | `vkCmdSetEvent{,2,2KHR} vkCmdResetEvent{,2,2KHR}` | why bit `Event` |
| `hook` | `vkCmdExecuteCommands` | append a copy of each secondary's events (positions offset by the primary's work counter), OR its counters, why bits and `has_render` into the primary, add its record-time estimate |
| `none` | `vkCmdSet* vkCmdPushConstants* vkCmd{Begin,End,Insert}DebugUtilsLabelEXT vkCmdDebugMarker*EXT vkCmdEndQuery* vkCmdResetQueryPool vkCmdEndConditionalRenderingEXT vkCmdBindShadersEXT`(hidden) ... and every other state setter | nothing |

`vkCmdResetQueryPool` sets no why bit: a reset alone does not force both devices (D5 decides queries; the recon counts
begin/timestamp writes).

Hand-written commands (no codegen): `hw_vkCmdPushDescriptorSetWithTemplate*` (`objects.cpp`) call
`dep::rec_push_template(st)` (`++push_tmpl`, not decoded: documented); `hw_vkBeginCommandBuffer` /
`hw_vkEndCommandBuffer` / `hw_vkResetCommandBuffer` / pool reset / free (`cmdbuf.cpp`), section 4.1.

### 3.3 Object registry hooks (hand-written)

| Hook | Called from | Records |
|---|---|---|
| `dep::on_memory_allocated(MDev&, Wrapped* mem, const VkMemoryAllocateInfo*)` | `memory.cpp hw_vkAllocateMemory`, after the wrapper exists | `MemRec{id, size, type_index, host_read}` with `host_read` = A's type has `HOST_VISIBLE|HOST_CACHED` or a `kRefuseFlags` bit (the AFR.md addendum 2 rule, independent of `WDB_TEST_MEM` reclassification and of `kFlagHostRead`) |
| `dep::on_image_created(MDev&, Wrapped*, const VkImageCreateInfo*)` | `memory.cpp hw_vkCreateImage` after `create_wrapped` succeeded | `ImgRec{id, format, extent, mips, layers, samples, usage, flags}` |
| `dep::on_buffer_created(MDev&, Wrapped*, const VkBufferCreateInfo*)` | `hw_vkCreateBuffer` | `BufRec{size, usage}` |
| `dep::on_bind(Wrapped* obj, const Wrapped* mem, bool image, VkDeviceSize off)` | first statement of `memory.cpp note_bind` (before its MemExt early return, so device-local binds are seen; every bind path goes through `note_bind`) | buffer: `mem rec, bind_off`; image: A's requirement size (one `GetImageMemoryRequirements` on A, a read-only query) and the units array size |
| `dep::on_swapchain_images(MDev&, Wrapped* const*, uint32_t)` | `sync.cpp hw_vkGetSwapchainImagesKHR`, after the image wrappers exist | `ImgRec` with `swapchain = true` (excluded) |
| `dep_on_create_image_view`, `dep_on_create_framebuffer`, `dep_on_create_render_pass`, `dep_on_create_render_pass2` | new `post_create` directives for `vkCreateImageView`, `vkCreateFramebuffer`, `vkCreateRenderPass`, `vkCreateRenderPass2{,KHR}` (none of them has a post_create today) | view -> `{image, subresource range}`; framebuffer -> views (none when imageless); render pass -> per attachment `{loadOp, stencilLoadOp, storeOp, stencilStoreOp, initialLayout, format}` plus per subpass resolve attachment indices |
| `dep::on_name(MDev&, VkObjectType, uint64_t handle, const char*)` | `objects.cpp`, next to both `mem_note_name` calls | name (63 bytes) of images, buffers (copied onto the buffer's memory record when it has none), memory |
| `wrapped_dep_free(Wrapped*)` | `runtime.h release_wrapped`, `if (wflags(w) & kFlagDep)` (same pattern as `kFlagPrivData`) | drops the record (its run statistics are kept in the retired list when they rank, section 5.3) |

`kFlagDep = 0x40` (any wrapper type; set by the tracker when it registers the wrapper). `kFlagPipeUav = 0x10` and
`kFlagPipeBda = 0x20` (VkPipeline wrappers only), set by `storage_rw.cpp on_create_graphics_pipelines` /
`on_create_compute_pipelines` for **every** pipeline whatever the knob (cost: a flag OR at pipeline creation):
`Uav` when any reflected stage has a storage binding without `NonWritable` or a stage could not be reflected; `Bda`
when any stage's module declares `OpCapability PhysicalStorageBufferAddresses` (5347). `spirv_reflect.h` gains
`reflect_storage(..., bool* uses_bda = nullptr)` (scan of `OpCapability`, opcode 17). A pipeline linked from libraries
(`VkPipelineLibraryCreateInfoKHR`) ORs the flags of its libraries. `DslInfo::make` gains the layout's create flags and
sets `bindless_` when a binding has `descriptorCount >= 1024`, type `MUTABLE_EXT`, or the layout has
`UPDATE_AFTER_BIND_POOL`; accessor `bool bindless() const`.

## 4. Data structures, threading, algorithms

### 4.1 Record side: `dep::DepLog` (dep.h)

```
namespace dep {
struct LogHead {                   // runtime.h (CmdClock needs it inline)
    uint32_t cmds = 0, samples = 0;
    uint64_t sampled_ns = 0;
};
struct DepEv {                     // 32 bytes
    const Wrapped* res;            // image, buffer, image view (flag View), framebuffer attachment index (flag Fb)
    uint64_t a, b;                 // image: packed range (base_mip:8 | mip_count:8 (0xff remaining) | base_layer:16 |
                                   //   layer_count:16 (0xffff remaining) | aspect:8); buffer: offset, size (VK_WHOLE_SIZE kept)
    uint32_t pos;                  // the recording's work counter at the event
    uint8_t kind;                  // EvKind (section 1.3)
    uint8_t flags;                 // Full, Render, Derived, OpenEnded, View, Fb, Buffer
    uint16_t aux;                  // render pass attachment index for Fb events
};
struct DepLog : LogHead {
    DepEv* ev = nullptr; uint32_t n = 0, cap = 0;  // malloc/realloc doubling from 64 up to kMaxEvents (16384); never shrunk
    uint32_t work = 0, draws = 0, dispatches = 0, xfer_cmds = 0, uav_cmds = 0, bda_cmds = 0, bindless_binds = 0;
    uint32_t push_reads = 0, push_tmpl = 0, queries = 0, timestamps = 0, query_copies = 0, dropped = 0;
    uint8_t why = 0;               // WhyBoth bits: Query, Timestamp, Event, Readback (Readback is set at apply)
    bool has_render = false, in_render = false, secondary = false;
    uint8_t pipe_flags[2] = {0, 0};// graphics, compute
    uint64_t own_ns = 0;           // Begin + End measured exactly
    uint32_t applied = 0;          // times applied (re-submits)
    Scope scope;                   // open render scope: up to 8 colour + depth + stencil attachments and their store ops, area-full flag
    ReadDedup dedup;               // 64-entry direct-mapped cache of (res, a, b) already logged as Read in this recording
};
}
```

- `CbState` (runtime.h) gains `dep::LogHead* dep;` after `afr`. `hw_vkAllocateCommandBuffers` sets it null;
  `reset_cb_state` leaves it (capacity kept); `drop_pool_cbs` and `hw_vkFreeCommandBuffers` call
  `dep::log_free(e->dep)` before the slab release.
- `hw_vkBeginCommandBuffer` after `reset_cb_state`: `if (md->dep) dep::log_begin(*md, e, info)` (allocates the log on
  first use with `new (std::nothrow)`, resets counters and `n`, sets `secondary` and `in_render` from
  `RENDER_PASS_CONTINUE`). `hw_vkEndCommandBuffer`: `dep::log_end(e)`. Both add their own time to `own_ns`.
  A log allocation failure leaves `dep` null (that recording is unobserved: `cb_unknown` at apply).
- A recording is written by one thread at a time (Vulkan external synchronisation of the command buffer); no lock.
  Overflow at `kMaxEvents` or a failed realloc: the event is dropped, `dropped++` (reported).
- Read dedup: a `Read` with the same `(res, a, b)` already in the cache is not logged again (only the first read of a
  recording matters for "first event"); this keeps per-draw vertex / index rebinds at one event.
- Record-time estimate of the layer's cost of a recording: `own_ns + cmds * (sampled_ns / samples)` (if `samples == 0`,
  the tracker's running mean per command). It excludes the `cb_state()` lookup that precedes the clock (documented).

### 4.2 Submit side: apply

`dep::on_submit(MDev&, VkQueue, int kind, uint32_t n, const void* subs, VkFence)` is called from `sync.cpp
submit_impl` right after `const afr::Route route = afr::route_now(*md);` and before the device loop, when `md->dep`.
Under `Tracker::mu`:

1. `submits++`; `submits_off++` when the calling thread is not `present_tid` (the thread of the latest present).
2. For every batch in order, every command buffer in order (`VkSubmitInfo::pCommandBuffers` /
   `VkSubmitInfo2::pCommandBufferInfos`): `st = cb_state(cb)`; null or no log -> `cb_unknown++`; else apply the log
   (below), then classify it: `!has_render` -> `cb_empty` if `work == 0 && n == 0` else `cb_xfer`; `has_render` ->
   `cb_mixed` if `xfer_cmds > 0` else `cb_render`; `cb_both++` when `why != 0` and per bit `both_query/ts/event/
   readback`; `cb_incomplete++` when `st->afr & kCbBIncomplete`; `cb_resubmit++` when `applied > 0` before this apply.
   Record-time cost is added to `rec_ns` only on the first apply of a recording.
3. Timeline signals of each batch (`VkTimelineSemaphoreSubmitInfo` / `VkSemaphoreSubmitInfo` with a timeline wrapper)
   and the fence are recorded for frames in flight (section 4.5).

Applying one log: `base = frame_work`; for each event: resolve `res` through the registry (`FlatPtrMap<const Wrapped*,
Rec*>`, open addressing, one-entry cache for consecutive events on the same object); unresolved -> `unresolved++`,
skip. Views / framebuffer attachments resolve to `(image, range)`; render pass load / store information is read for
`Fb` events. Swapchain images skip. For each unit covered (image: the units of the range; buffer: the segments of
`[mem_off, mem_off + size)` after splitting), `apply_event(..., cur, kind, flags, base + pos, src_render)`; the
resource is appended to the frame's work list on its first event of the frame (`Rec::listed_frame != cur`).
Readback: a `Write` to a buffer whose memory record has `host_read` adds the bytes to `readback_bytes`,
`readback_cmds++`, and sets why bit `Readback` on the log's classification for this apply. Replicated writes add
their bytes to `w_repl`. Then `frame_work += log.work`, the log's counters are added to the frame's, `applied++`.

If the A submit then fails, the observations stay applied (a failed submit is a device-loss path; not worth undoing).

### 4.3 Present side: close

`dep::on_present(MDev&, VkQueue)` is the first statement of `hw_vkQueuePresentKHR` after the `md` / queue checks
(before `afr::begin_present`, before any AFR handover or D2 queuing: the application's call ends the frame, whoever
presents it later). Under `Tracker::mu`: `present_tid = this thread`; close frame n (section 1.6, 4.4); emit the
`AFR_DEP` line; reset the frame accumulators; `frame++`; if `period` elapsed, emit `AFR_DEP_TOTAL` + `AFR_DEP_TOP`.
The present's own CPU time is measured by a `dep::CallClock` (section 4.6) and reported in the **next** frame's line.

### 4.4 Work list, buffer segments, close cost

- The frame's work list (`std::vector<Rec*>`, capacity kept) holds every resource with an event in the frame plus the
  carry list (resources with a unit written by render in the previous frame). Close walks only this list.
- `SegList` (dep_logic.h, unit-tested) per `MemRec`: a vector of `{uint64_t off, len; UnitState s}` sorted by `off`,
  covering only bytes that ever had an event. `touch(off, len, f)` splits at both ends (new pieces copy the state of the
  segment they come from; uncovered gaps get a fresh state) and calls `f` per piece. At close: adjacent segments whose
  state is equal after normalising (`t_*` cleared when `t_frame != cur + 1`) merge. Above 1024 segments, the two
  adjacent segments with the smallest combined length merge conservatively (`rw_frame = max`, `rw_q = max`,
  `t_kind` = the "most dependent" of the two: Read > Rmw > Uav > Over), `seg_coarsened++`.
- `OpenEnded` reads (vertex / index binds without a size, buffer-to-image copies of unknown formats) touch only the
  segment that contains `offset` (or nothing, when no segment contains it). Rationale: with `VK_WHOLE_SIZE` against a
  vkd3d-proton global buffer the literal range is "the rest of the heap", which would mark everything read; the segment
  that contains the offset is the region a GPU write created, which is what a dependency needs. Documented as a
  heuristic, counted (`open_reads`).
- Images: units are allocated at the first event (`UnitState[]` with `units = mips * layers` or `mips`), never at
  creation, so streamed textures that are only uploaded cost one small record.

### 4.5 Frames in flight (`fif`)

The application's own waits are the only completion signal an observe-only layer has. Under `Tracker::fif_mu` (a leaf
lock, separate from `mu`):
- each submit records `fence wrapper -> frame` and, per timeline signal, `(semaphore wrapper, value) -> frame` in a ring
  of 16 entries per semaphore (`FlatPtrMap`);
- `sync.cpp` calls `dep::on_fences_done(MDev&, const VkFence*, uint32_t n, bool all)` when `vkWaitForFences` returns
  `VK_SUCCESS` with `waitAll` or `n == 1`, and `vkGetFenceStatus` returns `VK_SUCCESS` (n = 1);
  `dep::on_timeline_reached(MDev&, VkSemaphore, uint64_t value)` when `vkWaitSemaphores(KHR)` succeeds (each pair,
  unless `WAIT_ANY` with more than one) and after `vkGetSemaphoreCounterValue(KHR)` succeeds (the returned value).
  Each marks `completed = max(completed, frame of the newest signal <= value)`.
- At the close of frame n: `fif = n - completed` (`-` while nothing completed). It is an upper bound of the GPU queue
  depth (the application may wait late). vkd3d-proton's fence worker waits on `submission_timeline` values and the
  swapchain-sync thread on `S_complete`, so both feed it (`vkd3d-frame-structure.md` 3.2, 4.3).

### 4.6 The layer's own CPU time

`dep::CallClock` (dep.h): constructed at the entry of `submit_impl` and of `hw_vkQueuePresentKHR` when `md->dep`
(`t0 = mono_ns()`), with `driver_begin()` / `driver_end(d)` around each `QueueSubmit*` / `QueuePresentKHR` forwarded to
A or B. Its destructor adds `total - driver_A - driver_B` to `submit_ns` (or `present_ns`) and `driver_B` to
`submit_b_ns` (atomics; the frame line reads and resets them). B's driver time is reported separately because it is
the layer's cost to the application but not the layer's code. `dep_ns` = time spent inside `on_submit` + `on_present`
(the tracker's own cost, measured by the tracker). `lock_wait_ns_max` = the longest wait to acquire `Tracker::mu`.

### 4.7 Locking and threads

| Lock | Protects | Taken by | Order |
|---|---|---|---|
| none | `DepLog` | the recording thread | - |
| `Tracker::mu` (std::mutex) | registry maps, resource records, frame accumulators, work list | registry hooks (create / bind / name / free), `on_submit`, `on_present` | leaf below `aq_mutex` (D1) and `bq_mutex`; nothing is locked under it; logging is the lock-free ring |
| `Tracker::fif_mu` | fence / timeline maps, `completed` | `on_submit` (after releasing `mu`), the wait hooks | leaf |

`on_submit` runs before the B half, so `bq_mutex` is never held with `mu` (and if a later package moves the call, the
rule "nothing under `mu`" still holds). Every entry point is wrapped in `guard_void` (invariant 16) and returns at once
when `md.dep == nullptr`. Records are freed only under `mu`; a log references `Wrapped*` only, resolved under `mu`, so
an object destroyed between record and submit (invalid usage) resolves as `unresolved`, never as freed memory.

### 4.8 Cost budget (Darktide)

| Where | Cost | Budget |
|---|---|---|
| every generated `vkCmd*` with the knob off | one load + branch (`wd_st->dep`), twice | not measurable; F14 |
| every generated `vkCmd*`, knob on | counter + 1/64 sampled clock pair, about 2 ns | 20-50 k commands per frame: under 0.1 ms on the recording threads together |
| logged event (record) | about 10-20 ns (32-byte store, dedup probe for reads) | about 3-10 k events per frame: under 0.2 ms, spread over the recording threads |
| apply (submit thread, under `mu`) | about 40-80 ns per event (hash probe, unit loop) | under 0.6 ms per frame |
| close (present thread, under `mu`) | about 15 ns per unit on the work list + one log line | under 0.2 ms per frame |
| memory | `DepLog` capacity per live command buffer (high-water reported), `ImgRec` 96 B + 24 B per touched unit, `SegList` 40 B per segment (max 1024 per allocation) | reported as `mem_bytes` / `log_bytes_hwm`; expected under 64 MB |

Acceptance on Darktide (section 8.3): `dep_us` p50 + record estimate under 5 % of the frame time p50, MangoHud FPS
within 5 % of the same scene without the knob. If buffers are the cost, `WDB_AFR_REPORT_BUFFERS=0`.

## 5. Output (exact formats)

All lines: `INFO`, prefix `AFR_DEP`, key=value, append-only keys. `D<n>` is the device index of the existing lines.
Byte values are decimal bytes. `AFR_DEP_INIT`, `AFR_DEP_TOTAL`, `AFR_DEP_TOP` are added to `common/log.cpp
cap_exempt()`; `AFR_DEP` and `AFR_DEP_RES` are not (a capped log keeps the totals and the table).

### 5.1 `AFR_DEP_INIT` (once per device, `device_created`)

```
AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror b_exec=record_only level=1 buffers=1 top=24 period_s=60 blind=descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav
```
`state=off reason=mode` under `WDB_MODE=recon` (and no other line); `reason=internal` if the tracker could not be made.

### 5.2 `AFR_DEP` (one per frame, at the close of frame `frame`)

```
AFR_DEP dev=D0 frame=812 dt_us=16702 work=2311 submits=9 submits_off=2 cbs=41 cb_render=30 cb_mixed=6 cb_xfer=4 cb_empty=0 cb_unknown=0 cb_both=3 both_query=2 both_ts=1 both_event=0 both_readback=1 cb_incomplete=0 cb_resubmit=0 w_render=91226112 w_repl=1048576 e_read_img=29491200 e_read_buf=65536 e_rmw_img=0 e_rmw_buf=0 e_uav_img=14745600 e_uav_buf=0 e_over_img=58982400 e_over_buf=262144 e_unk_img=6553600 e_unk_buf=4096 e_units=14 e_wq=0,0,0,29556736 e_rq=0,0,0,29556736,0 p_wq=0,6553600,0,14749696 e_late_early=0 tail_pm=212 old_odd=0 old_even=0 draws=1803 dispatches=211 uav_cmds=640 bda_cmds=2014 bindless_binds=37 push_reads=1 push_tmpl=0 open_reads=12 queries=0 timestamps=2 query_copies=1 readback_bytes=4096 readback_cmds=1 fif=2 rec_us=310 rec_cmds=24113 submit_us=95 submit_b_us=40 present_us=22 dep_us=410 dropped_ev=0 unresolved=0
```

| Key | Meaning |
|---|---|
| `dt_us` | wall time from the previous present call to this one |
| `work` | `W`, the frame's work commands |
| `submits`, `submits_off` | submits applied; of those from a thread other than the present thread |
| `cbs` ... `cb_resubmit` | primary command buffers by class (section 4.2); `cb_both` overlaps the classes, `both_*` overlap each other |
| `w_render`, `w_repl` | bytes last written by render in this frame (at close); bytes of replicated writes (sum) |
| `e_<bucket>_<img|buf>` | section 1.6, edge (frame-1 -> frame), bytes; `e_units` = units in read + rmw |
| `e_wq`, `e_rq` | observed-dependency bytes by write quarter (in frame-1) and by read quarter (in frame; 5th = `?`) |
| `p_wq` | possible-dependency (uav + unk) bytes by write quarter |
| `e_late_early` | observed bytes written in the last quarter and read in the first (or `?`) |
| `tail_pm` | per mille of the frame's work from the first read of a last-quarter-written dependency to the frame end; `-` when none |
| `old_odd`, `old_even` | bytes of first reads of render data written >= 2 frames ago, by age parity |
| `draws` ... `open_reads` | visibility counters (section 7) |
| `queries`, `timestamps`, `query_copies`, `readback_bytes`, `readback_cmds` | queries begun, timestamps written, result copies, transfer bytes into host-read memory |
| `fif` | section 4.5 |
| `rec_us`, `rec_cmds` | estimated layer CPU in recording of the command buffers first submitted in this frame; their commands |
| `submit_us`, `submit_b_us`, `present_us` | section 4.6 (`present_us` = the previous present call's own time) |
| `dep_us` | the tracker's own time in this frame (apply + the previous close) |
| `dropped_ev`, `unresolved` | events lost to the log cap; events whose object was not registered |

### 5.3 `AFR_DEP_TOTAL` and `AFR_DEP_TOP` (period and destroy)

```
AFR_DEP_TOTAL dev=D0 why=periodic frames=3600 empty_frames=0 res_img=5121 res_mem=402 segs=18234 seg_coarsened=0 mem_bytes=21495808 log_bytes_hwm=3145728 e_read=... e_rmw=... e_uav=... e_over=... e_unk=... old_odd=... obs_p50=29556736 obs_p95=30081024 obs_max=31457280 pos_p50=21299200 pos_p95=22020096 dt_p50_us=16650 dt_p95_us=18400 fif_p50=2 fif_max=3 layer_us_p50=830 layer_us_p95=1210 dep_us_p50=405 dep_us_p95=640 lock_wait_us_max=310 cb_render=... cb_mixed=... cb_xfer=... cb_both=... both_query=... both_ts=... both_event=... both_readback=... dropped_ev=0 unresolved=0
```
Totals are sums over all frames; `obs_*` = per-frame `e_read_* + e_rmw_*`, `pos_*` = per-frame `e_uav_* + e_unk_*`,
`layer_us` = `rec + submit + submit_b + present + dep`. Percentiles come from `Log2Hist` (dep_logic.h: 4 sub-buckets
per power of two, value reported = bucket upper bound).

Then up to `WDB_AFR_REPORT_TOP` rows, ranked by `edge_bytes` (observed + possible bytes over the run, then `bytes`),
over live records and the retired ones (a bounded list of `4 * top` destroyed records with `edge_bytes > 0`):

```
AFR_DEP_TOP dev=D0 why=periodic rank=1 kind=img id=812 name="TAA_History" fmt=R16G16B16A16_SFLOAT extent=2560x1440x1 mips=1 layers=1 samples=1 usage=0x8f bytes=29491200 live=1 class=persistent frames_w=3600 e_read=3599 e_rmw=0 e_uav=0 e_over=0 e_unk=0 old_odd=0 edge_bytes=106138521600 wq=0,0,0,3599 rq=0,0,0,3599,0 first_w=4 last_w=3603
```
Buffers: `kind=buf id=<memory id> name=<memory name, else the name of a buffer bound to it, else ->` `fmt=- extent=-
mips=0 layers=0 samples=0 usage=0x0 bytes=<allocation size>`. `fmt` is the `VK_FORMAT_` name without the prefix
(`enum_strings.h`). `class` per resource over the run (`F = frames_w`, `k = max(1, F / 20)`), first match:
`xfer_only` (F = 0, only replicated writes), `static` (F <= 2, `frames >= 100`, `old_odd > 0`), `persistent`
(`e_read + e_rmw >= k`), `uav` (`e_uav >= k`), `unknown` (`e_unk >= k`), `transient`.

### 5.4 `AFR_DEP_RES` (`WDB_AFR_REPORT=2`, at close, at most 16 per frame, largest first)

```
AFR_DEP_RES dev=D0 frame=812 kind=img id=812 name="TAA_History" bucket=read bytes=29491200 wq=3 rq=3 age=1
```
For buckets read / rmw / uav / unk and for `old_odd` (bucket=old_odd, `age=`).

## 6. log2summary.py (section "AFR dependency recon")

New function `add_dep(add, S, link_gbps)` called from `render()` after `add_mirror`; absent when no `AFR_DEP*` line.
CLI gains `--link-gbps <float>` (default `10.0`: the host-memory rung, `cross-gpu-transfer.md`; the two-card PCIe 5.0
x8 link is faster, so the default is the conservative one) passed through `render(..., link_gbps=10.0)`.

Contents:
1. Init line (mode, b_exec, level, blind list) and frame count, empty frames.
2. Table `metric | p50 | p95 | max` over `AFR_DEP` lines with `work > 0` (fallback when there are none: the last
   `AFR_DEP_TOTAL`): frame time, observed dependency bytes (img, buf), rmw, uav, unk, over, old_odd, readback bytes,
   queries + timestamps, fif, layer CPU (rec, submit, submit_b, present, dep, sum) and the sum as % of frame time.
3. Command buffers per frame by class (p50 / max) and `both_*` reasons; the share of render command buffers that Stage
   2a would run on both devices (`cb_both / (cb_render + cb_mixed)`).
4. Quarter matrix: observed bytes by write quarter and by read quarter (totals), `e_late_early` total, tail fraction p50.
5. The `AFR_DEP_TOP` table of the last `why` block (destroy if present, else the last periodic).
6. **Visibility** paragraph, always printed (section 7 wording, with this run's `uav_cmds / (draws + dispatches)`,
   `bda_cmds / (draws + dispatches)`, `bindless_binds`, `open_reads`).
7. **Verdict** with every input and threshold printed:

```
t      = dt_p50 (us)                     x_obs = obs_p95 / link,  x_pos = (obs_p95 + pos_p95) / link
P(set) = max(t/2, max over write quarters wq and read quarters rq with bytes > 0 of ((wq+1)/4 - rq/4) * t + x(set))
         ('?' read bins and all possible bytes count as rq = 0)
S_best = t / P(observed only)            S_worst = t / P(observed + possible)
S_tail = 1 / (0.5 * (1 - s) + s),  s = tail_pm p50 / 1000
share3 = observed bytes with wq = 3 / observed bytes
```

| Rule (first match) | Verdict |
|---|---|
| frames with work < 300 | `insufficient data` |
| `fif_p50 < 2` | `no-go: the application keeps fewer than 2 frames in flight` (then the rest is printed for information) |
| `S_worst >= 1.6` and `obs_p95 + pos_p95 < 1 MiB` | `pure AFR` |
| `S_worst >= 1.6` | `AFR with transfers` |
| `S_best >= 1.6` | `AFR with transfers, pending the audit (D8): the possible-dependency bytes decide` |
| `S_tail >= 1.4` and `share3 >= 0.7` | `fixed temporal tail` |
| otherwise | `no-go on this data` |

Constants `DEP_MIN_FRAMES=300, DEP_GOOD=1.6, DEP_TAIL_GOOD=1.4, DEP_TAIL_SHARE=0.7, DEP_PURE_BYTES=1<<20` at module
level. The verdict also prints the `cb_both` share as a caveat line when it is above 10 %.

Tests (`tests/tools/test_log2summary.py`, class `DepTests`, a `dep_log(frames, **per_frame)` synthesiser):
- section absent without `AFR_DEP` lines; present with only `AFR_DEP_TOTAL` (capped log) and uses it;
- percentiles of a known series; empty frames excluded and counted;
- one test per verdict row (pure / transfers / pending audit / tail / no-go / fif / insufficient), checking the printed
  `S_best`, `S_worst`, `S_tail` to two decimals for hand-computed inputs;
- `--link-gbps 25` changes the verdict of a borderline case;
- top table rendering with quoted names containing spaces, buffer rows with `fmt=-`;
- the visibility paragraph is printed whenever the section is.

## 7. What is invisible, and how the report says it

| Blind spot | Effect | How it shows |
|---|---|---|
| Shader reads through descriptor sets (bindless heaps of vkd3d-proton; contents are not tracked) | a texture written by render and only sampled next frame lands in `unk`, never `read` | `unk` bucket; `bindless_binds` |
| Shader writes through descriptors with no closing barrier (UAV writes that stay in GENERAL / UNORDERED_ACCESS with no image barrier) | missed write: no edge at all | `uav_cmds` (draws / dispatches whose pipeline may write storage) |
| Buffer UAV writes (vkd3d-proton transitions buffers with global memory barriers only) | missed write | `blind=buffer_uav_writes`; buffer numbers are a lower bound |
| Reads and writes through buffer device addresses (vkd3d-proton root SRV / UAV / CBV) | missed | `bda_cmds` |
| A UAV write whose closing barrier is in the next frame | attributed to the next frame | documented |
| Input attachments, push-descriptor templates, descriptor contents, image aliasing on shared memory | not tracked | `push_tmpl`, documented |
| GPU time position | ordinal only | Objection 4 |

Fixed wording (layer `AFR_DEP_INIT blind=` list, and the log2summary paragraph):

> Reads through descriptor sets and anything through buffer device addresses are invisible to the layer. "read" and
> "rmw" are dependencies the layer saw; "uav" and "unk" are bytes the GPU wrote where the layer cannot tell whether the
> next frame reads them; writes the layer cannot see at all are not in any bucket. In this run <x> % of draws and
> dispatches could write through descriptors and <y> % could access device addresses. Zero observed dependency bytes
> does not prove AFR safe: run the audit (`WDB_AFR_AUDIT`, D8) before trusting a "pure AFR" verdict.

## 8. Tests

### 8.1 Unit (ctest / doctest, registered in the unit test target)

`tests/unit/test_dep_logic.cpp` (pure `dep_logic.h`):
- `apply_event` table: every (first-event kind x origin x full/partial) -> `t_kind`, `t_age`, `rw_frame` result; Touch
  never becomes the first event; replicated full write clears `rw_frame`; a derived write with `src_render`.
- bucket assignment at close for every row of section 1.6, including "not touched -> unk" and age 3 / 4 parity.
- `quarter()` boundaries (W = 0, 1, 4, 7), `?` bin.
- `SegList`: split at both ends, gap creation, merge at close, coarsening above 1024 picks the smallest pair and keeps
  the most dependent kind, open-ended touch of the containing segment only.
- range helpers: packed image range round-trip, `REMAINING` resolution, per-mip units when `mips * layers > 64`,
  partial-layer events, full-cover predicates (copy, blit, clear aspects, render area).
- unit byte apportioning sums to the requirement size.
- `Log2Hist` percentiles; access-mask decoders (v1 and v2) -> event list order.
- resource class rules (each class) and cb class rules.

`tests/unit/test_dep_tracker.cpp`: the tracker core with fake records (no Vulkan): the `dep_history` frame shape
replayed for 10 frames, asserting each `AFR_DEP` field the scenario asserts (section 8.2); secondary-log append offsets;
re-submitted recording counted once for `rec_us`; frames in flight from fence and timeline completions; the retired
list keeps a destroyed top resource.

`codegen/gen.py --check` (bench step 1) proves the generated files are current; the completeness check fails the
generator if a generated `vkCmd*` lacks a `dep` directive.

### 8.2 `wdb_smoke` scenario `dep_history` (`tools/wdb_smoke/sc_dep.cpp`, explicit-only, windowed)

Presents `--frames` (default 30) frames. Objects (64x64 `R8G8B8A8_UNORM`, 1 mip, 1 layer, OPTIMAL, device-local
unless said; every object named with `vkSetDebugUtilsObjectNameEXT` when the instance has `VK_EXT_debug_utils`):
`dep_hist0/1` (ping-pong history), `dep_acc`, `dep_transient`, `dep_scratch`, `dep_scratch2`, `dep_partial`,
`dep_uav` (STORAGE), `dep_unknown`, `dep_baked`, `dep_static`; buffers `dep_bufu` (4096 B, STORAGE),
`dep_bufscratch` (4096 B), `dep_const` (256 B), `dep_readback` (16384 B, host-visible, prefer HOST_CACHED).
`R_x` = the scenario's own `vkGetImageMemoryRequirements(x).size`.

Frame 0: upload `dep_static` from a host buffer (copy), nothing else. Frame 1: render `dep_baked` (CLEAR + draw, STORE).
Frame k >= 2, one xfer-only command buffer (`vkCmdUpdateBuffer dep_const`) then one main command buffer, in order:
1. `vkCmdCopyImage(dep_hist[(k+1)%2] -> dep_scratch)` full; `vkCmdCopyImage(dep_baked -> dep_scratch2)` full;
   `vkCmdCopyBuffer(dep_bufu[0,4096) -> dep_bufscratch)`;
2. render `dep_transient`: dynamic rendering, CLEAR, STORE, 1 draw;
3. render `dep_acc`: LOAD, STORE, 1 draw;
4. `vkCmdCopyImage(dep_scratch -> dep_partial)` region 32x32 at (0,0);
5. barrier `dep_uav` GENERAL->GENERAL src 0 dst SHADER_WRITE; dispatch writing `dep_uav` (storage image) and
   `dep_bufu` (storage buffer); image barrier src SHADER_WRITE dst SHADER_READ; buffer barrier `dep_bufu` src
   SHADER_WRITE dst TRANSFER_READ;
6. on even k: render `dep_unknown` (CLEAR, STORE, 1 draw). Every frame, step 2's `dep_transient` pass contains a
   second draw that samples `dep_unknown` and `dep_static` through a descriptor set (invisible to the recon);
7. render `dep_hist[k%2]`: DONT_CARE, STORE, 1 draw (last in the frame);
8. `vkCmdCopyImageToBuffer(dep_hist[k%2] -> dep_readback)`, `vkCmdWriteTimestamp`.

It prints, from frame 4 on, one line per frame (the bench compares it with the layer's `AFR_DEP` of the same frame):

```
DEP_EXPECT scenario=dep_history frame=<k> e_read_img=<R_hist + R_acc> e_rmw_img=<R_partial> e_uav_img=<R_uav> e_over_img=<R_transient + R_scratch + R_scratch2> e_unk_img=<k odd ? R_unknown : 0> e_read_buf=4096 e_over_buf=<4096 + 16384> e_uav_buf=0 e_unk_buf=0 old_odd=<k even ? R_baked : 0> old_even=<k odd ? R_baked : 0> e_late_early=<R_hist> cb_mixed=1 cb_xfer=1 both_ts=1 timestamps=1 readback_bytes=<sum of transfer-write bytes into buffers whose memory type has HOST_CACHED>
```
(`readback_bytes` depends on memory types: 16384 on RADV; on lavapipe, whose only host-visible type is HOST_CACHED and
whose types are all host visible, it also includes `dep_bufscratch` and `dep_const` when they landed in that type; the
scenario computes it from the types it allocated.) The scenario never checks pixels (under AFR exec=owner its
dependencies are stale by design) and passes unless a Vulkan call fails. It must not use device addresses (AFR.md
addendum 3). It is the dependency fixture other packages can reuse (D8 audit).

### 8.3 Bench: step 7 of `scripts/test-afr-lavapipe.sh`

Environment as steps 3-5 (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached,noncoherent`, xvfb).
Sub-checks (`--only 7.x`):

| Id | Run | Assertions from the layer log / stdout |
|---|---|---|
| 7.1 | full mirror smoke list + windowed `present`, `WDB_MODE=mirror WDB_AFR_REPORT=1`; again without the knob | every scenario passes in both; `AFR_DEP_INIT state=on` in the first only; no `MIRROR_LEAK`; final `MIRROR_STATS` keys `a_submits b_submits b_submits_sync_only drops_total shadow_gpu_writes b_calls_after_degrade` equal between the two runs, per scenario (F14 evidence); no `AFR_DEP*` line in the second |
| 7.2 | `dep_history --frames 30`, mirror | for every frame 4..29: each `DEP_EXPECT` key equals the same key of `AFR_DEP frame=<k>`; `dropped_ev=0 unresolved=0`; `AFR_DEP_TOP why=destroy` rows: `dep_hist0`/`dep_hist1`/`dep_acc` `class=persistent`, `dep_uav class=uav`, `dep_unknown class=unknown`, `dep_partial class=persistent`, no row named `dep_static` or `dep_transient` with `edge_bytes>0` |
| 7.3 | 7.2 with `WDB_TEST_B_EXEC=record_only` | every `AFR_DEP` line equal to 7.2's after removing keys ending in `_us` and `dt_us`, `fif` |
| 7.4 | 7.2 under `WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab` and under `exec=both` | as 7.3 (the recon describes the application's frames, not the routing) and `AFR_INIT state=on` |
| 7.5 | 7.2 with `WDB_AFR_REPORT=2` | `AFR_DEP_RES ... name="dep_hist<i>" bucket=read ... wq=3 rq=0 age=1` for frames >= 4; `bucket=unk name="dep_unknown"` on odd frames |
| 7.6 | `dep_history` under `WDB_MODE=recon WDB_AFR_REPORT=1` | `AFR_DEP_INIT state=off reason=mode`, no other `AFR_DEP` line |
| 7.7 | `WDB_AFR_REPORT=yes` | one WARN naming the knob; no `AFR_DEP` line |
| 7.8 | `log2summary.py` on 7.2's log | exit 0; the section, the table and a `Verdict:` line are present |
| 7.9 | `mt_record`, `secondary`, `mt_submit` with `WDB_AFR_REPORT=1` | pass; `unresolved=0`; `cb_unknown=0` in every `AFR_DEP` line |

### 8.4 One RX 9070 XT (two devices on one card)

Kit step `dep_recon` in `scripts/run_stage2.sh` and a row in `docs/AFR_RUNBOOK.md`:
1. `wdb_smoke dep_history` under mirror (RADV, b_exec=full: the scenario has no BDA) and under afr exec=owner: the 7.2
   assertions with RADV's sizes (the run script reuses the bench's comparison function).
2. Darktide, `WDB_MODE=mirror WDB_AFR_REPORT=1` (b_exec=record_only by topology), the same 5-minute route twice: native
   with TAA, and FSR 2/3 upscaling at Quality; frame generation off (`vkd3d-frame-structure.md` section 7). A third
   run without the knob on the same route for the cost comparison (MangoHud average FPS within 5 %), and a 60-second
   run with `WDB_AFR_REPORT=2` for the per-resource lines. Must show: `AFR_DEP_TOTAL why=destroy` (or periodic),
   `dropped_ev` near 0, `unresolved` near 0, `layer_us_p50` under 5 % of `dt_p50_us`, a verdict per setting, and the
   top table with the history / upscaler resources named or identifiable by format and extent.
3. Darktide with `WDB_MODE=afr WDB_TEST_B_EXEC=full WDB_AFR_EXEC=both` (if it starts): the same numbers as (2) within
   noise (proves the recon independent of routing on real content).

What only two cards show: the real transfer time per dependency byte (D3 rungs, PCIe 5.0 x8), whether the verdict's
predicted speed-up materialises, read positions in GPU time, and whether the `uav` / `unk` bytes are real dependencies
(the D8 audit on the same route answers this).

## 9. Invariants this package adds or relies on

- **F15 (recon)**: `WDB_AFR_REPORT` changes no Vulkan call, argument, result or ordering on A or B, no `MIRROR_STATS` /
  `AFR_STATS` value, and no wrapper flag that any other code reads (`kFlagDep` is read only by `release_wrapped`;
  `kFlagPipeUav/Bda` only by the recon). The only extra Vulkan calls are A's `vkGetImageMemoryRequirements` at bind.
- F14 holds because with the knob unset `MDev::dep` is null, `CbState::dep` stays null, and every hook is behind those
  tests; proven by step 7.1 and by the unchanged outputs of steps 3-6.
- F1 is untouched (no routing change). Invariant 10: no heap allocation on the command or submit path once warm (log
  capacity and work list are reused; registry growth happens on create paths). Invariant 16: every entry point is
  guarded.

## 9a. Files

New: `src/layer/mirror/dep_logic.h` (pure: UnitState, apply_event, buckets, quarter, SegList, range helpers, Log2Hist,
class rules, access-mask decoders), `src/layer/mirror/dep.h` (Options, LogHead/DepLog/DepEv, CallClock, entry points,
offered interfaces), `src/layer/mirror/dep_record.cpp` (every `rec_*`, log lifecycle), `src/layer/mirror/dep.cpp`
(registry, apply, close, fif, output), `src/generated/dep_hooks.h` (generated), `tests/unit/test_dep_logic.cpp`,
`tests/unit/test_dep_tracker.cpp`, `tools/wdb_smoke/sc_dep.cpp`.
Changed: `codegen/mirror.py`, `codegen/mirror_overrides.txt`, `src/generated/mirror_cmds.{h,cpp}` (regenerated),
`src/layer/mirror/runtime.h` (`CbState::dep`, `dep::LogHead`, `CmdClock`, flag bits, `release_wrapped`),
`state.h` (`MDev::dep`, `InstanceState::dep`), `cmdbuf.cpp`, `sync.cpp` (submit, present, swapchain images, waits),
`memory.cpp` (`note_bind`, `hw_vkAllocateMemory`, `hw_vkCreateImage`, `hw_vkCreateBuffer`), `objects.cpp` (names,
push template), `storage_rw.{h,cpp}`, `spirv_reflect.h`, `device.cpp`, `instance.cpp`, `common/config.cpp`,
`common/log.cpp`, `CMakeLists.txt` (sources, tests), `tools/log2summary.py`, `tests/tools/test_log2summary.py`,
`tools/wdb_smoke/{scenarios.cpp,scenarios.h,CMakeLists.txt}`, `scripts/test-afr-lavapipe.sh`, `scripts/run_stage2.sh`,
`docs/AFR.md`, `docs/AFR_RUNBOOK.md`.

`device.cpp`: `dep::device_created(*md)` after `afr::device_created`; `dep::device_destroying(*md)` in
`on_device_destroying` after `afr::device_destroying` (emits `AFR_DEP_TOTAL why=destroy` + the table, then frees the
tracker; logs that outlive it are freed with their command buffers and never touch it).

## 10. Build order (each commit keeps every bench green)

1. `dep_logic.h` + `tests/unit/test_dep_logic.cpp` (pure; no layer change).
2. `dep::Options` and knob rows; `MDev::dep`, `dep::Tracker` skeleton with `device_created` / `device_destroying`,
   `AFR_DEP_INIT`, cap-exempt tags; `log2summary` parses and prints the init line. Bench: 7.6, 7.7.
3. `CbState::dep`, `DepLog` lifecycle in `cmdbuf.cpp`, `CmdClock`; the `dep` directive with `draw` / `dispatch` /
   `none` and the completeness check (temporarily every remaining command as `none`); `on_submit` / `on_present` /
   `CallClock` in `sync.cpp`; per-frame `AFR_DEP` with work, classes, why bits, queries, CPU times. Regenerate.
   Bench: 7.1.
4. Registry hooks (memory, images, buffers, views, framebuffers, render passes, names, swapchain images,
   `kFlagDep` free path) and the image events (transfers, render scopes, barriers, clear attachments); buckets for
   images; `tests/unit/test_dep_tracker.cpp`.
5. Buffer segments and buffer events (copies, fills, binds, indirect, xfb, conditional, push descriptors, readback);
   pipeline flags (`storage_rw.cpp`, `spirv_reflect.h`), `DslInfo::bindless()`.
6. Frames in flight (wait hooks in `sync.cpp`).
7. Totals, percentiles, top table, retired list, classes, `AFR_DEP_RES`.
8. `log2summary.py` section, verdict, `--link-gbps`, `DepTests`.
9. `dep_history` scenario and bench step 7 (7.2-7.5, 7.8, 7.9).
10. Kit step `dep_recon`, `AFR_RUNBOOK.md` row, `docs/AFR.md` Stage 2b section "Dependency recon" (this spec's
    sections 1, 5, 7 condensed).

## 11. Interfaces

### Offered

- `dep::DepLog`, `dep::DepEv`, `dep::EvKind`, event flags, and `dep::for_each_event(const DepLog&, F)` (const visitor):
  the per-recording access summary. D8 (dependency synchronisation, the "current on device" tracking) consumes the same
  events at submit with the route known, instead of recording a second summary.
- `dep::log_wanted(const MDev&)`: true when any consumer needs the logs; this package sets it for `WDB_AFR_REPORT`;
  D5 / D8 may OR their own condition (logs recorded under AFR exec=owner always) without the tracker.
- `dep::for_each_host_read_write(const MDev&, const DepLog&, F(Wrapped* buf, uint64_t off, uint64_t size))`: the
  transfer writes of a recording into host-read memory (D5's per-submit list of readback ranges; GPU shader writes into
  readback memory are not in it, D5 must diff mapped ranges for those).
- `dep::resource_class(const MDev&, const Wrapped* image) -> ResClass` and `dep::is_persistent(...)`: the live class
  for D8's profile rule "persistent according to the recon" (valid when `WDB_AFR_REPORT` is on; `Unknown` otherwise).
- `dep::frame_of_last_render_write(const MDev&, const Wrapped* image, range)`: what D8's audit needs to name a stale
  resource in an `AFR_AUDIT mismatch` line.
- `wdb_smoke dep_history` (the dependency fixture) and the `AFR_DEP*` line formats for the kit and log2summary.
- `kFlagPipeUav` / `kFlagPipeBda` on pipeline wrappers (any package may read them).

### Needed

- From the owner of `sync.cpp` submit / present / waits (D1 / D2 package): the call sites of section 4 kept in their
  new structure: `on_submit` before the device loop of `submit_impl` (inside `aq_mutex` is fine: `Tracker::mu` is a
  leaf), `CallClock` brackets around each forwarded `QueueSubmit*` / `QueuePresentKHR`, `on_present` at the entry of the
  application's `vkQueuePresentKHR` (not in the D2 present thread), the wait hooks after A's success results.
- From the D4 (xfer variant) package: coordination on `codegen/mirror.py`'s command emitter and on `CbState` fields
  (both add A-pass lines and a field; merge order: whichever lands second rebases); D4's definition of "transfer-class
  command" must equal this package's `xfer_cmds` set (copies, blits, resolves, image clears, fills, updates, query
  copies, buffer markers) so that the recon's origin model matches what D4 replicates.
- From D5: agreement on wrapper flag bits: `0x10` / `0x20` (VkPipeline only) and `0x40` (`kFlagDep`, any type) are
  claimed here.
- From D8: the audit run on the same Darktide route, to convert `uav` / `unk` bytes into measured ones.

## 12. Objections to ARCH.md

1. **D6 counts only N -> N+1.** Render data written once and read for many frames (a baked probe, a shadow cache
   refreshed every k frames, a texture rendered at load) is stale on the device that did not write it in every frame of
   the other parity, not only in N+1. Concrete failure: a shadow cache rendered in frame 10 on A and sampled every frame
   after; D6's metric reports one dependency at frame 11 and zero after, while under pattern `ab` every B frame reads a
   cache B never rendered. This spec adds `old_odd` / `old_even` and the `static` class.
2. **D6 must state the execution model it measures.** Measured literally ("written by the GPU in N and read in N+1"),
   every upload copy and every clear is a dependency, and the report would say no-go for any streaming game. The bytes
   that matter are those written by work that only the owner executes under D4. This spec measures origin (section 1.1)
   and reports replicated writes separately (`w_repl`).
3. **"Unknown" conflates two things.** Bytes a shader rewrote without a discard (`uav`) and bytes nobody visibly touched
   (`unk`) need different follow-ups (the first is a likely full overwrite by a compute pass, the second a likely
   bindless read). They are separate buckets here; both count as "possible".
4. **Position is command order, not GPU time.** D6 asks for "the position in the frame (first / last quarter)". The
   layer can only count submitted commands; a frame of 2000 cheap shadow draws followed by 40 expensive full-screen
   passes puts the expensive tail in a thin slice of the ordinal. The verdict's cost model therefore has a systematic
   error. Measuring GPU time needs timestamps written into the application's command buffers, which is not observe-only
   (it changes A's command stream and query state). Not built in Stage 2b; the report labels positions "by command
   count". If the two-card measurements disagree with the verdict, a follow-up `WDB_AFR_REPORT_GPU_TIME` (layer
   timestamps at command-buffer boundaries on A) is the fix.
5. **"Frames in flight" is not observable by an observe-only layer** except through the application's waits. The spec
   defines it that way (section 4.5); it is an upper bound.
6. **Buffer numbers are a lower bound for vkd3d-proton titles** (global memory barriers only, root descriptors by
   address). D6's "granularity: buffer byte range" is implemented, but the go/no-go must rest on images plus the audit.

## 13. Risks

- Cost on Darktide is estimated, not measured; the escape hatches are `WDB_AFR_REPORT_BUFFERS=0` and the per-frame
  `dep_us` / `layer_us` fields that show the problem in the same run.
- vkd3d-proton may not forward D3D12 `SetName` to `vkSetDebugUtilsObjectNameEXT` (it does only with debug utils
  enabled), so the table may show `name=-`; format + extent + usage usually identify history and upscaler targets.
- With `VK_KHR_unified_image_layouts` forwarded (today `FORWARD ?`), vkd3d-proton keeps images in GENERAL; the recon
  uses access masks, not layouts (except UNDEFINED), so it keeps working, but vkd3d-proton may emit fewer per-image
  barriers when the layout does not change; then `unk` grows. If it does, hiding the extension in mirror mode while
  the recon runs is a one-line policy change for a later decision (not done here: it would change behaviour, F15).
- The open-ended read heuristic can over- or under-attribute vertex / index reads; counted (`open_reads`).
- Multi-queue submits from other threads (async compute) are attributed to the frame current at submit; vkd3d-proton
  can submit frame N+1 compute before present N (`vkd3d-frame-structure.md` 9.3): off-by-one frames show as
  `submits_off`; their positions are approximate.
- Merge conflicts with D4 in `mirror.py` / generated code, and with D1 / D2 in `sync.cpp`.
- The verdict thresholds (1.6, 1.4, 0.7) are judgement, printed with the inputs so the owner can re-decide.
