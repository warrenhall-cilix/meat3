# P3: the xfer variant (ARCH D4), build spec

Package P3 of Stage 2b. It elaborates ARCH.md D4 against the Stage 2a code (snapshot `scratchpad/wt/kit/wdb`). Read with
`docs/AFR.md` (A1-A12, F1-F9, addenda) and `docs/DESIGN.md` invariants 1-22. "A" is device 0, "B" device 1, "d" either.
Function names are authoritative; line numbers are not given because the snapshot is being edited elsewhere.

Where this spec departs from ARCH D4 it says so in section 14 (Objections) and specifies the departure; everything else is
D4 as written.

---------------------------------------------------------------------------------------------------------------------------

## 1. What this package does, in one page

Today (Stage 2a), under `WDB_AFR_EXEC=owner` and an owner route, a command buffer with render work (`kCbRender`, not
`kCbBoth`) runs on the frame's owner and the other device gets the same batch **without that command buffer**. The
non-owner therefore misses the uploads, copies, clears and layout transitions recorded in mixed command buffers
(vkd3d-proton records every ResourceBarrier and every CopyBufferRegion/CopyTextureRegion into ordinary command lists:
research `vkd3d-frame-structure.md` section 3.1 and "Design consequences" 5).

P3 adds, per application command buffer and per device, a second layer-made command buffer, the **xfer variant**,
recorded at the same time as the full one. It holds the commands of the xfer class (section 2): barriers and transfers
outside render scopes, legacy render-pass instances emptied of their contents, query state commands and debug labels.
At submit, for a command buffer that carries frame work, the device that does not run the full recording runs the
xfer variant instead of nothing.

Properties (proved in section 7):

- After every submit both devices hold the same image layouts, the same queue-family ownership and the same query
  availability state.
- A buffer range or image subresource written only by xfer-class commands from inputs that are current on both
  devices is current on both devices (bit-exact on identical hardware).
- What the render work writes (attachments, storage writes, dispatch outputs, resolves at render-scope end, query
  results) is current only on the device that ran the full recording. That is "stale by design" and is the input of the
  dependency packages (D6 recon, D8 synchronisation).

Mirror mode, `exec=both`, and `exec=owner` with `WDB_AFR_XFER=off` behave exactly as Stage 2a (section 10).

---------------------------------------------------------------------------------------------------------------------------

## 2. Classification of every generated vkCmd*

### 2.1 Classes

The Stage 2a `afr` codegen directive (`codegen/mirror_overrides.txt`, `codegen/mirror.py` `AFR_CLASSES`) gains three
classes. A command may carry several classes.

| Class | Meaning | Emitted in A's pass |
|---|---|---|
| `render` (2a) | frame work | `afr_note(st, kCbRender)` |
| `both` (2a) | must run in full on both devices | `afr_note(st, kCbBoth)` |
| `secondaries` (2a) | OR the secondaries' flags into the primary | `afr_note_secondaries(...)` |
| `xfer` (new) | recorded into the xfer variant when A is **outside** a render scope at this command | see 3.3 |
| `xfer_always` (new) | recorded into the xfer variant **wherever** it is recorded | see 3.3 |
| `none` (new) | deliberately not in the xfer variant (documentation and the exhaustiveness check only; emits nothing) | nothing |

"Render scope" means a dynamic-rendering instance (`vkCmdBeginRendering*` .. `vkCmdEndRendering*`) or a legacy
render-pass instance (`vkCmdBeginRenderPass*` .. `vkCmdEndRenderPass*`), as declared by the existing
`scope Render open|close` directives, plus the whole of a secondary begun with `RENDER_PASS_CONTINUE`.

### 2.2 The table (every vkCmd* the generator emits today)

| Command(s) | Classes | Why |
|---|---|---|
| `vkCmdPipelineBarrier{,2,2KHR}` | `xfer` | All layout transitions and queue-family transfers happen here. Inside a render scope a barrier cannot change a layout (VUID-vkCmdPipelineBarrier-oldLayout-01181: oldLayout == newLayout inside a render pass instance) and only orders draws that the xfer variant does not have, so inside-scope barriers are left out |
| `vkCmdCopyBuffer{,2,2KHR}`, `vkCmdCopyImage{,2,2KHR}`, `vkCmdCopyBufferToImage{,2,2KHR}`, `vkCmdCopyImageToBuffer{,2,2KHR}` | `xfer` | uploads and copies; spec forbids them inside render scopes, so "outside" is automatic. Exception: a buffer destination with `kFlagHostRead` (readback) is not recorded into the xfer variant (3.3, Objection 3) |
| `vkCmdBlitImage{,2,2KHR}`, `vkCmdResolveImage{,2,2KHR}` | `xfer` | transfer-class; a blit or resolve of render output produces stale output on the non-owner, which is already stale (7.4) |
| `vkCmdClearColorImage`, `vkCmdClearDepthStencilImage` | `xfer` | image clears outside render scopes |
| `vkCmdFillBuffer`, `vkCmdUpdateBuffer` | `xfer` | same readback-destination exception as copies |
| `vkCmdResetQueryPool` | `both` (2a, unchanged) + `xfer` | keeps query availability identical on both devices (7.3). Inert while `both` makes every such command buffer run in full on both; it matters once D5 removes `kCbBoth` from query commands (Objection 2) |
| `vkCmdBeginQuery`, `vkCmdEndQuery`, `vkCmdBeginQueryIndexedEXT`, `vkCmdEndQueryIndexedEXT` | `both` (2a) + `xfer_always` | empty begin/end pairs on the non-owner make its queries available (result values meaningless, never read: D5 reads the device that ran the full recording). Without them a later `vkCmdCopyQueryPoolResults(WAIT)` on the non-owner waits for a query that never becomes available (spec: may be `VK_ERROR_DEVICE_LOST`; research `interframe-dependencies.md` 5.3), and a later `vkCmdBeginQuery` there would begin an available query (VUID-vkCmdBeginQuery-None-00807). Recorded inside a dynamic scope they land outside any scope in the xfer variant, which is valid for begin/end pairs that are both moved |
| `vkCmdWriteTimestamp{,2,2KHR}` | `both` (2a) + `xfer_always` | same availability argument; D5 keeps timestamp command buffers `both` (ARCH D5), so inert until that changes |
| `vkCmdCopyQueryPoolResults` | `both` (2a) + `none` | the non-owner's results are meaningless; with WAIT on a query begun only in the full variant it could hang. D5 decides where it runs |
| `vkCmdBeginRenderPass{,2,2KHR}` | `render` (2a) + `xfer_always` | legacy render passes transition attachment layouts (initialLayout, subpass layouts, finalLayout). The xfer variant replays the render-pass instance **empty** (Objection 1) |
| `vkCmdNextSubpass{,2,2KHR}`, `vkCmdEndRenderPass{,2,2KHR}` | `xfer_always` | complete the empty instance |
| `vkCmdBeginDebugUtilsLabelEXT`, `vkCmdEndDebugUtilsLabelEXT`, `vkCmdInsertDebugUtilsLabelEXT`, `vkCmdDebugMarkerBeginEXT`, `vkCmdDebugMarkerEndEXT`, `vkCmdDebugMarkerInsertEXT` | `xfer_always` | labels may be begun and ended in different command buffers on a queue (VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01912 is queue-scoped for primaries); replaying all of them keeps each queue's label stack identical on both devices, so a validation layer below WDB on A (it is: the recorded loader order is `WDB -> device_select -> validation`) and RGP captures on either device stay consistent. Cost: a command buffer whose only xfer content is labels is submitted (tiny) |
| `vkCmdExecuteCommands` | `secondaries` (2a) + `xfer` | outside a render scope the primary's xfer variant executes the secondaries' xfer variants (5.6); inside a render scope the secondaries are `RENDER_PASS_CONTINUE` and have no xfer variant |
| `vkCmdDraw*`, `vkCmdDrawMesh*`, `vkCmdDispatch*`, `vkCmdClearAttachments` | `render` (2a) | frame work. `vkCmdClearAttachments` is inside-only and conditional-rendering-sensitive: render output |
| `vkCmdBeginRendering{,KHR}` | `render` (2a) | dynamic rendering transitions nothing; its loads, stores and resolves are render output |
| `vkCmdEndRendering{,KHR}`, `vkCmdSetRenderingAttachmentLocations{,KHR}`, `vkCmdSetRenderingInputAttachmentIndices{,KHR}` | `none` | inside dynamic scopes |
| `vkCmdBeginConditionalRenderingEXT`, `vkCmdEndConditionalRenderingEXT` | `none` | conditional rendering discards draws, dispatches and `vkCmdClearAttachments` only; copies inside a conditional scope execute unconditionally, so recording them into the xfer variant without the scope is exact |
| `vkCmdBeginTransformFeedbackEXT`, `vkCmdEndTransformFeedbackEXT`, `vkCmdBindTransformFeedbackBuffersEXT` | `none` | render scope work |
| `vkCmdBind*` (descriptor sets, pipeline, vertex / index buffers), `vkCmdPushConstants{,2,2KHR}`, `vkCmdPushDescriptorSet{,KHR,2,2KHR}`, every `vkCmdSet*` dynamic-state command | `none` | no xfer-class command reads bound or dynamic state (copies, fills, updates, clears, blits, resolves, barriers, queries and labels take everything they need as arguments). Hand-written `vkCmdPushDescriptorSetWithTemplate*` likewise records the full variant only |
| `vkCmdSetEvent{,2,2KHR}`, `vkCmdResetEvent{,2,2KHR}`, `vkCmdWaitEvents{,2,2KHR}` | `both` (2a) + `none` | events stay `both` (ARCH D5): their command buffers run in full on both devices, so their image barriers (`vkCmdWaitEvents*` can transition layouts) are executed everywhere and never need an xfer variant |
| `vkCmdWriteBufferMarker{,2}AMD` | `none` | breadcrumbs for crash dumps; meaningless on the non-owner. A readback destination already makes the command buffer `both` through `afr_note_dst` |

