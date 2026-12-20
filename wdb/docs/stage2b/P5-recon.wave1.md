# P5-recon, wave 1: the core as built, and the hook interface for wave 2

Written 2026-11-17 by the P5 core lane. Read with `P5-recon.md`, `P5-recon.critique.md` and `DECISIONS.md` item 16;
where this note and the spec differ, this note describes the code and says why.

Wave 1 built everything that needs no codegen change and no hook in a file another lane owns. **Nothing in the layer
calls it yet**: `WDB_AFR_REPORT` is not a known knob, no `AFR_DEP*` line is emitted, and mirror / afr behaviour is
unchanged (F1, F14).

**Wave 2 (2026-11-18): the hooks of section 3 are built.** The layer as wired, the frame-end detection (`AFR_DEP_FEND`), the
deviations from this note (`cb_both` counts render work only, a list of live trackers instead of a wrapper map, decisions the
record side cannot make moved to submit) and the tests are in `docs/AFR.md` section 14; the line formats of section 2 below
stand, with `AFR_DEP_FEND` added.

| File | What |
|---|---|
| `src/layer/mirror/dep_logic.h` | pure: unit state machine, barrier decoding, `bucket_of`, quarters, image ranges and units, `SegList`, `Log2Hist`, resource and command-buffer classes, the replicating command list, `parse_options` |
| `src/layer/mirror/dep_track.{h,cpp}` | `DepLog` (record side), `Tracker` (registry by opaque keys, apply, close, totals, top table, retired list, frames in flight, costs); no Vulkan, no logging |
| `src/layer/mirror/dep_report.{h,cpp}` | the `AFR_DEP*` line formats (message part, no prefix) |
| `tests/unit/test_dep_logic.cpp`, `tests/unit/test_dep_tracker.cpp` | `wdb_mirror_tests` (ctest `mirror_unit`); also clean under ASan, UBSan and TSan |
| `src/common/log.cpp` | `AFR_DEP_INIT`, `AFR_DEP_TOTAL`, `AFR_DEP_TOP` are cap-exempt (`tests/unit/test_log.cpp`) |
| `tools/log2summary.py`, `tests/tools/test_log2summary.py` | section "AFR dependency recon", the verdict, `--link-gbytes-s`, `DepTests` |
| `CMakeLists.txt` | `dep_track.cpp`, `dep_report.cpp` in `wdb_mirror_core`; the two tests in `wdb_mirror_tests` |

## 1. Unit model (as built)

Per image subresource (per mip when `mips * layers > 64`) and per byte segment of a `VkDeviceMemory`, a `UnitState`
(`dep_logic.h`). Frames are stored +1. The rules, in the order `apply_access` / `apply_barrier` apply them:

1. **Window.** `sync_frame` is the frame of the unit's last barrier or exact access. A src-side access of a barrier
   (`ReadWin` from read bits, `UavWrite` from `SHADER_WRITE` / `SHADER_STORAGE_WRITE` / `MEMORY_WRITE`) whose window
   opened in an earlier frame belongs to that frame (critique item 1): it is never the first event of the current
   frame. A `ReadWin` there changes nothing; a `UavWrite` there becomes a render write of frame `sync_frame` at its end
   (`rw_ord = kOrdLate`, quarter 3), unless an exact write came after the window opened. Counted as `win_prev`.
2. **MEMORY_WRITE after a replicated transfer.** When the last exact write since the window opened was replicated, a
   `MEMORY_WRITE`-only src declares that transfer, not a shader write: dropped, counted as `mem_repl`.
3. **First event** of the frame: `Read`/`ReadDecl` -> Read, `ReadWin` -> ReadWin, full `Write`/`Discard` -> Over, partial
   `Write` -> Rmw, `UavWrite` -> Uav; it records the age (`cur - rw_frame`) and the write quarter seen. `Touch` never is.
4. **Origin.** Render writes set `rw_frame = cur`; a replicated full write or a discard clears it; a replicated partial
   write leaves it.