Not in the allowed set today and therefore not classified: acceleration-structure builds and copies, micromaps,
`vkCmdTraceRays*`, `vkCmdExecuteGeneratedCommands*`, `vkCmdCopyMemoryIndirect*`, device-group commands, host image copy.
When one is allowed later, the exhaustiveness check (3.2) forces a decision: acceleration-structure builds and copies
must be `both` + `none` (an AS is consumed by later frames on both devices; building it on one device only is a D8
problem, not an xfer one); ray tracing is `render` + `none`.

### 2.3 Directive lines (replacing the Stage 2a AFR block of `mirror_overrides.txt`)

```
# render work: runs on the frame's owner only
afr render vkCmdDraw* vkCmdDrawMesh* vkCmdDispatch* vkCmdBeginRendering{,KHR} vkCmdBeginRenderPass{,2,2KHR} vkCmdClearAttachments
# results the CPU or the next frame reads from A (queries, events): both devices in every frame
afr both vkCmdBeginQuery* vkCmdEndQuery* vkCmdWriteTimestamp* vkCmdCopyQueryPoolResults vkCmdResetQueryPool
afr both vkCmdSetEvent* vkCmdResetEvent* vkCmdWaitEvents*
afr secondaries vkCmdExecuteCommands
# xfer variant (Stage 2b P3): what the device that skips a frame's render work executes
afr xfer vkCmdPipelineBarrier{,2,2KHR} vkCmdCopyBuffer{,2,2KHR} vkCmdCopyImage{,2,2KHR} vkCmdCopyBufferToImage{,2,2KHR}
afr xfer vkCmdCopyImageToBuffer{,2,2KHR} vkCmdBlitImage{,2,2KHR} vkCmdResolveImage{,2,2KHR}
afr xfer vkCmdClearColorImage vkCmdClearDepthStencilImage vkCmdFillBuffer vkCmdUpdateBuffer vkCmdResetQueryPool vkCmdExecuteCommands
afr xfer_always vkCmdBeginRenderPass{,2,2KHR} vkCmdNextSubpass{,2,2KHR} vkCmdEndRenderPass{,2,2KHR}
afr xfer_always vkCmdBeginQuery vkCmdEndQuery vkCmdBeginQueryIndexedEXT vkCmdEndQueryIndexedEXT vkCmdWriteTimestamp{,2,2KHR}
afr xfer_always vkCmd{Begin,End,Insert}DebugUtilsLabelEXT vkCmdDebugMarker{Begin,End,Insert}EXT
afr none vkCmdBind* vkCmdSet* vkCmdPush* vkCmdBeginConditionalRenderingEXT vkCmdEndConditionalRenderingEXT
afr none vkCmdBeginTransformFeedbackEXT vkCmdEndTransformFeedbackEXT vkCmdEndRendering{,KHR}
afr none vkCmdCopyQueryPoolResults vkCmdWriteBufferMarker{,2}AMD
```

(`vkCmdSet*` also matches the event commands, which is fine: `none` only means "not in the xfer variant".)

---------------------------------------------------------------------------------------------------------------------------

## 3. Codegen (`codegen/mirror.py`, `codegen/mirror_overrides.txt`)

### 3.1 Parsing

`AFR_CLASSES = {"render": "afr::kCbRender", "both": "afr::kCbBoth", "secondaries": None, "xfer": None,
"xfer_always": None, "none": None}`. Update the directive comment block at the top of `mirror_overrides.txt`.

### 3.2 Generator checks (each a `die()` with the directive's file:line)

1. (2a) a glob that matches no generated `vkCmd*` is an error.
2. **Exhaustiveness**: every generated `vkCmd*` (class `cmd`) carries at least one `afr` class. The message lists the
   unclassified commands. This makes every future allow-list addition an explicit xfer decision.
3. `xfer` and `render` on the same command is an error.
4. `xfer_always` together with `render` is allowed only for a `scope Render open` command that has a
   `VkRenderPassBeginInfo*` parameter (the legacy render-pass begins).
5. `xfer` on a command whose vk.xml `renderpass` attribute is `inside` is an error (it could never be recorded).
6. `xfer` on `vkCmdExecuteCommands` requires `secondaries` on it as well.
7. `xfer` / `xfer_always` / `none` together with each other on one command is an error.

### 3.3 Emitted code (in `emit_cmd_or_action`, `is_cmd` only)

Let `X` = the command has `xfer` or `xfer_always`; `always` = it has `xfer_always`; `R` = it is a `scope Render`
opener or closer; `SH` = it has a `shared_host` expression `E`.

Before the device loop (after `scope_literal`), when `X`:

```
    bool wd_xf = xfer_on(wd_st, <always ? "true" : "false">);
```

Inside the loop, A's pass (`wd_d == 0`), at the place where the 2a `afr_note*` calls are emitted (after the unwrap
validated the handles):

- when `X` and not `always`: `if (wd_d == 0) afr_note_xfer(wd_st);`
- when `X` and `SH`: `if (wd_d == 0 && wd_xf && host_read_dst(E)) wd_xf = false;`

B's drop paths, when `X` (each gets one extra statement, `if (wd_xf) xfer_drop(wd_st, 1);`, before its
`break`/`continue`):

- the `b_gate` failure: `if (wd_d == 1 && !b_gate(...)) { if (wd_xf) xfer_drop(wd_st, 1); break; }`
- the unwrap error (`!wd_uc.ok()`) when `wd_d == 1`
- `wd_uc.missing` when `wd_d == 1` (next to `b_dropped_missing`)
- `!wd_fn` (no entry point) when `wd_d == 1`
- **not** the `shared_host` drop: B never writes host-shared memory (invariant 12) in either variant, and A, which then
  runs the full recording (the 2a `kCbBIncomplete` rule), writes it.

After the real call (the last statement of the loop body), when `X`:

```
        if (wd_xf) {
            if (VkCommandBuffer wd_x = xfer_cb(wd_st, wd_d)) wd_fn(wd_x, <args[1:]>);
        }
```

`<args[1:]>` are exactly the argument expressions of the real call minus the first (already unwrapped for device
`wd_d`, arena-backed, still alive). For `vkCmdExecuteCommands` instead:

```
        if (wd_xf) xfer_exec_secondaries(wd_st, wd_d, pCommandBuffers, commandBufferCount);
```

When `R`, at the end of A's pass after the real call: `if (wd_d == 0) xfer_scope(wd_st, wd_scope);` (unconditional:
it is one byte increment / decrement, needed by `afr_note_xfer` in every mode).

Ordering in A's pass is: unwrap, 2a notes, `afr_note_xfer`, readback check, GPU-write checks (unchanged), real call,
xfer call, `xfer_scope`. Because `wd_xf` is evaluated before the loop, a command is judged by the scope state before it
(this matters only for scope openers/closers, which are `xfer_always` or not `xfer` at all).

Commands without `X` and without `R` get **no new code**: draws, binds and state commands cost nothing extra.

### 3.4 runtime.h inline helpers (used by the generated code)

```cpp
// P3: xfer variant state of one device's recording (afr_logic.h XState)
inline bool xfer_on(const CbState* st, bool always) { return st->xrec && (always || st->rdepth == 0); }
inline void afr_note_xfer(CbState* st) { if (st->rdepth == 0) afr_note(st, afr::kCbXfer); }
inline bool host_read_dst(VkBuffer dst) { return dst && (wflags(as_wrapped(dst)) & kFlagHostRead) != 0; }
inline void xfer_drop(CbState* st, uint32_t d) { if (st->xs[d] != afr::kXOff) st->xs[d] = afr::kXBad; }
inline void xfer_scope(CbState* st, const CmdScope& s) {
    if (s.kind != ScopeKind::Render) return;
    if (s.role == ScopeRole::Open) { if (st->rdepth < 255) ++st->rdepth; }
    else if (s.role == ScopeRole::Close) { if (st->rdepth > 0) --st->rdepth; }
}
// Hand-written (cmdbuf.cpp): device d's xfer command buffer for this recording, begun on first use; null when the
// variant is off or bad for d (nothing to record). Counts the command.
VkCommandBuffer xfer_cb(CbState* st, uint32_t d);
// Hand-written (cmdbuf.cpp): vkCmdExecuteCommands into the xfer variant of device d: the secondaries' xfer variants.
void xfer_exec_secondaries(CbState* st, uint32_t d, const VkCommandBuffer* app_cbs, uint32_t n);
```

`tests/unit/mirror_stubs.cpp` gets stubs for `xfer_cb` (returns `test::g_xfer_cb[d]` while `test::g_xfer_ok[d]`,
counts calls) and `xfer_exec_secondaries` (records its arguments).

After regenerating, `codegen/gen.py --check` must pass and the diff of `src/generated/mirror_cmds.cpp` must touch only
the functions of `X` and `R` commands (reviewers check this; it is the codegen half of the F1 proof).

---------------------------------------------------------------------------------------------------------------------------

## 4. Data structures

### 4.1 `afr_logic.h` (pure, unit-tested)

```cpp
inline constexpr uint8_t kCbXfer = 8;  // A recorded at least one `xfer`-class command outside a render scope
                                        // (noted in every mode; D6 uses it to count mixed command buffers)
// xfer variant state of one device's recording (CbState::xs[d])
enum : uint8_t {
    kXOff = 0,    // not recorded for this recording (mirror, exec=both, WDB_AFR_XFER=off, AFR off at begin, RP-continue secondary)
    kXIdle = 1,   // wanted, nothing recorded yet (at end: empty, nothing to replay)
    kXRec = 2,    // begun, recording
    kXReady = 3,  // ended with at least one command: can be submitted
    kXBad = 4,    // wanted but unusable (allocation, begin or end failed; a command was dropped on that device; a secondary without a usable variant)
};
inline const char* xstate_name(uint8_t s);  // "off" "idle" "rec" "ready" "bad"
inline uint8_t xstate_at_begin(bool want, bool device_recording) { return !want ? kXOff : device_recording ? kXIdle : kXBad; }
inline uint8_t xstate_at_end(uint8_t s, bool end_ok) { return s == kXRec ? (end_ok ? kXReady : kXBad) : s; }

enum class Variant : uint8_t { None, Full, Xfer };
inline const char* to_string(Variant v);  // "none" "full" "xfer"

// What device d executes for an application command buffer with CbState::afr flags f under route r.
// b_ok: B can run the full recording (2a meaning). d_exec: device d executes work in this submit (d == 0, or the submit
// has a B half and B executes). xs: device d's xfer state.
inline Variant cb_variant(Route r, uint32_t d, uint8_t f, bool b_ok, bool d_exec, uint8_t xs) {
    if (cb_runs_on(r, d, f, b_ok)) return Variant::Full;
    if (r == Route::Mirror || !d_exec) return Variant::None;
    if ((f & kCbRender) == 0 || (f & kCbBoth) != 0) return Variant::None;  // not frame work: only B-cannot cases reach here
    if (xs == kXReady) return Variant::Xfer;
    if (xs == kXBad) return (d == 0 || (b_ok && (f & kCbBIncomplete) == 0)) ? Variant::Full : Variant::None;
    return Variant::None;  // kXOff (not recorded: Stage 2a behaviour) or kXIdle (nothing to replay)
}
```

`cb_runs_on` is unchanged and still used (by `cb_variant` and by anything else that asks "full on d?").

### 4.2 `CbState` (runtime.h; read by generated code), appended after `afr`

```cpp
    uint8_t xrec;     // P3: record the xfer variant in this recording (decided at begin)
    uint8_t rdepth;   // render scopes open in A's recording (every mode; RP-continue secondaries start at 1)
    uint8_t xs[2];    // afr::kX* per device
```

### 4.3 `CbEntry` (state.h; hand-written only), appended

```cpp
    VkCommandBuffer xcb[2];        // xfer variant per device, allocated lazily from the same pool; null until then
    uint32_t xcmds[2];             // commands recorded into xcb[d] in this recording
    uint8_t xopen;                 // bit d: xcb[d] is in the recording state (begun, not ended)
    VkCommandBufferUsageFlags xflags;  // the application's begin flags (RENDER_PASS_CONTINUE never set here)
    VkBool32 x_occl;               // secondaries: inheritance occlusionQueryEnable / queryFlags / pipelineStatistics
    VkQueryControlFlags x_qflags;
    VkQueryPipelineStatisticFlags x_pstats;
```

Owner: the `CbEntry` (slab, `cb_slab()`); `xcb[*]` are owned by the application's command pool (they are allocated
from `pool->real[d]`) and freed with the application's command buffer or its pool.

### 4.4 `afr::Options` and `afr::Stats` (afr.h)

```cpp
    // Options
    bool xfer = true;           // WDB_AFR_XFER (on|off)
    bool xfer_record = false;   // WDB_TEST_AFR_XFER_RECORD: record the xfer variants whenever md.afr exists (cost measurement)

    // Stats, appended
    std::atomic<uint64_t> xfer_cbs{0};        // device recordings that ended kXReady
    std::atomic<uint64_t> xfer_empty{0};      // device recordings with the variant wanted that ended kXIdle
    std::atomic<uint64_t> xfer_bad{0};        // device recordings that ended kXBad
    std::atomic<uint64_t> xfer_cmds{0};       // commands recorded into xfer variants (both devices)
    std::atomic<int64_t>  xfer_live{0};       // xfer command buffers currently allocated (both devices)
    std::atomic<uint64_t> a_cbs_xfer{0};      // xfer variants put into A's batches (owner routes)
    std::atomic<uint64_t> b_cbs_xfer{0};      // ... into B's
    std::atomic<uint64_t> cbs_xfer_full{0};   // non-owner ran the full recording because its xfer variant was bad
    std::atomic<uint64_t> cbs_xfer_lost{0};   // non-owner ran nothing although it needed its (bad) xfer variant
    std::atomic<uint32_t> xfer_fail_logged{0};// AFR_XFER_FAIL lines logged (cap 8 per process)
```

New function in `afr.cpp` (declared in afr.h, E1 section):

```cpp
// P3: whether a command buffer begun now on this device records the xfer variant. md.afr && (opt.xfer_record ||
// (opt.xfer && opt.exec == Exec::Owner && on())).
bool xfer_record_now(const MDev& md);
```

---------------------------------------------------------------------------------------------------------------------------

## 5. Record-time protocol (`cmdbuf.cpp`)

All of this runs under the application's external synchronisation of the command buffer **and of its pool** (the spec
requires pool sync for every `vkCmd*`, begin, end and reset), which is what makes the lazy allocation from the
application's pool legal and race-free. No new locks.

### 5.1 `reset_cb_state(e)` (begin, reset, pool reset)

Adds: `xrec = 0; rdepth = 0; xs[0] = xs[1] = kXOff; xcmds[0] = xcmds[1] = 0; xopen = 0`. The handles `xcb[*]` are
kept (they are reset by the driver together with the application's: pool reset, or the implicit reset at our next
begin, or `vkResetCommandBuffer` below). `xopen = 0` is correct for pool reset and command-buffer reset (both return a
recording command buffer to the initial state) and for begin (the application may only begin a command buffer that is
not recording, and ours were ended or reset with it).

### 5.2 `hw_vkBeginCommandBuffer`

After A's begin succeeded and B's begin was attempted (existing code), with `continue_ = secondary &&
(info->flags & RENDER_PASS_CONTINUE_BIT)`:

```
e->rdepth = continue_ ? 1 : 0
want      = !continue_ && afr::xfer_record_now(*md)
e->xrec   = want
e->xs[0]  = xstate_at_begin(want, true)
e->xs[1]  = xstate_at_begin(want, e->b_active && e->cb[1])      // B not begun (missing inheritance, no B pool, B out of use): bad
e->xflags = info->flags & ~RENDER_PASS_CONTINUE_BIT
secondary: x_occl / x_qflags / x_pstats from info->pInheritanceInfo (zero when null)
if (!want): free_xfer(e)    // reclaim an xfer CB left from a recording made while AFR was on (5.8)
```

Nothing is allocated or begun here: the variant is begun by the first command that needs it (5.3). A command buffer
whose recording has no xfer-class command never touches its xfer command buffers.

### 5.3 `xfer_cb(st, d)` (lazy allocate + begin)

```
e = static_cast<CbEntry*>(st); md = MDev of e->dev
switch e->xs[d]:
  kXRec:            ++e->xcmds[d]; return e->xcb[d]
  kXOff, kXBad, kXReady (impossible while recording; treat as bad):  return null
  kXIdle:           fall through
if d == 1 and (!e->b_active || !md->b_usable()): xs[1] = kXBad; return null      // the gate already passed; belt and braces
if !e->xcb[d]:
    ai = {pool = handle_from<VkCommandPool>(e->pool->real[d]), level = e->level, count = 1}
    if d == 1 and !(e->pool->mask & kMaskB): fail(step=alloc, VK_ERROR_UNKNOWN)
    r = (d ? dtab(md,1) : md->tab[0])->AllocateCommandBuffers(md->dev[d], &ai, &e->xcb[d])   // B: inside the caller's BSanctioned scope
    if r < 0: fail(step=alloc, r)
    d == 0: r = md->data->set_loader_data ? md->data->set_loader_data(md->dev[0], e->xcb[0]) : VK_ERROR_INITIALIZATION_FAILED
            if r < 0: FreeCommandBuffers(A, pool, 1, &xcb[0]); xcb[0] = null; fail(step=loader_data, r)
    d == 1: prepare_icd_dispatchable(e->xcb[1])
    stats.xfer_live += 1
bi = {flags = e->xflags}; secondary: inh = {sType, renderPass 0, subpass 0, framebuffer 0, occlusionQueryEnable = x_occl,
                                             queryFlags = x_qflags, pipelineStatistics = x_pstats}; bi.pInheritanceInfo = &inh
r = (d ? dtab(md,1) : md->tab[0])->BeginCommandBuffer(e->xcb[d], &bi)
if r < 0: fail(step=begin, r)
e->xopen |= 1 << d; e->xs[d] = kXRec; ++e->xcmds[d]; return e->xcb[d]

fail(step, r): e->xs[d] = kXBad; log AFR_XFER_FAIL (9.2, capped); return null
```