5. **A barrier** applies src side, then the discard (`oldLayout UNDEFINED`), then the dst side, then opens a new window.
6. **Close** (`bucket_of`, a total function, critique item 9): with the first event in this frame, age 1 gives
   read / rmw / uav / over, age >= 2 with a read gives old_odd / old_even; with no event in this frame and
   `rw_frame == cur - 1` it is `unk`; everything else is no bucket.

Deviations from `P5-recon.md` section 1.3 (each forced by the critique's scenarios):

- **Dst-side declared reads use only the reads no command records exactly** (`acc::kDeclReadBits`: uniform, input
  attachment, shader, sampled, storage, SBT, acceleration structure, generic memory reads). The spec used every read
  bit; then vkd3d-proton's transition into RENDER_TARGET (dst `COLOR_ATTACHMENT_READ | WRITE`) followed by `loadOp
  CLEAR` makes every render target a `read` dependency (the same false positive as critique item 1, on the dst side).
  Attachment loads, transfer sources, vertex / index / indirect / count / conditional / xfb-counter reads are recorded
  by their commands. The src side still uses every read bit (harmless: rule 1).
- **Barrier order is src, discard, dst** (spec: discard, src, dst): a read in the current window before an
  `UNDEFINED` transition read the old contents.
- A dst `MEMORY_READ` is a declared read: vkd3d-proton's lazy `MEMORY_WRITE -> MEMORY_READ` barrier before a partial copy
  of last frame's render data therefore gives `read` instead of `rmw`; both are observed, the total is the same, and it
  is never `uav` (`test_dep_tracker.cpp` "MEMORY_WRITE -> MEMORY_READ").
- **Origin of transfer writes into readback memory** (`MemDesc::host_read`) is render: DECISIONS item 15 keeps them out
  of the xfer variant, so the device that skips the frame does not execute them.
- A **resource destroyed** during a frame is evaluated at the close if it had an event in that frame (its last frame's
  numbers count), skipped if it was only carried; then retired and freed.
- **Classes** (`res_class`, counts are frames): `xfer_only` (render never wrote it), `cache` (reads of render data two or
  more frames old in at least 2 frames and at least as often as reads of last frame's data: DECISIONS item 16's
  long-lived caches; replaces the spec's `static`), `persistent`, `uav`, `unknown`, `transient`.
  `edge_bytes` (the table's rank) adds `old_odd` bytes to observed + possible, so caches rank.
- **Units are allocated at registration** (`add_image`), segment vectors reserve 8 at `add_memory` (critique item 12c).
  Growth of a segment list beyond its reservation and the first growth of a `DepLog` allocate on the submit / record
  path: the recon is exempt from invariant 10 there (only with `WDB_AFR_REPORT` set; capacity is kept afterwards).
- **The verdict rests on image bytes** (DECISIONS item 16); buffer observed bytes are printed as a lower bound and a
  caveat. The quarter arrays `e_wq` / `e_rq` / `p_wq` stay images + buffers (they shape the latency term only).

## 2. Log lines (exact; keys append-only)

Formatted by `dep_report.cpp`; the layer logs each with `INFO` and `"%s"`. `kLineCap` 3072 fits every line.

```
AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror b_exec=record_only level=1 buffers=1 top=24 period_s=60 pos=cmd_ordinal fif=app_waits buf_bytes=lower_bound blind=descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav
AFR_DEP_INIT dev=D0 state=off reason=mode mode=recon
```
```
AFR_DEP dev=D0 frame= dt_us= work= submits= submits_off= cbs= cb_render= cb_mixed= cb_xfer= cb_empty= cb_unknown= cb_both= both_query= both_ts= both_event= both_readback= cb_incomplete= cb_resubmit= w_render= w_repl= e_read_img= e_read_buf= e_rmw_img= e_rmw_buf= e_uav_img= e_uav_buf= e_over_img= e_over_buf= e_unk_img= e_unk_buf= e_units= e_wq=a,b,c,d e_rq=a,b,c,d,? p_wq=a,b,c,d e_late_early= tail_pm=|- old_odd= old_even= old_odd_img= old_even_img= win_prev= mem_repl= draws= dispatches= uav_cmds= bda_cmds= bindless_binds= push_reads= push_tmpl= open_reads= queries= timestamps= query_copies= readback_bytes= readback_cmds= fif=|- fif_block=|- mirror_rec_us= dep_rec_us= rec_cmds= submit_us= submit_b_us= present_us= dep_us= dropped_ev= unresolved=
AFR_DEP_RES dev=D0 frame=812 kind=img id=812 name="TAA_History" bucket=read bytes=29491200 wq=3 rq=0 age=1
AFR_DEP_TOTAL dev=D0 why=periodic|destroy frames= empty_frames= res_img= res_mem= segs= seg_coarsened= mem_bytes= log_bytes_hwm= e_read= e_rmw= e_uav= e_over= e_unk= old_odd= old_even= win_prev= mem_repl= obs_p50= obs_p95= obs_max= pos_p50= pos_p95= pos_max= obs_img_p95= pos_img_p95= dt_p50_us= dt_p95_us= fif_p50= fif_max= fif_block_n= fif_block_p50= fif_block_max= layer_us_p50= layer_us_p95= dep_cost_us_p50= dep_cost_us_p95= dep_us_p50= dep_us_p95= lock_wait_us_max= cb_render= cb_mixed= cb_xfer= cb_both= both_query= both_ts= both_event= both_readback= dropped_ev= unresolved= top_rows=
AFR_DEP_TOP dev=D0 why= rank= kind=img|buf id= name="..."|- fmt= extent=WxHxD|- mips= layers= samples= usage=0x.. bytes= live=0|1 class= frames_w= e_read= e_rmw= e_uav= e_over= e_unk= old_odd= old_even= edge_bytes= wq= rq= first_w=|- last_w=|-
```

Changes against the spec's section 5, all from the critique: `rec_us` is split into `mirror_rec_us` (the whole
generated command, informational) and `dep_rec_us` (the recon's hooks + `log_begin`/`log_end`) (item 8); `fif_block`
per frame and `fif_block_n/_p50/_max` in the totals (item 6); `win_prev`, `mem_repl` (item 1); `old_even`,
`old_odd_img`, `old_even_img`, `obs_img_p95`, `pos_img_p95` (DECISIONS 16: the verdict uses images);
`dep_cost_us_*` = `dep_rec_us + dep_us` (item 8's gate; `layer_us_*` stays a reported figure); `top_rows` (item 12d:
log2summary detects a truncated table); `class=cache` (DECISIONS 16); `rq=-` in `AFR_DEP_RES` for uav / unk; names
replace `"` by `'`. `pos=cmd_ordinal fif=app_waits buf_bytes=lower_bound` in `AFR_DEP_INIT` say how to read the
numbers. Where these formats are documented for users: `docs/AFR.md` "Dependency recon" (wave 2 / step 10 of the
spec) copies this section.

## 3. Hook interface for wave 2

All hooks live in `src/layer/mirror/dep_record.cpp` (record side) and `src/layer/mirror/dep.cpp` (registry, submit,
present, waits, logging); declarations in `dep.h`. Every entry point is wrapped in `guard_void` / `guard_ret`
(invariant 16) and returns at once when `md.dep == nullptr` / `st->dep == nullptr`. None calls device B (invariant 22
does not apply: no `dtab(md, 1)`, no `BSanctioned`). The only extra Vulkan call is A's read-only
`vkGetImageMemoryRequirements` in `hw_vkCreateImage` (below), never at bind (critique item 2).

### 3.1 State

- `MDev::dep` (`state.h`): `dep::Tracker*`, made by `dep::device_created(MDev&)` when `InstanceState::dep.on()`.
- `InstanceState::dep` (`state.h`): `dep::Options`, from `dep::parse_options(getenv-equivalents of WDB_AFR_REPORT,
  WDB_AFR_REPORT_TOP, WDB_AFR_REPORT_PERIOD_S, WDB_AFR_REPORT_BUFFERS)` through the common config in
  `mirror/instance.cpp`; each warning string is logged as one `WARN` as given.
- `CbState::dep` (`runtime.h`, after P3's fields): `dep::DepLog*` (a `DepLog` is a `LogHead`; `runtime.h` includes
  `dep_track.h` or moves `LogHead` there). Null unless `md->dep`.
- Knob rows for `common/config.cpp` (add them in the same commit that makes `device_created` read them, not before):

```
{"WDB_AFR_REPORT", "0", "mirror / afr: dependency recon (observe only): 0 off | 1 AFR_DEP per frame, totals and the top table | 2 also AFR_DEP_RES detail lines"},
{"WDB_AFR_REPORT_TOP", "24", "dependency recon: rows of the AFR_DEP_TOP table (1-256)"},
{"WDB_AFR_REPORT_PERIOD_S", "60", "dependency recon: seconds between periodic AFR_DEP_TOTAL / AFR_DEP_TOP (0 = only at device destroy)"},
{"WDB_AFR_REPORT_BUFFERS", "1", "dependency recon: 0 tracks images only (if buffer tracking costs too much on a title)"},
```

- `WDB_MODE=recon` (critique item 10): `entry.cpp` / `recon.cpp` logs `AFR_DEP_INIT dev=D<n> state=off reason=mode
  mode=recon` once per device when `WDB_AFR_REPORT` is set (format_init with `on = false`); nothing else.

### 3.2 Codegen directive (owner: P3's `codegen/mirror.py`, wave 2 adds the `dep` directive on top)

`dep <draw|dispatch|xfer|hook|none> <cmd-glob>...`; every generated `vkCmd*` named by exactly one directive; a glob
that matches nothing is an error. **The authoritative command list is whatever `gen.py` reports as generated
`vkCmd*`** (critique item 11); today that list has no `vkCmdDrawMulti*`, no `*IndirectCountAMD`, no
`vkCmdBindShadersEXT`, so those names must not appear literally.

Emission, in A's pass only, at the place of the 2a `afr_note*` calls (after the unwrap validated the handles, after
the `wd_uc.missing` check), with the **application's** (wrapped) parameters:

```
        if (wd_d == 0 && wd_st->dep) dep::rec_<Name>(wd_st, <the command's parameters without commandBuffer>);
```

and, right after the `if (!wd_st) {...}` block of every generated `vkCmd*`, the whole-command sample (informational,
`mirror_rec_us`):

```
    const dep::CmdClock wd_clk(wd_st);   // if (LogHead* l = st->dep; l && ((++l->cmds & 63u) == 0)) time it
```

Each `rec_*` samples its own time 1 in 64 calls into `LogHead::hooks / hook_samples / hook_sampled_ns` (`dep_rec_us`).
Threading: the recording thread only (Vulkan external synchronisation of the command buffer); no lock; no allocation
once the log's capacity is warm.

`DepEv` fields per command (positions: `pos = log->work` before the command's increment; scope-end writes take `work`
at the end command). `R` = `pack_range(...)` of the subresource range (aspects merged); `A` = `pack_area(renderArea)`.

| Directive | Commands | Events and counters |
|---|---|---|
| `draw` | `vkCmdDraw vkCmdDrawIndexed vkCmdDrawMeshTasksEXT` | `++work ++draws has_render`; `pipe_flags[0]` Uav / Bda -> `++uav_cmds` / `++bda_cmds` |
| `dispatch` | `vkCmdDispatch` | the same with `dispatches`, `pipe_flags[1]` |
| `hook` | `vkCmdDrawIndirect* vkCmdDrawIndexedIndirect* vkCmdDrawMeshTasksIndirect*EXT vkCmdDispatchIndirect vkCmdDrawIndirectByteCountEXT` | as draw / dispatch, plus `Read` `kEvBuffer` of the argument range `[offset, offset + (n-1)*stride + size)` and 4 bytes of the count buffer |
| `xfer` | the 22 commands of `dep::kReplicatingCmds` (= P3's `afr xfer` transfer commands: copies, blits, resolves, image clears, fills, updates) | per region: source `Read` with `kEvXferSrc` (never deduplicated) immediately followed by the destination `Write` with `kEvDerived` (`kEvFull` when the region covers the whole subresource: `region_full`; buffers always `kEvFull`); clears / fills / updates: `Write kEvFull` (clears: only if all aspects of the format), no source; `++work ++xfer_cmds`. More than 64 regions: one bounding event without `kEvFull` |
| `hook` | `vkCmdCopyQueryPoolResults vkCmdWriteBufferMarker{,2}AMD` | `Write kEvBuffer kEvFull kEvRender` (render origin: critique item 3; P3 classifies both `none`); `++query_copies`; `++work` |
| `hook` | `vkCmdBeginRendering{,KHR}` | `++work has_render`; per attachment view: unless `RESUMING`, `LOAD` -> `Read kEvView a=A`; `CLEAR`/`DONT_CARE`/`NONE` -> `Discard kEvView a=A` (the tracker decides full coverage against the image: critique item 12a); read-only layouts -> `Read`, no store; the attachments go into `DepLog::scope` |
| `hook` | `vkCmdEndRendering{,KHR}` | per scope attachment: `STORE` -> `Write kEvView kEvRender a=A`; `DONT_CARE`/`NONE` -> `Discard kEvView a=A`; resolve views -> `Write kEvView kEvRender kEvFull` |
| `hook` | `vkCmdBeginRenderPass{,2,2KHR}` | `++work has_render`; per attachment `i`: `RpLoad kEvFb res=framebuffer aux=i a=A b=(uintptr)renderPass`; imageless framebuffers: `RpLoad kEvView res=view aux=i a=A b=renderPass`; `scope.fb/rp` kept |
| `hook` | `vkCmdEndRenderPass{,2,2KHR}` | per attachment `i`: `RpStore` with the same fields (the render pass's `kRpStore` / `kRpResolve` decide) |
| `none` | `vkCmdNextSubpass*` | input attachments are not tracked |
| `hook` | `vkCmdClearAttachments` | `++work`; per cleared attachment of the open scope: `Write kEvView kEvRender` (`kEvFull` when a rect covers the extent and all layers) |
| `hook` | `vkCmdPipelineBarrier{,2,2KHR} vkCmdWaitEvents{,2,2KHR}` | per image barrier: `Barrier res=image a=R aux=barrier_bits(src, dst, oldLayout == UNDEFINED)`; per buffer barrier: `Barrier kEvBuffer a=offset b=size aux=barrier_bits(src, dst, false)`; global memory barriers: nothing. WaitEvents: `why |= kWhyEvent` |
| `hook` | `vkCmdBindPipeline` | `pipe_flags[bindPoint == COMPUTE]` = the pipeline wrapper's `kFlagPipeUav | kFlagPipeBda` |
| `hook` | `vkCmdBindVertexBuffers* vkCmdBindIndexBuffer*` | `Read kEvBuffer` (with `kEvOpenEnded` when no size is given) |
| `hook` | `vkCmdBindTransformFeedbackBuffersEXT`, `vkCmdBegin/EndTransformFeedbackEXT`, `vkCmdBeginConditionalRenderingEXT` | xfb ranges `Write kEvBuffer kEvRender`; counters `Read` / `Write kEvRender` 4 bytes; conditional `Read` 4 bytes |
| `hook` | `vkCmdBindDescriptorSets*` | `++bindless_binds` per bindless layout |
| `hook` | `vkCmdPushDescriptorSet*` | `Read` per image view / buffer range, `++push_reads` |
| `hook` | `vkCmdBeginQuery*`, `vkCmdWriteTimestamp*`, `vkCmdSetEvent*`, `vkCmdResetEvent*` | `++queries` + `why |= kWhyQuery`; `++timestamps` + `kWhyTimestamp`; `kWhyEvent` (the why bits follow Stage 2a's `afr both` globs) |
| `hook` | `vkCmdExecuteCommands` | `log->append_secondary(*secondary_log)` per secondary with a log |
| `none` | everything else (`vkCmdSet*`, push constants, labels, `vkCmdEndQuery*`, `vkCmdResetQueryPool`, `vkCmdEndConditionalRenderingEXT`, `vkCmdSetRendering*`) | nothing |

Readback (`kWhyReadback`): where Stage 2a calls `afr_note_dst` with `kFlagHostRead`, `rec_*` sets `why |= kWhyReadback`
(critique item 4). `cb_both` itself is not decided by the recon: `on_submit` passes `CbState::afr`, and the tracker
counts `afr & kCbBoth`. Bench assertion to add (item 4): under `WDB_AFR_EXEC=owner` the per-run sum of `cb_both` equals
`AFR_STATS cbs_both`.

### 3.3 Hand-written call sites

| Call | Where | Threading |
|---|---|---|
| `dep::log_begin(MDev&, CbState*, const VkCommandBufferBeginInfo*)` -> `DepLog::begin(secondary, RENDER_PASS_CONTINUE)` (allocates the `DepLog` with `new (std::nothrow)` on first use), `dep::log_end(CbState*)` | `cmdbuf.cpp hw_vkBeginCommandBuffer` after `reset_cb_state`, `hw_vkEndCommandBuffer`; both add their time to `own_ns`; `drop_pool_cbs` and `hw_vkFreeCommandBuffers` delete the log before the slab release | recording thread |
| `Tracker::add_memory(mem, id, MemDesc{size, typeIndex, host_read})` | `memory.cpp hw_vkAllocateMemory` for **every** allocation (critique item 2), `host_read` = A's type has `HOST_VISIBLE|HOST_CACHED` or a `kRefuseFlags` bit | create path, `Tracker::mu` |
| `Tracker::add_image(img, id, ImageDesc{..., bytes})` | `memory.cpp hw_vkCreateImage` after `create_wrapped`; `bytes` from `vkGetImageMemoryRequirements` on A there (it already skips `DISJOINT`; a disjoint image sums `vkGetImageMemoryRequirements2` per plane), never at bind | create path |
| `Tracker::add_buffer(buf, size)`, `Tracker::bind_buffer(buf, mem, off)` | `hw_vkCreateBuffer`; `bind1` next to `note_bind` and the two loops of `bind_all` (they hold `md`); a bind with `mem == VK_NULL_HANDLE` (swapchain bind info) is skipped and counted | create / bind path |
| `Tracker::add_view(view, image, pack_range(...))`, `add_framebuffer(fb, views, n)`, `add_render_pass(rp, att_flags, n)` | new `post_create` directives (codegen, wave 2) for `vkCreateImageView`, `vkCreateFramebuffer`, `vkCreateRenderPass{,2,2KHR}`; `att_flags` per attachment: `kRpLoad` (`loadOp` or `stencilLoadOp` LOAD), `kRpStore`, `kRpInitUndef`, `kRpResolve` (a subpass resolve target) | create path |
| `Tracker::add_image(..., swapchain = true)` | `sync.cpp hw_vkGetSwapchainImagesKHR` (excluded from every count) | create path |
| `Tracker::set_name(obj, name)` | `objects.cpp`, next to both `mem_note_name` calls | any thread |
| `Tracker::forget(obj)` | `runtime.h release_wrapped` when `wflags(w) & kFlagDep`, through a process-wide `dep::Registry` (critique item 5): `FlatPtrMap<const Wrapped*, Tracker*>` under its own leaf mutex; `device_destroying` detaches every entry of its tracker under that mutex before freeing it; lock order registry mutex -> `Tracker::mu`, never the reverse; `kFlagDep` is cleared on release | every destroy path, including B-deferred ones |
| `auto s = Tracker::submit(tid); s.cb(st ? static_cast<DepLog*>(st->dep) : nullptr, st ? st->afr : 0)` per command buffer, in batch order | `sync.cpp submit_impl`, after `afr::route_now`, before the device loop (inside `aq_mutex` is fine: `Tracker::mu` is a leaf); `Tracker::note_fence_signal(fence)` and `note_timeline_signal(sem, value)` per batch after the `Submit` object is gone | application submit thread |
| `Tracker::present(tid, &frame)`; then, outside every lock, log `format_frame`, the `AFR_DEP_RES` lines (level 2), and when it returned true `totals("periodic", ...)` + `format_total` + `format_top` per row | first statement of the application's `hw_vkQueuePresentKHR` after the `md` / queue checks (before `afr::begin_present`; never in P1's present thread) | application present thread |
| `Tracker::on_fence_done(fence, blocked)`, `on_timeline_reached(sem, value, blocked)` | `sync.cpp` after A's success results: `vkWaitForFences` (each fence when `waitAll` or `n == 1`), `vkGetFenceStatus`, `vkWaitSemaphores` (each pair unless `WAIT_ANY` with several), `vkGetSemaphoreCounterValue` (the returned value, `blocked = false`); `blocked` = the first A slice returned `VK_TIMEOUT` or the call took more than 100 us | any thread; `fif_mu` only |
| `Tracker::add_costs(submit_ns, submit_b_ns, present_ns)` | the `CallClock` destructors in `submit_impl` / `hw_vkQueuePresentKHR` (total minus A's and B's driver time; B's driver time separately) | any thread, atomics |
| `Tracker::note_log_bytes(log->bytes())` | `log_end` when the capacity grew | recording thread |
| `dep::device_created(MDev&)` / `dep::device_destroying(MDev&)` | `device.cpp` after `afr::device_created` / `afr::device_destroying`; destroy: `totals("destroy")`, log, detach the registry, delete the tracker | device thread |

## 4. The `dep_history` fixture with every barrier (critique item 7)

`test_dep_tracker.cpp` replays this shape (namespace `hist`); the wave-2 scenario `sc_dep.cpp` must record the same
barriers so its `DEP_EXPECT` equals the unit test's. All images 64x64 `R8G8B8A8_UNORM`, 1 mip, 1 layer; `R` = their
requirement size. Layouts: U undefined, TS/TD transfer src/dst, CA colour attachment, SRO shader read-only, G general.
Masks: TW transfer write, TR transfer read, CAW colour attachment write, CARW `COLOR_ATTACHMENT_READ|WRITE`, SR shader
read, SW shader write. Frame k is the k-th application present; the acquire and the final blit into the swapchain image
are not counted (swapchain images are excluded; the blit is one work command at the end of the frame).

Frame 0: `hist0`, `hist1` U->TS (0 -> TR); `scratch`, `scratch2`, `partial`, `static` U->TD (0 -> TW); `acc`,
`transient` U->CA (0 -> CARW); `uav` U->G (0 -> SR); `unknown`, `rerender` U->SRO (0 -> SR); copy buffer `dep_upload` ->
`static`; `static` TD->SRO (TW -> SR). Frame 1: `baked` U->CA (0 -> CARW), CLEAR, draw, STORE, CA->TS (CAW -> TR).
Frame k >= 2: xfer-only command buffer `vkCmdUpdateBuffer(dep_const)`, then the main one:

1. `scratch` TS->TD (TR -> TW); `scratch2` TD->TD (TW -> TW); copy `hist[(k+1)%2]` -> `scratch`; copy `baked` ->
   `scratch2`; buffer barrier `bufscratch` (TR -> TW); copy `bufu[0,4096)` -> `bufscratch`.
2. (new, critique item 7) `rerender` SRO->CA (SR -> CARW), CLEAR, draw, STORE, CA->SRO (CAW -> SR).
3. `transient` CA->CA (CAW -> CARW), CLEAR, 2 draws (the second samples `unknown`, `static`, `rerender` through a
   descriptor set), STORE.
4. `acc` CA->CA (CAW -> CARW), LOAD, draw, STORE.
5. `scratch` TD->TS (TW -> TR); `partial` TD->TD (TW -> TW); copy `scratch` -> `partial` 32x32 at (0,0).
6. `uav` G->G (SR -> SW); buffer barrier `bufu` (TR -> SW); dispatch writing `uav` and `bufu`; `uav` G->G (SW -> SR);
   buffer barrier `bufu` (SW -> TR).
7. even k: `unknown` SRO->CA (SR -> CARW), CLEAR, draw, STORE, CA->SRO (CAW -> SR).
8. `hist[k%2]` TS->CA (TR -> CARW), DONT_CARE, draw, STORE.
9. `hist[k%2]` CA->TS (CAW -> TR); copy image to buffer `hist[k%2]` -> `dep_readback`; `vkCmdWriteTimestamp`.
10. blit `hist[k%2]` -> swapchain image.

Expected from frame 4 on (`R` per image; `dep_bufu`, `dep_bufscratch`, `dep_const` sub-allocated from one
device-local allocation, `dep_readback` 16384 B in host-cached memory):

```
e_read_img = 2R (hist[(k+1)%2], acc)      e_rmw_img = R (partial)     e_uav_img = R (uav)
e_over_img = 4R (transient, scratch, scratch2, rerender)              e_unk_img = k odd ? R (unknown) : 0
e_read_buf = 4096 (bufu)   e_over_buf = 4096 + 16384 (bufscratch, readback)   e_uav_buf = e_unk_buf = e_rmw_buf = 0
old_odd = k even ? R (baked) : 0          old_even = k odd ? R : 0
e_late_early = R + (k even ? 4096 : 0)    (bufu's write is in the last quarter of the 17-command odd frames only)
work = k odd ? 17 : 19   cb_mixed = 1   cb_xfer = 1   timestamps = 1   readback_bytes = 16384 (RADV; on lavapipe also any
transfer write into a host-cached type the scenario allocated)   unresolved = 0   dropped_ev = 0
classes at destroy: hist0, hist1, acc, partial persistent; uav uav; unknown unknown; baked cache; static, transient,
rerender, scratch, scratch2 no row with edge_bytes > 0
```

`cb_both` / `both_*` depend on Stage 2a's routing flags, which the scenario does not control (the timestamp makes the
main command buffer `kCbBoth`).

## 5. Critique items: status in wave 1

| Item | Status |
|---|---|
| 1 critical, barrier src side | done in `dep_logic.h` (`sync_frame`, `win_prev`, MEMORY_WRITE after a replicated transfer); tests for the three patterns and the re-rendered target |
| 2 on_bind | interface only (section 3.3): registration from `hw_vkAllocateMemory` for every allocation, sizes from `hw_vkCreateImage`, bind calls from `bind1` / `bind_all` |
| 3 write origin | done: `kReplicatingCmds` equals P3's transfer class (unit test); query copies and markers are render origin |
| 4 cb_both | done in the tracker (`afr & kCbBoth`); why bits only as reasons; the bench assertion is wave 2's |
| 5 registry | interface only (section 3.3); the core `Tracker::forget` is safe against later events (they resolve `unresolved`) |
| 6 frames in flight | done: `fif_block` from blocking waits; the no-go needs >= 100 samples; `-` is missing |
| 7 fixture barriers | done in the unit test and section 4; the wave-2 scenario follows it |
| 8 cost | done: `mirror_rec_us` vs `dep_rec_us`; gate `dep_cost_us` (dep_rec + dep) < 3 % in log2summary |
| 9 bucket_of | done, total, unit-tested for stale states |
| 10 recon mode | interface only (section 3.1) |
| 11 directive names | interface only (section 3.2) |
| 12a render area | done: events carry the area, full coverage decided at apply |
| 12b link unit | done: `--link-gbytes-s` |
| 12c invariant 10 | units at registration, segments reserved; the residual exemption is stated in section 1 |
| 12d table logging | done: reports are returned by value, logged outside the lock, `top_rows` lets log2summary detect truncation |