The begin is legal whenever the application's own begin of this recording was legal: `xcb[d]` lives in the same pool,
so it was reset by every pool reset the application made; when the pool has `RESET_COMMAND_BUFFER_BIT` the implicit
reset of an executable `xcb[d]` is allowed; and `xcb[d]` cannot be pending, because it is only ever submitted in place
of the application's command buffer, whose completion the application must have waited for before re-recording it.

A null `set_loader_data` cannot normally reach here: the handover already turns AFR off (`Internal`) for a device
without it (AFR.md addendum 4). Under `WDB_TEST_AFR_XFER_RECORD` it can, and is then just `xfer_bad`.

### 5.4 Recording a command

Covered by the generated code (3.3): the command goes into `xcb[d]` right after the full recording on device d, with
the same unwrapped arguments. A B-side drop of an xfer-class command makes `xs[1] = kXBad` (`xfer_drop`); the B full
recording's `kCbBIncomplete` bookkeeping is untouched and independent. An A-side drop (an unwrap error on A) also drops
the command from A's full recording; the xfer variant stays as faithful as the full one, so it is not marked.

### 5.5 Readback destinations

A transfer into a buffer with `kFlagHostRead` is not recorded into either device's xfer variant (`host_read_dst`).
Today the same command already makes the command buffer `kCbBoth` (`afr_note_dst`), so the rule is inert; it exists so
that once D5 routes such command buffers to their owner only and copies B's bytes into A's mapping, A's xfer variant
does not write stale bytes into the very mapping the application reads.

### 5.6 `xfer_exec_secondaries(st, d, app_cbs, n)`

```
k = 0; arr = arena array of n
for each app secondary s_app in app_cbs:
    s = cb_state(s_app) as CbEntry
    if !s:                                 xfer_drop(st, d); return
    switch s->xs[d]:
      kXReady:  arr[k++] = s->xcb[d]
      kXIdle:   skip                       // nothing to replay
      kXOff:    if s was begun with RENDER_PASS_CONTINUE: skip (cannot happen outside a scope); else xfer_drop(st, d); return
      kXRec, kXBad:  xfer_drop(st, d); return
if k == 0: return                          // do not begin the primary's variant for nothing
x = xfer_cb(st, d); if !x: return
(d ? dtab(md,1) : md->tab[0])->CmdExecuteCommands(x, k, arr)
```

A secondary that is `kXOff` without `RENDER_PASS_CONTINUE` was recorded while the variant was not wanted (AFR off, or
the knob): the primary's variant is then incomplete, hence bad (and its owner-route submit falls back per `cb_variant`).

`afr_note_secondaries` (2a) already ORs `kCbXfer` along with the other flags.

### 5.7 `hw_vkEndCommandBuffer`

After A's end and B's end (existing code), for d in {0, 1}:

```
if e->xopen & (1 << d):
    if d == 1 and !md->b_usable():  e->xs[1] = kXBad            // invariant 22: no B call; it stays recording and goes with B's pool
    else: r = End(e->xcb[d]); e->xopen &= ~(1 << d); e->xs[d] = xstate_at_end(e->xs[d], r >= 0); if r < 0 log AFR_XFER_FAIL step=end
if e->xrec:
    stats.xfer_cbs   += (xs[d] == kXReady); stats.xfer_empty += (xs[d] == kXIdle); stats.xfer_bad += (xs[d] == kXBad)
    stats.xfer_cmds  += xcmds[d]
if e->xrec: log at DEBUG  AFR_XFER_CB cb=0x<app handle> level=<p|s> a=<state>:<cmds> b=<state>:<cmds> afr=0x<flags hex>
```

End failures of the xfer variant never change the `VkResult` returned to the application: its command buffer is fine,
and `cb_variant` routes around a bad variant. (Invariant 7 is about the application's objects; the xfer command buffer is
a layer object, F8.)

### 5.8 `hw_vkResetCommandBuffer`, `hw_vkFreeCommandBuffers`, pool reset and destroy

- **Reset**: after the existing resets, `xcb[0]` (if allocated) is reset on A with the same flags; `xcb[1]` on B only
  when `md->b_usable()` (invariant 22). Results are logged at DEBUG and not returned (the application's reset is legal,
  so ours is too; a failure only means the next lazy begin resets it implicitly).
- **Free**: the entries' `xcb[0]` are freed in one `FreeCommandBuffers` on A (`pool->real[0]`); `xcb[1]` in one call on
  B under the same condition as the existing B free (`(pool->mask & kMaskB) && md->b_usable()`); otherwise B's go with
  B's pool (invariant 22). `xfer_live` decreases by the handles counted.
- `free_xfer(e)` (used by begin when the variant is not wanted, 5.2): the same per-entry free, then `xcb[*] = null`.
- **Pool reset**: nothing beyond `reset_cb_state` (the driver resets ours with the pool).
- **Pool destroy** (`drop_pool_cbs`): nothing new on Vulkan (the driver frees ours with the pool; B's pool destroy is
  already deferred after a degrade); `xfer_live` decreases by the entries' allocated handles.
- **Device destroy**: the application destroys its pools (or `vkDestroyDevice` frees them); nothing new.

### 5.9 When AFR changes state, and command buffers submitted many times

- AFR never turns on after `device_created` (F7). A recording begun while AFR is off has `xrec = 0` and is never
  submitted on an owner route (route is `Mirror` while off).
- A recording begun while AFR is on keeps recording its variant until its end even if AFR turns off meanwhile
  (harmless; routes are `Mirror` from then on, so the variant is never selected). Its next begin frees the variant
  (5.2).
- A recording made before the first swapchain exists (route `Mirror`) still records its variant, so a command buffer
  recorded once at start-up and submitted every frame (vkcube pattern) has it when frames start.
- A command buffer recorded once and submitted in many frames keeps both variants executable; each submit picks per
  route. The two variants of one device are different `VkCommandBuffer`s, so the full one pending from frame N and the
  xfer one submitted in frame N+1 never conflict. `SIMULTANEOUS_USE` and `ONE_TIME_SUBMIT` are copied into `xflags`, so
  both variants have the application's semantics.

---------------------------------------------------------------------------------------------------------------------------

## 6. Submit selection (`sync.cpp`)

### 6.1 `b_cb_for` becomes `cb_for`

```cpp
// Device d's command buffer for an application command buffer under `route`, or null (left out of d's batch).
VkCommandBuffer cb_for(const MDev& md, afr::Route route, bool b_half, uint32_t d, VkCommandBuffer a, BuildStats* bs) {
    if (d == 0 && route == afr::Route::Mirror) return a;            // no lookup: mirror mode (F1)
    const CbEntry* st = static_cast<const CbEntry*>(cb_state(a));
    const bool b_ok = b_half && md.b_executes() && st && st->b_active && st->cb[1];
    const bool d_exec = d == 0 || (b_half && md.b_executes());
    const uint8_t f = st ? st->afr : 0;
    const uint8_t xs = st ? st->xs[d] : afr::kXOff;
    const afr::Variant v = afr::cb_variant(route, d, f, b_ok, d_exec, xs);
    if (route != afr::Route::Mirror) {
        ++(v == afr::Variant::Full ? bs->afr_exec : bs->afr_skipped);   // 2a meaning kept: "skipped" = not run in full
        if (v == afr::Variant::Xfer) ++bs->afr_xfer;
        const bool frame_work = (f & afr::kCbRender) && !(f & afr::kCbBoth);
        if (frame_work && xs == afr::kXBad && !afr::cb_runs_on(route, d, f, b_ok)) ++(v == afr::Variant::Full ? bs->xfer_full : bs->xfer_lost);
        ... the 2a cbs_both / cbs_b_incomplete counting, unchanged ...
    }
    if (d == 0) return v == afr::Variant::Full ? a : v == afr::Variant::Xfer ? st->xcb[0] : VK_NULL_HANDLE;
    if (v == afr::Variant::None) { if (!b_ok) ++bs->cbs_dropped; return VK_NULL_HANDLE; }
    ++bs->cbs_sent;
    return v == afr::Variant::Full ? st->cb[1] : st->xcb[1];
}
```

`BuildStats` gains `afr_xfer`, `xfer_full`, `xfer_lost`. `submit_impl` adds them, under `route != Mirror`, to
`a_cbs_xfer` / `b_cbs_xfer`, `cbs_xfer_full`, `cbs_xfer_lost`. Both `build_submit1` and `build_submit2` call `cb_for`
where they call `b_cb_for` today; `build_submit2` keeps copying the application's `VkCommandBufferSubmitInfo` (deviceMask,
pNext) and only swaps the handle. No allocation is added (F9): the arrays are the same size, one handle per application
command buffer.

Notes:

- `cbs_dropped` keeps its 2a meaning ("B could not have run it"). An xfer variant sent to B counts in `cbs_sent`, so on
  owner routes `MIRROR_STATS b_submits_sync_only` is lower than in Stage 2a (a B batch that carries an xfer variant is
  not sync-only). Under `Route::Mirror` nothing changes.
- `d == 0` with an owner route and `v == Full` because A's variant is bad: A renders too (both devices run the render
  work), which is correct and counted in `cbs_xfer_full`.
- A route hook point for other packages: right after `cb_variant`, call
  `afr::on_cb_routed(md, d, st, v)` (afr.h; P3 defines it as an empty inline; D5 and D8 fill it in, see section 13).

### 6.2 Route table, extended (owner routes, frame work = `kCbRender` without `kCbBoth`)

| f | B can run full (b_ok, not incomplete) | owner | A gets | B gets |
|---|---|---|---|---|
| frame work | yes | A | Full | Xfer if B ready; Full if B bad and b_ok; else None |
| frame work | yes | B | Xfer if A ready; Full if A bad; else None | Full |
| frame work | no | B | Full (2a `cbs_b_incomplete`) | Xfer if B ready, else None |
| frame work | no | A | Full | Xfer if B ready, else None |
| not frame work, or `kCbBoth` | - | any | Full | Full if b_ok, else None (2a) |
| any | - | Route::Mirror | Full | Full if b_ok, else None (2a, F1) |

"ready" = `kXReady`; `kXIdle` and `kXOff` give None.

---------------------------------------------------------------------------------------------------------------------------

## 7. Correctness: the device that skipped the frame is valid for the next frame it owns

Setting: an owner route, application command buffer `C` with frame work; device O runs `C` in full, device N runs
`xfer(C)` (or nothing when `xfer(C)` is idle, which means `C` has no xfer-class command). Both devices get the same
batches, the same semaphores and fences, in the same order (F3), so `xfer(C)` executes on N at exactly the position
`C` executes on O.

### 7.1 Image layouts

The layout of an image subresource changes only through: (a) image barriers in `vkCmdPipelineBarrier*` outside render
scopes; (b) image barriers in `vkCmdWaitEvents*`; (c) legacy render-pass instances (attachment initialLayout ->
subpass layouts -> finalLayout); (d) presentation and acquire (A only; B's proxies are handled by the handover, which
restores `PRESENT_SRC_KHR`). Barriers inside render scopes cannot change layouts (VUID 01181) and dynamic rendering
performs no transitions. (a) is in `xfer(C)` with identical arguments; (b) makes `C` `kCbBoth`, so N runs `C` in full;
(c) is replayed by the empty render-pass instance in `xfer(C)`, which performs exactly the same transitions because it
uses the same render pass, framebuffer and begin info. Hence, by induction over submits, every subresource has the same
layout on both devices after every submit, as long as no variant was bad-and-lost (`cbs_xfer_lost = 0`).

A's swapchain images in a B-owned frame: `xfer(C)` on A performs the application's transitions (for example UNDEFINED
-> COLOR_ATTACHMENT -> PRESENT_SRC); the handover copy-in then waits for the application's present semaphores (so it is
ordered after `xfer(C)` on A) and goes UNDEFINED -> TRANSFER_DST -> PRESENT_SRC: the image ends in PRESENT_SRC as the
application expects. B's proxies in an A-owned frame: `xfer(C)` on B performs the same transitions on the proxy, so the
next B-owned frame's barriers name the layout the proxy is in.

`VK_KHR_unified_image_layouts` no longer matters for layout correctness (every barrier is replayed either way); whether
to hide it is purely a D6 observability question (AFR.md addendum 6 vs. the vkd3d research): P3 takes no position.

### 7.2 Queue-family ownership

Release and acquire barriers are barriers: both halves run on both devices (each in a full command buffer or in an xfer
variant). An acquire in a non-render command buffer (runs in full on both) after a release in a render command buffer
is valid on N only because of P3; in Stage 2a it was not.

### 7.3 Query state

Resets, begins, ends and timestamps are replayed, so every query's availability is the same on both devices after every
submit: unavailable after a reset, available after an end or a timestamp. Result **values** on N are meaningless
(empty begin/end pairs, timestamps of an idle device) and must never be read: D5 reads the device that ran `C` in full
(`on_cb_routed`). Known gaps (risks): queries begun inside a render-pass-continue secondary are not replayed; a query
used inside a multiview dynamic-rendering instance covers N consecutive queries there but one when replayed outside the
scope. Both only matter once D5 removes `kCbBoth` from queries.

### 7.4 Buffer and image contents

Every xfer-class writer is a deterministic function of its arguments and its source contents: copies, blits (same
filter, same hardware), resolves, fills, `vkCmdUpdateBuffer` (inline data captured at record time), clears (inline
values). Hence: a destination written in `xfer(C)` from sources that are current on N is current on N afterwards
(bit-exact between identical cards; the D8 audit checks this). CPU-written upload memory is current on both devices at
every submit (shadow write-back, `mem_pre_submit`), so uploads, and chains of copies starting from uploads, reach N.
The ordering among transfers on N equals that on O because every barrier outside render scopes is replayed; dropping
draws only removes producers, it never reorders the transfers that remain.

**Stale by design on N after `xfer(C)`** (the D6 / D8 input; P3 never claims these current):

| Written by | On N |
|---|---|
| draws, dispatches, mesh tasks, transform feedback, `vkCmdClearAttachments` | not executed: previous contents |
| dynamic-rendering attachment loads / stores / resolves | not executed: previous contents |
| legacy render-pass attachments | the empty instance runs loadOp and storeOp: `CLEAR` -> cleared value, `LOAD`+`STORE` -> previous contents, `DONT_CARE` -> undefined; resolve attachments get a resolve of those contents. Never the rendered result |
| xfer-class writes whose source is stale on N (copy of a render target into a history texture, a resolve of a rendered MSAA image) | stale (propagated) |
| `vkCmdCopyQueryPoolResults`, buffer markers | not executed: previous contents |
| transfers into readback (`kFlagHostRead`) buffers | not executed (5.5); today irrelevant because such command buffers run in full on both |
| writes through buffer device addresses | not executed (and invisible to the layer, as before) |

Draw-indirect argument buffers, counters and similar GPU-produced inputs written by dispatches are therefore stale on N;
that is exactly the D8 "current on device" problem, not something the xfer variant hides.

### 7.5 Valid usage of the xfer variant itself

- Same pool -> same queue family -> valid on the submitting queue; same usage flags; secondaries carry the
  application's query inheritance, so an xfer primary with an active (replayed) occlusion query may execute them.
- Contents are a subset of the full recording (plus nothing new), so every handle it references is one the full
  recording references: whenever `xfer(C)` would be invalidated by a destroy, `C` is too, and the application may not
  submit it.
- Labels stay balanced per queue (all are replayed). Queries begun and ended in one command buffer stay paired.
- An empty legacy render-pass instance (no commands between begin and end, `contents` possibly
  `SECONDARY_COMMAND_BUFFERS`) is valid.
- Proof on A: the Khronos validation layer sits **below** WDB in the loader order recorded by the mirror bench
  (`WDB -> device_select -> validation`), so it sees A's real command buffers, xfer variants included, and their
  submits. Its layout tracking across submits is the oracle for 7.1 on A (bench 5.8); B uses the same generated code
  with B's handles.

---------------------------------------------------------------------------------------------------------------------------

## 8. Cost, and how the statistics show it

| Where | Cost | Shown by |
|---|---|---|
| record, non-xfer commands (draws, binds, state) | none (no code emitted) | - |
| record, render-scope open / close | one byte increment / decrement | - |
| record, xfer-class command | one byte test; per device one more driver call with the already-unwrapped arguments (no second unwrap); first one per recording: begin (plus allocation once per application command buffer) | `xfer_cmds` (divide by `frames`); CPU time: D6's per-frame record time with `WDB_AFR_XFER=on` vs `off` |
| end | up to two `vkEndCommandBuffer` | - |
| submit | one more byte read per command buffer; no allocation | `a_cbs_xfer`, `b_cbs_xfer` |
| memory | one extra `VkCommandBuffer` per device per application command buffer that ever recorded an xfer-class command while AFR was on; RADV backs each with its own command-stream buffer (order of tens of KiB of GTT per used command buffer: to be measured) | `xfer_live` (gauge) and the HUD / fdinfo GTT figures with the knob on vs off |
| GPU, non-owner | the replayed barriers (on RADV some layout transitions decompress DCC / HTILE: real work), uploads and copies, empty legacy render passes (their clears and stores) | only two cards show it (section 11.6) |

For vkd3d-proton the dominant term is barriers: every D3D12 ResourceBarrier becomes a `vkCmdPipelineBarrier2` outside
render scopes, so the extra record cost is about two driver barrier calls per D3D12 barrier. `WDB_TEST_AFR_XFER_RECORD`
(9.1) measures exactly this on Darktide on one card, where AFR itself is off (`record_only`).

---------------------------------------------------------------------------------------------------------------------------

## 9. Knobs, log lines, statistics

### 9.1 Knobs (add to the known-knob table in `src/common/config.cpp` and to AFR.md section 3)

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_XFER` | `on` | `on` \| `off`. afr: with `exec=owner`, the device that does not render a frame runs its xfer variant of the frame's command buffers (barriers, transfers, legacy render passes emptied, query state, labels). `off` is Stage 2a (the non-owner runs nothing of them) |
| `WDB_TEST_AFR_XFER_RECORD` | `0` | testing (boolean): record the xfer variants whenever `WDB_MODE=afr`, also with AFR off or `exec=both` (they are never submitted unless an owner route selects them); measures the record cost on a game whose B is `record_only` |

Malformed values: one WARN, default kept (`knob_bool` and the 2a pattern). Parsed in `parse_options` only under
`WDB_MODE=afr`.

### 9.2 Log lines

- `AFR_INIT ...` (2a fields unchanged) gains, appended: ` xfer=<on|off|record>` (`record` when
  `WDB_TEST_AFR_XFER_RECORD=1`).
- `AFR_XFER_FAIL dev=D<n> side=<a|b> step=<alloc|loader_data|begin|end|secondary> result=<VkResult name> cb=0x<app
  handle hex>` WARN; at most 8 per process (`xfer_fail_logged`), every failure counted in `xfer_bad`. (`step=secondary`
  is logged by `xfer_exec_secondaries` when it marks the primary bad.)
- `AFR_XFER_CB cb=0x<hex> level=<p|s> a=<off|idle|ready|bad>:<cmds> b=<...>:<cmds> afr=0x<flags>` DEBUG, at every end of a
  recording with `xrec` (the bench runs at `WDB_LOG_LEVEL=debug`; games do not).

### 9.3 `AFR_STATS`

Appended after the Stage 2a fields (parsers read fields by name; other Stage 2b packages append after these in
integration order):

```
 xfer=<on|off|record> xfer_cbs=<n> xfer_empty=<n> xfer_bad=<n> xfer_cmds=<n> xfer_live=<n> a_cbs_xfer=<n> b_cbs_xfer=<n>
 cbs_xfer_full=<n> cbs_xfer_lost=<n>
```

`a_cbs_skipped` / `b_cbs_skipped` keep their 2a meaning (not run in full), so 2a bench assertions stay valid; the xfer
counters are subsets of them. `MIRROR_STATS` has no new field.

---------------------------------------------------------------------------------------------------------------------------

## 10. Invariants

New (numbered X1-X7 here; the integrator renumbers into the F series):

- **X1 Content.** `xfer(C)` on device d contains, in the application's order and with the arguments of d's full
  recording, exactly the `xfer` commands recorded while A was outside a render scope plus every `xfer_always` command,
  minus transfers into `kFlagHostRead` buffers and minus commands dropped on d (which make it `kXBad`).
- **X2 State equivalence.** While `cbs_xfer_lost = 0`, after every submit both devices agree on every image
  subresource's layout, every queue-family ownership and every query's availability.
- **X3 Invisible.** Xfer command buffers are never returned to the application, never keys of `cb_map()`, never
  wrapped (F8).
- **X4 Selection.** An xfer variant is submitted only on an owner route, only for frame work, only to a device that does
  not run the full recording, only from `kXReady`.
- **X5 No silent loss.** For every submitted application command buffer with frame work under an owner route, each
  device runs its full recording, its xfer variant, or (when its variant is empty, off, or bad and the full recording
  impossible) nothing; the last case with a bad variant is counted in `cbs_xfer_lost`.
- **X6 Lifetime.** Xfer command buffers are allocated from the application's pool and die with the application's command
  buffer or its pool; on B they are never freed, reset or ended after B went out of use (invariant 22), so
  `b_calls_after_degrade` stays 0.
- **X7 Off is off.** With mirror mode, `exec=both`, AFR off at begin, or `WDB_AFR_XFER=off` (and
  `WDB_TEST_AFR_XFER_RECORD` unset), no xfer command buffer is allocated and `xfer_live = 0`.

Amended: **F2** becomes "Under an owner route a render command buffer runs in full on exactly one device, unless
`kCbBoth`, or the non-owner's xfer variant is bad and that device can run it in full (`cbs_xfer_full`)".

**F1 / F14 proof (byte-for-byte Stage 2a outside exec=owner):**

1. Pure: `test_afr_logic` checks, for every input, `cb_variant(Mirror, ...)` is Full exactly when 2a's
   `cb_runs_on(Mirror, ...)` was true and never Xfer.
2. Record: under mirror mode `md.afr` is null and under `exec=both` `xfer_record_now` is false, so `xrec = 0`; the only
   added work is the `rdepth` byte and the `kCbXfer` bit, neither of which any output reads in those modes (`kCbXfer` is
   ignored by `cb_runs_on`).
3. Submit: `cb_for(Mirror, d = 0)` returns before any lookup, exactly as `b_cb_for`; for `d = 1` `cb_variant` reduces to
   `cb_runs_on`.
4. Logs: no new line in mirror mode; under `exec=both` only appended zero fields on `AFR_STATS` and `xfer=on` on
   `AFR_INIT`.
5. Bench: `test-mirror-lavapipe.sh` all steps green unchanged; `test-afr-lavapipe.sh` 4.1 (exec=both runs the whole
   mirror smoke list) gains `xfer_live=0 xfer_cbs=0 a_cbs_xfer=0 b_cbs_xfer=0`; 5.7 (`WDB_AFR_XFER=off`) reproduces the
   Stage 2a failure of `afr_mixed`.
6. Codegen diff confined to `X` / `R` commands (3.3).

---------------------------------------------------------------------------------------------------------------------------

## 11. Tests

### 11.1 Unit (`tests/unit/test_afr_logic.cpp`)

- `cb_variant` exhaustive over Route x d x f (0..15) x b_ok x d_exec x xs: (i) Mirror never Xfer and equals 2a; (ii) for
  frame work under owner routes with d_exec true for both, at least one device gets Full, and at most one gets Full
  unless a variant is bad; (iii) Xfer only with `kXReady` and only when `cb_runs_on` is false; (iv) `kXOff` and
  `kXIdle` reproduce 2a (None); (v) non-frame-work never Xfer.
- `xstate_at_begin` / `xstate_at_end` tables; `xstate_name`, `to_string(Variant)`.

### 11.2 Generated code (`tests/unit/test_mirror_unwrap.cpp`, stubs in `mirror_stubs.cpp`)

With the fake dispatch tables recording the first argument of each call:

1. `xrec = 0`: `mirror_vkCmdCopyBuffer` calls `xfer_cb` zero times and the tables see only the full command buffers
   (F1 at the generated level); `kCbXfer` is still noted.
2. `xrec = 1`: `vkCmdCopyBuffer`, `vkCmdPipelineBarrier2` outside a scope -> one extra call per device on the stub xfer
   handles; `vkCmdDraw`, `vkCmdBindPipeline`, `vkCmdSetViewport` -> none.
3. Barrier after `vkCmdBeginRendering` (rdepth 1) -> no xfer call, no `kCbXfer`; after `vkCmdEndRendering` -> xfer call.
4. `vkCmdBeginRenderPass` / `vkCmdNextSubpass` / `vkCmdEndRenderPass` and a label inside a scope -> xfer calls.
5. A copy into a buffer with `kFlagHostRead` -> no xfer call on either device (and `kCbBoth`, as 2a).
6. B drops (b_active false, missing on B, no entry point, B out of use) of an xfer-class command -> `xs[1] == kXBad`,
   `xs[0]` unchanged; a B drop of a draw -> `xs[1]` unchanged; the shared-host drop -> `xs[1]` unchanged.
7. `vkCmdExecuteCommands` outside a scope -> `xfer_exec_secondaries` called with the application's handles for each d;
   inside a scope -> not called.
8. Secondary begun with `RENDER_PASS_CONTINUE` is modelled by `rdepth = 1`: its barriers note no `kCbXfer`.

### 11.3 Codegen self-tests (`codegen/` test or `gen.py --check` fixtures)

An overrides file with an unclassified command, `xfer` + `render`, `xfer` on an inside-only command, `xfer` on
`vkCmdExecuteCommands` without `secondaries`: each must fail with the documented message.

### 11.4 New `wdb_smoke` scenarios (`tools/wdb_smoke/sc_afr.cpp`, windowed, no device addresses, AFR.md addendum 3)

All print `AFR_EXPECT scenario=<n> frame=<k> px0=<hex> pxc=<hex>` per frame (uniform swapchain colour, so `px0 == pxc`)
and fail themselves on any self-check mismatch. One swapchain, one present per frame, fence wait per frame (depth 1).
Colour helper: `K(j)` = a distinct opaque colour per upload index j (reuse `afr_clear_rgb`).

- **`afr_mixed`** (the D4 bug). Resources: a 1x1 image `T` in the swapchain's format (`TRANSFER_SRC|TRANSFER_DST`),
  an upload-class staging buffer, a 4x4 scratch colour image, a readback buffer. Frame k, one command buffer:
  if `k % 3 == 0` (upload frame j = k/3): the CPU writes `K(j)` into the staging buffer before recording; barrier `T`
  (TRANSFER_SRC or UNDEFINED at k = 0) -> TRANSFER_DST, `vkCmdCopyBufferToImage(staging -> T)`, barrier -> TRANSFER_SRC.
  Then `vkCmdBeginRendering` / `vkCmdEndRendering` on the scratch image (clear only: this makes the command buffer render
  work without a pipeline). Then barrier swapchain image UNDEFINED -> TRANSFER_DST, `vkCmdBlitImage(T 1x1 -> whole
  swapchain image, NEAREST)`, barrier -> PRESENT_SRC. Expected colour of frame k = `K(floor(k/3))`. A-side self-check:
  after frame k's fence, a **separate** command buffer (no render work, so it runs in full on both devices and the
  readback is answered from A) copies `T` into the readback buffer; it must equal `K(floor(k/3))`. With pattern `ab`
  uploads alternate between A-owned (k = 0, 6, 12, ...) and B-owned (3, 9, 15, ...) frames, so B's pixels prove A-frame
  uploads reached B (B's xfer) and A's readback proves B-frame uploads reached A (A's xfer). Under Stage 2a
  (`WDB_AFR_XFER=off`) it fails: frame 1's B pixels are not `K(0)`, and frame 3's A readback is not `K(1)`.
- **`afr_layout`** (layout chain, dynamic rendering). `T` is 16x16 (`TRANSFER_SRC|TRANSFER_DST|SAMPLED|COLOR_ATTACHMENT`,
  OPTIMAL, so RADV compresses it). The layout `T` is left in after frame k is `L(k) = [SHADER_READ_ONLY, GENERAL,
  COLOR_ATTACHMENT, TRANSFER_DST][k % 4]`. Frame k: barrier `L(k-1)` (UNDEFINED at k = 0) -> TRANSFER_DST; if `k % 3 ==
  0`, `vkCmdClearColorImage(T, K(k/3))`; barrier -> TRANSFER_SRC; dummy dynamic rendering on the scratch image; blit T ->
  swapchain image as above; barrier T TRANSFER_SRC -> `L(k)`. Every barrier names the true old layout, so a device that
  missed a frame's barriers is in the wrong layout. Content check as `afr_mixed` (B pixels, A readback in a separate
  command buffer that transitions `L(k)` -> TRANSFER_SRC -> `L(k)`). The real check is the validation layer on A (bench
  5.8): with `WDB_AFR_XFER=off` A skips B-owned frames' barriers and the next A-owned frame's barrier names a layout A's
  image is not in.
- **`afr_layout_rp`** (legacy render pass). As `afr_layout`, but the clear and the first transition are a
  `VkRenderPass` on `T`: one attachment, `initialLayout = L(k-1)` (UNDEFINED at k = 0), `finalLayout = TRANSFER_SRC`,
  `loadOp = CLEAR` (clear value `K(k/3)`) on clear frames else `LOAD`, `storeOp = STORE`; eight render passes (4 initial
  layouts x 2 load ops, all compatible) and one framebuffer, made once. Exercises the empty render-pass replay. (On N the
  empty instance also performs the clear, so the content check passes even without the draws: expected; the test is the
  layout chain plus no crash.)
- **`afr_secondary`**. As `afr_mixed`, with the upload (barrier, copy, barrier) recorded into a secondary begun without
  `RENDER_PASS_CONTINUE` and executed from the primary outside any scope, and the dummy dynamic rendering using
  `VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT` with a `RENDER_PASS_CONTINUE` secondary that only sets a viewport.
  Secondaries are re-recorded every frame. Exercises `xfer_exec_secondaries` and the continue rule.

Add the four names to the scenario list and to `afr_scenarios`-like lists of the bench, not to the mirror smoke "all"
list (windowed only, like the 2a afr scenarios).

### 11.5 lavapipe bench (`scripts/test-afr-lavapipe.sh`)

Environment as the 2a afr cases (`afr_env`: `WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug`). New and changed sub-steps:

| Id | Run | Assertions |
|---|---|---|
| 2.x | the four new scenarios without the layer (and 3.x under mirror) | pass, self-checks on |
| 4.1 (changed) | exec=both, full mirror smoke list | as 2a, plus every final `AFR_STATS` has `xfer_live=0 xfer_cbs=0 a_cbs_xfer=0 b_cbs_xfer=0` and `AFR_INIT xfer=on` |
| 4.2 (changed) | exec=both + verify, afr scenarios incl. the four new ones | as 2a |
| 5.1-5.5 | unchanged runs | as 2a; additionally for afr_draw under `ab`: `b_cbs_xfer > 0` (its barriers on the proxy) and `a_cbs_xfer > 0`; `xfer_bad=0 cbs_xfer_lost=0 cbs_xfer_full=0` everywhere |
| 5.6 | owner `ab`: afr_mixed, afr_layout, afr_layout_rp, afr_secondary | scenario passes (A readback); `afr_px_check` uniform=1 on every `AFR_FRAME owner=b` line; `a_cbs_xfer > 0`, `b_cbs_xfer > 0`, `xfer_cbs > 0`, `xfer_cmds > 0`, `xfer_bad=0`, `cbs_xfer_full=0`, `cbs_xfer_lost=0`; final `xfer_live` <= 2 x the number of command buffers the scenario holds at exit (these scenarios free per frame); `AFR_XFER_CB` lines show `a=ready` and `b=ready` for the mixed command buffers; no `AFR_XFER_FAIL`; no `MIRROR_LEAK`; `b_calls_after_degrade=0` |
| 5.7 | negative control: owner `ab` + `WDB_AFR_XFER=off`, afr_mixed | the scenario **fails** (non-zero exit with an `afr_mixed:` mismatch line, or a px mismatch on a B frame); `AFR_INIT xfer=off`; `xfer_live=0` (proves 5.6 tests what it claims) |
| 5.8 | owner `ab` + `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` with sync validation (as mirror 5.3), all eight afr scenarios | `VALIDATION ... vvl_loaded=1 errors=0` for each; then afr_layout and afr_layout_rp with `WDB_AFR_XFER=off`: `errors > 0` (the layout oracle works). Required when the image has VVL (`vvl_required`), else skipped with a note |
| 5.9 | owner pattern `b` and `aab`: afr_mixed, afr_layout | as 5.6 (pattern `b`: `b_cbs_xfer = 0`, `a_cbs_xfer > 0`) |
| 5.10 | `vkcube --c 300` under owner `ab` (`WDB_TEST_MEM=shadow_cached` only, addendum 1) | runs to completion; `frames_b > 0`; `b_cbs_xfer > 0` (its pre-recorded command buffers' empty render passes); `xfer_bad=0`; `xfer_live` constant after the first frames (pre-recorded: no churn) |
| 5.11 | `WDB_TEST_AFR_XFER_RECORD=1` with `WDB_TEST_B_EXEC=record_only` on afr_mixed | `AFR_INIT state=off reason=record_only xfer=record`; `xfer_cbs > 0` (A side ready; B side records too), `a_cbs_xfer=0 b_cbs_xfer=0` (never submitted), scenario passes on A |
| 6.2 | owner `ab` + `WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade`, afr_mixed | as 6.1 (AFR off, B degraded, scenario passes on A, within 30 s), `b_calls_after_degrade=0`, no crash; run 10 times |

The existing assertion helpers (`afr_assert`, `afr_px_check`, `field`) are reused; `afr_px_check` treats the four new
scenarios like afr_clear (`uniform=1`).

### 11.6 One RX 9070 XT (two devices on one card; `run_stage2.sh`, `AFR_RUNBOOK.md`)

The kit (P-kit / E5 owner) adds a step `afr_xfer`:

1. `wdb_smoke --windowed` afr_mixed, afr_layout, afr_layout_rp, afr_secondary with `WDB_MODE=afr WDB_TEST_SAME_DEVICE=1
   WDB_TEST_B_EXEC=full WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab`: all pass, every B-frame px correct, `xfer_bad=0`,
   `cbs_xfer_lost=0`. On RADV `T` is DCC-compressed, so a divergent layout would show as wrong colours here (lavapipe
   cannot show that). With VVL installed: `errors=0`.
2. Same with `WDB_AFR_XFER=off`: afr_mixed must fail (the kit records "expected failure seen").
3. `vkcube` 600 frames, owner `ab`: no corruption, `xfer_bad=0`.
4. Darktide, B `record_only` (BDA on one card), `WDB_MODE=afr WDB_TEST_AFR_XFER_RECORD=1 WDB_AFR_REPORT=1`, two minutes
   in the Mourningstar, then the same with `WDB_TEST_AFR_XFER_RECORD=0`: report `xfer_cmds / frames`, `xfer_live`,
   `xfer_bad` (expected 0), D6's record CPU time per frame for both runs, MangoHud frame time, and GTT use (HUD fdinfo).
   This is the go/no-go input for the record cost of D4 before two cards exist. It must not crash and must not change
   what the game renders (the variants are never submitted).

### 11.7 What only two cards (or D9's two-device ICD) can show

- GPU time the non-owner spends on replayed barriers (DCC / HTILE decompressions), uploads and empty render passes, in
  the frames it does not render: measured as the non-owner's busy time per skipped frame.
- Bit-exactness of xfer-class writes across two distinct devices (the D8 audit compares; on one card both devices are
  the same silicon).
- Whether the extra command-stream memory matters with the game's real working set on each card.
- With D9: the 5.6-5.8 runs on the `TwoCard` topology (separate address spaces).

---------------------------------------------------------------------------------------------------------------------------

## 12. Build order (each commit keeps both lavapipe benches green)

1. **Pure logic.** `afr_logic.h`: `kCbXfer`, `kX*`, `xstate_*`, `Variant`, `cb_variant`; unit tests 11.1. Nothing calls it.
2. **Options and statistics.** `WDB_AFR_XFER`, `WDB_TEST_AFR_XFER_RECORD` (config.cpp table, `parse_options`),
   `xfer_record_now`, the `Stats` fields, `AFR_INIT xfer=` and the appended `AFR_STATS` fields (zeros); `afr::on_cb_routed`
   empty inline. Bench: 4.1's new zero assertions.
3. **CbState / CbEntry fields and runtime.h helpers**, `reset_cb_state`, `rdepth` at begin; `xfer_cb` and
   `xfer_exec_secondaries` defined in cmdbuf.cpp but returning null (xrec still never set). Stubs in mirror_stubs.cpp.
4. **Codegen.** New classes, checks 3.2, emitted code 3.3, the directive block 2.3; regenerate; unit tests 11.2 and 11.3.
   Behaviour unchanged (xrec is 0 everywhere). Diff review: only `X` / `R` functions changed.
5. **Recording.** Begin sets `xrec`; `xfer_cb` lazy allocate/begin; end / reset / free / `free_xfer`; secondaries;
   `AFR_XFER_FAIL` / `AFR_XFER_CB`. Variants are recorded but never submitted. Bench: 5.1-5.5 must still pass; 5.8 under
   VVL at this commit proves the recorded-but-unsubmitted variants are valid command buffers on A (VVL validates
   recording too).
6. **Scenarios** (11.4) and their no-layer / mirror runs (2.x, 3.x). The afr owner runs of the new scenarios are added
   in commit 7.
7. **Submit selection.** `cb_for` + `cb_variant` in `build_submit1/2`, `BuildStats`, stats in `submit_impl`. Bench
   5.6-5.11 and 6.2 wired in the same commit, with 5.7 as the negative control.
8. **Docs.** AFR.md: section 5 gains the xfer variant (classes, route table 6.2, F2 amended, X1-X7, knobs, log lines,
   stats); "Known limits: mixed command buffers" is removed; DESIGN.md open item "Xfer variant" closed. Kit step 11.6.

---------------------------------------------------------------------------------------------------------------------------

## 13. Interfaces

### 13.1 Offered by P3

- `afr::cb_variant(Route, d, f, b_ok, d_exec, xs) -> Variant` and `afr::Variant` (afr_logic.h): the per-device decision.
- `afr::on_cb_routed(const MDev&, uint32_t d, const CbState* st, Variant v)` (afr.h, called from `cb_for` for every
  application command buffer of every submit on an owner route): the hook where D5 learns "device d ran this command
  buffer in full" (query last-executor, readback ranges) and D8 learns which device's copy of each resource a submit
  makes current. P3 ships it empty.
- `CbState::afr & kCbXfer` (bit 8, every mode): the command buffer has xfer-class work outside render scopes. With
  `kCbRender` it is a **mixed** command buffer; D6 counts "render / xfer only / mixed / forced both" from
  `kCbRender | kCbXfer | kCbBoth` without needing AFR on.
- `CbState::rdepth` (every mode): whether a command is inside a render scope at record time (D6 position-in-frame and
  write classification can use it).
- The xfer-class definition (2.2) as the rule D8's "current on device" tracker applies to the non-owner: an xfer-class
  write is current on N iff its sources are current on N; a render-class write is current only on the device that ran
  the full recording; legacy render-pass attachments on N follow 7.4.
- `xfer_live`, `xfer_cmds` and friends for the D6 report's cost section.
- X2 (layout and query-availability equivalence): D5 may read query results from the executing device without fearing
  an unavailable-query hang on the other; D8's transfers may name the application's current layout on either device.

### 13.2 Needed from other packages

- **D5 (queries / readback):** (a) keep `kCbBoth` for timestamps and events (ARCH D5), (b) when it drops `kCbBoth` from
  occlusion / statistics queries, decide the executing device through `on_cb_routed` with `v == Full` only (an xfer
  variant runs empty begin/end pairs and must never be the answer); (c) keep `kFlagHostRead` meaning "readback
  destination" (P3's `host_read_dst` relies on it).
- **D6 (recon):** measures the layer's record CPU time per frame; P3 does not add a second timer. Also: decides the
  `VK_KHR_unified_image_layouts` question for observability only (7.1).
- **D8 (sync / audit):** audit frames must route as `Route::Mirror` (both run in full); P3's selection then needs nothing
  special.
- **D2 / D1:** nothing: the xfer variant is submitted inside the application's submit, under whatever queue lock D1 puts
  there, and the handover copy-in is ordered after A's xfer variant by the application's present semaphores.
- **D9 (two-device ICD):** run 11.5's 5.6-5.8 on it when it exists.
- **Codegen co-owners:** P3 owns the `afr` directive classes and the exhaustiveness check; another package that needs a
  per-command class at record time reads the generated calls or adds its own class to the same directive (never a
  parallel directive), so one table stays the source of truth.

---------------------------------------------------------------------------------------------------------------------------

## 14. Objections (where ARCH D4 is wrong or incomplete; the decided design above implements the corrections)

1. **"No render scopes" breaks layouts for legacy render passes.** A `VkRenderPass` transitions its attachments from
   `initialLayout` through the subpass layouts to `finalLayout` without any `vkCmdPipelineBarrier`. If the xfer variant
   leaves render-pass instances out, the device that skips a frame never performs these transitions: in the next frame
   it owns, the application's barrier or render pass names an `oldLayout` / `initialLayout` the image is not in (VVL on
   A reports it at submit; on RADV a compressed image read in the wrong layout gives wrong pixels). Concrete case:
   `afr_layout_rp` (11.4) and any render pass with a non-UNDEFINED `initialLayout`. Synthesising the equivalent barriers
   instead would need render-pass attachment layouts, framebuffer attachments and view -> image + subresource tracking,
   none of which exists (views only remember their image when it is upload class, `inherit_upload_flag`). Decision:
   replay the legacy render-pass instance **empty** (begin, next-subpass, end with the application's arguments). Cost: its
   loads, clears, stores and resolves run on the skipping device. vkd3d-proton and DXVK use dynamic rendering only, so
   the game pays nothing.
2. **"No queries" breaks query state.** Once D5 stops forcing query command buffers onto both devices, a non-owner that
   executes neither the reset nor the begin/end of a query reaches a later `vkCmdBeginQuery` with an available query
   (VUID-vkCmdBeginQuery-None-00807) or a `vkCmdCopyQueryPoolResults(WAIT)` on a query that never becomes available
   (spec: may be device loss; the research notes AMD device loss). Decision: `vkCmdResetQueryPool` (outside scopes) and
   begin/end/timestamp (anywhere) are in the xfer variant, so availability is identical on both devices; values on the
   non-owner are never read. Inert until D5 changes `kCbBoth` for queries.
3. **"Transfer-class commands" must exclude readback destinations.** A copy, fill or update into a `kFlagHostRead`
   buffer executed on A as part of A's xfer variant in a B-owned frame writes stale bytes into the mapping the
   application reads, racing (or overwriting) the B -> A readback copy D5 adds. Decision: not recorded into the variant.
   Inert today (such command buffers are `kCbBoth`).
4. **Debug labels are not mentioned.** Labels can open in one command buffer and close in another on the same queue;
   leaving them out of the xfer variant unbalances the non-owner's queue label stack (a validation error on A, which has
   VVL below WDB; a broken RGP capture on either). Decision: all labels are `xfer_always`.

Clarification (not an objection): "every pipeline barrier" is implemented as "every barrier outside render scopes";
inside a render scope a barrier cannot transition a layout or transfer ownership (VUID 01181), so nothing D4 asks for is
lost.

---------------------------------------------------------------------------------------------------------------------------

## 15. Risks

- **Record CPU cost on vkd3d-proton.** Barrier-heavy streams double their barrier recording per extra device. Measured
  on one card by 11.6 step 4 before two cards exist; if it is too high, the fallback is to drop barriers whose images
  are never read by the next frame's owner (needs D6 data) or to batch barriers per command buffer (not designed here).
- **Driver memory** of one extra command buffer per application command buffer and device (`xfer_live`); vkd3d-proton
  keeps many command buffers per allocator. Measured in 11.6.
- **GPU cost on the non-owner** (decompressing transitions, uploads, empty render passes) eats into the frame it should
  idle in. Two cards only.
- **Applications that violate pool / reset rules but get away with it on RADV.** The lazy begin is exactly as legal as
  the application's own begin; an application that re-begins without a reset flag (tolerated by RADV) makes us do the
  same. Low risk, no mitigation.
- **Query edge cases** (7.3): queries inside render-pass-continue secondaries, multiview queries moved outside a dynamic
  scope. Only relevant after D5; the D5 package must keep such command buffers `both` if it sees them.
- **Nested command buffers** (`VK_EXT_nested_command_buffer`, not allowed today): `xfer_exec_secondaries` recurses
  naturally, but a continue secondary that executes a non-continue one is impossible by spec, so nothing new.
- **Validation on lavapipe proves A only.** B gets the same generated calls with B handles; the one-card RADV run (DCC on
  `T`) is the only B-side layout evidence before D9.
- **Statistic semantics.** `b_submits_sync_only` drops under owner routes (xfer variants count as sent). Any external
  dashboard that reads it as "B skipped frames" must use `b_cbs_skipped` instead.
