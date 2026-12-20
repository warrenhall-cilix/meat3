# P6 integration note: wiring the dependency-synchronisation core into the layer

Dated 2026-11-17. For the engineer who builds P6's runtime (`afr_dep.cpp`, `afr_audit.cpp`) once P1 (present thread,
`aq_mutex`), P2 (transport), P3 (xfer variant) and P5 (recon) have landed. Authority, as for every Stage 2b package:
`DECISIONS.md`, then `P6-depsync-audit.critique.md`, then `P6-depsync-audit.md`. This note says what already exists,
how each runtime entry point uses it, under which lock, where the built code departs from the spec and why, and what is
left.

## 1. What exists (lane p6a-depsync-core)

Build-order step 1 of the spec (section 14), extended to every piece of P6 that can be pure. Nothing here is compiled
into the layer; nothing in the layer calls it. F14 holds trivially.

| File | Contents |
|---|---|
| `src/layer/mirror/afr_dep_profile.h` | `Policy`, `When`, `WaitMode` and their parsers; `ImageDesc`, `image_sig`, `sig_format`; `glob_match`, `glob_escape`; `Selector`, `Rule`, `ReconEntry`, `Profile`, `parse_profile`; `find_recon`, `selector_holds`, `match_image`, `candidate_usage`, `is_candidate`; `quote`, `dump_profile`. No Vulkan types. |
| `src/layer/mirror/afr_dep_logic.h` | `kDev*`, `DepEv` and its kinds / flags, `kExec*`, `executed_by`; currency rules `apply_write` / `apply_discard`; the tracker record `Currency`, `SubmitCtx`, `apply_event`, `apply_log`; render-scope `attachment_events`; `decide` (end-of-frame), `transfer_skip`; `is_audit_frame`, `decide_audit`; copy-in claims (`PendingIn`, `reserve_pending`, `promote_pending`, `revert_pending`, `drop_pending`, `claimable`, `claim`, `finish_copyin`, `bridge_failed`, `FailMark`); `JoinBook`; `TimelineBook`; `JobRing`, `JobQueue`; `TicketRing`; `Lifetime`; `SlotTable`; `format_aspects`, `aspect_block_bytes`, `plan_copy`, `locate`, `covers_image` (range and regions), `view_covers_image`, `render_area_covers`. Vulkan types and `vk_format_utils.h` only, no calls. |
| `src/layer/mirror/afr_dep_audit.h` | `CmpFormat`, `cmp_format`, `compare`, `compare_plan`, `within_tolerance`; `Eq`, `eq_of`; `AuditClass`, `classify`, `is_mismatch`; `FrameResult`, `frame_result`; `AuditAgg`, `suggest`; `AuditCand`, `AuditSlot`, `AuditPick`, `audit_cost`, `select_audit_set`; `ResLine`, `format_res`, `format_suggest`, `format_summary`. |
| `tests/unit/test_afr_dep_{profile,logic,audit}.cpp` | 44 doctest cases in `wdb_mirror_tests` (ctest `mirror_unit`), fixtures in `tests/unit/fixtures/profiles/`. |
| `tools/wdb_profile_check/wdb_profile_check.cpp` | The C++ parser on the command line (canonical dump, `--glob`). |
| `tools/afr_profile.py` | `make`, `check`, `dump`; a line-for-line Python mirror of the parser and the glob. |
| `tests/tools/test_afr_profile.py` | Parser, `make` on synthetic logs, and C++/Python agreement on every fixture, generated limits and 400 seeded fuzz profiles (ctest `afr_profile_tool`, which passes `WDB_PROFILE_CHECK`). |
| `CMakeLists.txt` | One block at the end ("AFR Stage 2b P6"): the three test sources into `wdb_mirror_tests`, `WDB_DEP_FIXTURES`, `wdb_profile_check`, ctest `afr_profile_tool`. Purely additive. |

When the runtime lands, `afr_dep.h` should include `afr_dep_logic.h` (which includes the profile header) and
`afr_audit.cpp` `afr_dep_audit.h`. The headers have no state, so including them anywhere costs nothing.

## 2. Departures from the spec, and why

Each was taken because a binding correction requires it, or because the spec as written is wrong in a way the code
showed. All are covered by tests.

1. **Three headers, not one; `DepEv` lives in the pure header.** The spec puts everything pure in `afr_dep_logic.h` and
   `DepEv` in `afr_dep.h`. Events are applied by pure code (`apply_log`), so their layout belongs with it. The profile
   half has no Vulkan types, so `wdb_profile_check` and the Python mirror depend on the smallest possible file.
2. **`t_in` is one timeline per queue, not one per device, and every tracked submit advances it (`JoinBook`).**
   Critique 2 lets two threads claim copy-ins on two queues of the same device concurrently. Their prelude submits
   signal on the GPU in an order nobody controls, and a timeline's signal value must be greater than its current value.
   One shared `t_in[d]` can therefore be signalled out of order. One timeline per queue cannot: a queue's own
   submissions are ordered. Every half-submit on a tracked device takes its queue's next value (`advance`, or `claim`
   when it carries copy-ins) and signals it, so `t_in[q]` doubles as the per-queue submission timeline that critique 1
   needs (departure 20). A submit joins each other queue's copy-in value it has not yet joined. `JoinBook` is keyed by
   the A queue handle (critique 9) and holds at most 16 queues per device. Create the per-queue timelines when the
   queue is registered (`register_queue`, under `md.qmu`), not in the submit path (P6.15).
3. **Joins are checked on every submit, not only on the first submit of a frame.** It is a loop over at most 16
   integers under `DepDev::mu`, and it closes the case where another queue's copy-in is claimed after this queue's
   first submit of the frame (an EXCLUSIVE image waiting for its family). A join that finds nothing submits nothing.
4. **The pending copy-in has a `Reserved` state.** Critique 3 says to push the bridge job first and set the pending
   entry only after the push succeeded. A `Reserved` entry is that rule, made visible: it is set under `DepDev::mu`
   when the value is reserved, it cannot be claimed, and `promote_pending` makes it `Pending` after the push.
   `revert_pending` drops it if the push failed. A bridge failure that arrives before the promote finds a `Reserved`
   entry, drops it, and the promote then does nothing. This ordering is the one the critique asks for. The state only
   makes the race between the bridge and the present thread explicit.
5. **A copy-in claims currency only for the version it was scheduled for.** `PendingIn::ver` records `Currency::ver`
   when the transfer is scheduled. `finish_copyin` sets the reader current only if no write or discard was applied in
   the meantime. The spec had no such check. Without it, a copy-in of an older version could claim that the reader
   holds a newer one.
6. **Abandoned bridge values are signalled in order (`TimelineBook`).** Critique 3 says that a value assigned to a job
   that never reached the ring must be signalled "immediately" from the present thread. Signalling it while an earlier
   job's value is still outstanding would let a prelude that waits for the earlier value pass before that value's data
   has arrived. `TimelineBook::complete` therefore returns the highest value below which every value is complete, and
   the abandoned value is signalled as soon as that is allowed. No value is left unsignalled: `release_all` at
   teardown signals everything that was assigned. Signals never decrease. The book needs its own leaf mutex (`tl_mu`),
   held while the returned value is signalled, because two threads complete values (the present thread for abandoned
   values, the bridge for jobs).
7. **The audit set** (critique 7, and the lane brief's "largest persistent first"): `select_audit_set` runs two passes.
   The first takes profile-matched images (tier 0), then images that a recon line of the profile calls persistent or
   unknown (tier 1), largest first, up to `prio_pct` (default 50 %) of the budget. The second walks every other
   eligible candidate round robin from a cursor kept in `DepDev` and admits what fits. It stops at the first image that
   does not fit, so that image comes first next time. It passes over an image too big for the space left when nothing
   has been admitted yet, so the walk always moves on. The spec's ascending-size order is gone. The cost of an image is
   both phases, 256-byte aligned (`audit_cost`). Images that can never fit are reported as `skip=cap` on every audit,
   and their `AuditAgg::skipped_cap` grows. Tested: the 57 MB FSR history wins against 300 small targets in 256 MB.
   Every image of 1..32 MB among 1..50 MB is reached within 32 audits in 64 MB.
8. **The recon line's `sig` is matched as a glob.** The spec says "equal". P5's table as specified (`AFR_DEP_TOP
   kind=img ... fmt= extent= mips= layers= samples= usage=`) carries no `sig=`, `ord=`, image type, flags or tiling.
   `afr_profile.py make` therefore writes `*:FMT:WxHxD:mM:lL:sS:uU:f*:t*` with `ord=*`. A real signature contains no
   glob character, so an exact `sig` still matches only itself. **Integration ask for P5:** append `sig=` and `ord=`
   (from `image_key`, section 13 of the spec) to `AFR_DEP_TOP kind=img`; the tool then uses them unchanged.
9. **`afr_profile.py make` reads both table forms**: P5's `AFR_DEP_TOP kind=img` and the spec's `AFR_DEP
   kind=image`. Per device it takes the last `why=destroy` block, or else the last block. Classes are mapped as
   follows: `static` becomes `persistent` (read for many frames, so stale on the other parity), `uav` becomes
   `unknown`, and `xfer_only` becomes `transient`. `kind=buf` rows are counted and ignored (P6.16).
10. **`make` puts the audit's suggestions before the old rules.** The spec appends them after. The first matching rule
    wins, so an old wrong rule (for example `discard` on the history) would shadow its own correction. A suggestion
    identical to an old rule is not repeated. A repeated suggestion keeps the last report's counts. The old recon lines
    are replaced by the new table, or kept when the log has none. The tool's own header comments are rewritten rather
    than accumulated. Running `make` on its own output is a fixed point (tested).
11. **Suggested rules select a named image by `sig` + `name` (no `ord`), and an unnamed one by `sig` + `ord`.** A name
    survives a change of creation order and an ordinal does not, which is the same precedence `find_recon` uses. The
    name is glob-escaped (`glob_escape`), because a debug name may contain `*`, `?` or `[`.
12. **Render-scope attachments (critique 8): `attachment_events`.** `storeOp DONT_CARE` produces a discard when the
    view and the render area cover the image, and a possible write when they do not (the part that became undefined is
    a partial change). An `initialLayout UNDEFINED` produces a discard when the view covers the image, whatever the
    render area. `storeOp NONE` after `loadOp CLEAR` or `DONT_CARE` is treated as `DONT_CARE` (the load wrote the
    attachment, so its contents are undefined afterwards). `storeOp NONE` after `LOAD` or `NONE` produces nothing: the
    critique wants it treated as a discard when a shader wrote the attachment, but record time cannot see that, and NONE
    is overwhelmingly used for read-only depth. The audit would show a wrong guess as `claim_broken`. A depth-stencil
    attachment that stores one aspect and leaves the other undefined (`DONT_CARE`, or `NONE` after an overwriting load)
    produces the store's write flagged `kSomeUndef`: currency follows the stored aspect, and the image counts as
    undefined for the audit. A discard sets `Currency::undefined` (and `undefined_since`). The runtime must give
    such an image `skip=undefined` in the audit until the next full write clears the flag. Precedence of
    `AFR_DEP_INIT reason=`: see section 4.
13. **The logical layout can be mixed too (`Currency::mixed_log`).** The spec only tracks per-device mixing. A copy-in
    ends in `layout_log`, which is meaningless after a partial barrier, so `transfer_skip` refuses (`layout`) while
    `mixed_log` is set.
14. **Copy plans align region offsets to lcm(16, block bytes)**, not 16. A buffer offset must be a multiple of the
    texel block size, and 3-, 6-, 12- and 24-byte texels exist. A zero extent is refused as `empty`.
15. **Comparison formats.** SNORM and SINT 8-bit components compare as signed (`I8`). D16 and D24 depth compare as one
    packed integer (`Packed`), and D24's top byte is masked, because it is undefined in a buffer copy of a D24 depth
    aspect: comparing it would give false `differ` results. Float ULP distance treats any bit difference as at least 1,
    so delta 0 stays bit-exact (+0 and -0 differ by 1). Two NaNs differ by their payload distance.
16. **`classify` with a skipped post phase** returns `skipped`, except that a pre-phase difference on an image claimed
    current on both is still `claim_broken`. In `frame_result`, a backbuffer `within` (inside the ppm tolerance) counts
    as equal.
17. **`decide` has a fifth outcome, `NotOnWriter`**: the reader is stale, but so is the writer, because a transfer was
    skipped earlier. It is counted, and the next present of the device that holds the image repairs it.
18. **Profile grammar details the spec left open.** These are fixed in both parsers and in the fixtures. A key repeated
    on one line is `duplicate_key`. A second `version` line is `duplicate_version`. A selector on a `default` line is
    `selector_in_default`. A missing `sig`, `ord` or `class` on a recon line is `missing_key`. The version line must be
    exactly `version 1`, otherwise it is fatal (`unsupported_version`). Zero is refused in `extent`, `mips`, `layers`
    and `samples`. A `buffer` line is an error with the reason `unsupported_in_2b`, so it counts in `errors=`. The
    65535-recon-line cap cannot be reached inside the 1 MiB file limit (every valid recon line is longer than 16 bytes);
    it is kept as a guard.
19. **Fence ownership (critique 5): `TicketRing`.** It keeps tickets (index, serial) instead of `VkFence` values.
    `take()` reserves the entry it returns, so two submitters on one pool never get the same entry. A waiter pins the
    ticket; `take()` skips pinned entries, and the taker of an entry may reset its fence only once `resettable(idx)`
    (retired, and nobody still inside `vkWaitForFences` on it). `retire(Ticket)` ignores a ticket whose entry has moved
    on, so a late retire never marks a newer submission complete. If every entry is reserved or pinned, `take()`
    returns -1, and the caller fails the step (a transfer failure) instead of resetting a fence that is being waited on.
20. **Critique 1's wait is for every other queue's latest submit, not for the image's last user
    (`JoinBook::use_waits`).** The spec's single per-image "last queue, last serial" cannot work. Sampling an image
    (the critique's own case: history H read on the async queue) leaves no event, one entry cannot hold two queues'
    uses, and the per-queue submit serial it named is not a value any semaphore carries. Instead a copy-in prelude
    waits, on the GPU, for each other queue's latest `t_in` value. Every one of those values is assigned under
    `DepDev::mu` before the waiter's own value and is signalled by its submit (or by the signal-only replacement), so
    the wait is bounded and the waits form no cycle. A randomised test checks both. The cost: a copy-in also waits for
    unrelated work submitted earlier on the device's other queues. `Currency::last_use_q` / `last_use_serial` are kept
    for diagnostics only.
21. **A bridge failure while a copy-in is being issued poisons it (`FailMark::Poisoned`).** The claimed job is kept in
    `PendingIn::issuing`, apart from the pending fields, because a newer reservation may replace those while the
    claimer records. `bridge_failed` on the issuing job sets `issuing_failed`, and `finish_copyin` then claims nothing.
    While a claim is in flight `claimable` is false, so two copy-ins of one image are never issued on two queues at once
    (they would be unordered on the GPU); the later one goes with a later submit.
22. **The copy-in records the layout it restores into the claim.** `claim(p, cur)` copies `layout_log`, `mixed_log`
    and `Currency::layout_ver` (bumped by every applied layout event). The prelude records its trailing barrier to
    exactly `claimed.layout`. `finish_copyin` sets the device layout to it only if no layout event was applied since
    the claim. Otherwise the device layout is marked mixed (unknown) until the next whole-image event, because the GPU
    order of the two barriers is not known.
23. **`storeOp NONE` after `loadOp CLEAR` or `DONT_CARE` counts as `DONT_CARE`, and a store next to an undefined aspect
    is flagged `kSomeUndef`** (departure 12). Such a write sets `Currency::undefined`, so the audit skips the image until
    a write that leaves nothing undefined.
24. **`SlotTable` quarantines freed slots.** Freed slots wait in a FIFO and are reused only when more than 256 are free
    or the table is full. An application that recreates an image every frame therefore advances any one slot's 16-bit
    generation once per 257 frees, so a wrap that the generation check cannot see takes about 16.8 million recreations
    instead of 65536. A stale `(slot, gen)` only lives in a bridge job or a pending copy-in for a few frames; command
    buffers that name a destroyed image cannot legally be submitted.
25. **`TimelineBook::complete` ignores a second completion of one value.** Kept twice, the value would stop the
    contiguous scan for ever and leave every later value unsignalled.

## 3. Runtime wiring, call by call

Below, `dd` is `afr->dep` (`DepDev*`), `mu` is `DepDev::mu` and `ks` is the MDev-level key state (critique 10). The
pure function each step calls is in **bold**.

### 3.1 Instance and device

- `afr.cpp parse_options`: read `WDB_AFR_PROFILE` (at most `kProfileMaxBytes + 1` bytes, so that the size check
  works), then call **`parse_profile`**. Log `AFR_PROFILE state=...` from `Profile` (`rules.size()`, `recon.size()`,
  `def`, `errors.size()`, `has_name_rules`), then one `AFR_PROFILE_ERROR line=<n> reason=<r> text="<t>"` per entry of
  `errors` (cap 64). The entries are already in the form `line <n>: <reason>: <text>`; split them at the first two
  `": "`. A `fatal` profile gives `state=error` with `fatal_reason`. Store it as `shared_ptr<const Profile>`. The other
  knobs use **`parse_wait_mode`** and the existing integer parsing.
- `device.cpp prepare_device_create`: set `app_timeline` and `app_families` (spec 3.2). In afr mode with P6 knobs,
  enable `timelineSemaphore` on both devices if the application did not (DECISIONS 18).
- **Key state (critique 10)**: create `KeyState { std::mutex mu; std::unordered_map<std::string, uint32_t> next_ord; }`
  on `MDev` whenever `WDB_AFR_REPORT`, `WDB_AFR_PROFILE` or `WDB_AFR_AUDIT` is set, in any mode and for any off-reason.
  `DepDev` (tracking, transfer, audit) exists only in afr mode with a profile or an audit. With AFR off as
  `record_only`, log `AFR_DEP_INIT tracking=0 keys=1 reason=afr_off`.
- `dep::device_created`: build `DepDev` with one `SlotTable<DepImage>` (put the `Currency` record, `PendingIn
  pending_in[2]`, `Lifetime life` and the `TicketRing<8>::Ticket` handles inside `DepImage`), one `JoinBook` per device
  (`joins[2]`), one `TimelineBook` per device for `t_bridge` (each with its own `tl_mu`), one
  `JobQueue<BridgeJob, 64>`, and per device and per family a `Pool { std::mutex mu; TicketRing<8> ring; VkFence
  fence[8]; VkCommandBuffer cb[8]; ... }`. Set `g_dep_hooks`.
- `dep::device_quiescing` (first in `on_device_destroying`, before B's drain and before the HUD's teardown, DECISIONS
  8): `bridge.close()`, join the bridge thread (bounded), then under every `tl_mu` call **`TimelineBook::release_all`**
  and signal the returned value (B through the sanctioned release signal, spec 6.6). For each `JoinBook` queue whose
  timeline value was claimed but whose prelude submit failed without a replacement (section 3.4), host-signal
  `value(q)` if `vkGetSemaphoreCounterValue` is lower.

### 3.2 Image creation, names, destroy

- `hw_vkCreateImage` (memory.cpp), before the per-device create infos are built: `dep::edit_image_ci`. Use
  **`is_candidate(profile, desc, sig, ord)`**, computed with the ordinal that `image_created` will assign, so take
  `ks.mu` once and keep the ordinal. Make the same edit in `hw_vkGetDeviceImageMemoryRequirements{,KHR}` (DECISIONS 19).
  Do not count an ordinal there, because those are queries.
- After both creates: `dep::image_created`. Fill `ImageDesc` from the application's create info. The format name is
  `gen::enum_name_VkFormat(f)` without its `VK_FORMAT_` prefix; check what the generated function returns, since the
  profile uses names without the prefix. Then **`image_sig`**, and `ord = ks.next_ord[sig]++` under `ks.mu` for every
  image. If it is a candidate: under `mu`, **`SlotTable::alloc`** (`{0,0}` means exhausted: count it, leave the image
  untracked), store the image wrapper's `reserved` as `0x8000 | slot`, then **`match_image`** with an empty name,
  **`plan_copy`**, and `copyable = !plan.refuse`.
- `vkSetDebugUtilsObjectNameEXT` / `vkDebugMarkerSetObjectNameEXT` on an image: under `mu`, store the name and call
  **`match_image`** again. If a non-candidate is now matched by a name rule, it is not promoted (`name_too_late`).
- `dep_pre_destroy_image`: under `mu`: mark the slot dead with **`Lifetime::kill`** first, and bump the generation
  with **`SlotTable::free`** only after the close. True means close now; false means a bridge job or a prelude holds a pin, and the last
  **`Lifetime::unpin`** closes it. Drop `pending_in[*]` (they hold no GPU waits: `Reserved` or `Pending` entries are
  dropped, and an `Issuing` entry is finished by its claimer, which sees the dead slot). Then, outside `mu`, for each
  stored ticket, under the pool's `mu`: **`TicketRing::status`**. `Done` means no wait. `InFlight` means
  **`pin`**, unlock, wait for that entry's fence (bounded, 50 ms slices), lock, **`unpin`**. This replaces the spec's
  raw `out_fence` / `in_fence` waits (critique 5). Bench: the `afr_accum` resize step must show no
  `AFR_DEP_DESTROY_WAIT`.

### 3.3 Recording (A's pass, generated `dep_*` hooks)

- Barriers: `kEvLayout` with `kWhole` if **`covers_image(desc, range)`**. Add `kEvDiscard` when `oldLayout ==
  UNDEFINED` and the range covers the image. Add `kEvPossibleWrite | kRender` on storage images as in spec 5.2.
- Copies, blits, resolves, buffer-to-image copies, clears: `kEvWrite`, with `kFull` if **`covers_image(desc, sub, off,
  ext, n)`** (no allocation). Add `kHasSrc` and `src_slot` when the source has a slot, and put the source's
  generation in `layout`.
- `vkCmdBeginRendering*` / `vkCmdBeginRenderPass*`: per attachment, call **`attachment_events(a0, a1,
  initial_undefined, render_area_covers(...), has_final, final_layout, view_covers_image(...), slot, gen, out)`**.
  Dynamic rendering has no final layout and no initial transition (pass `false`). For a render pass, use the
  attachment description's `initialLayout` and `finalLayout`. Clear `kRender` on the final-layout event only if P3
  states (`xfer::replays_render_pass_layouts()`) that the xfer variant replays it. DECISIONS 13 says legacy render
  passes are replayed empty in the xfer variant, so the implicit transitions do happen on the skipping device. Confirm
  with P3's code at integration, then drop `kRender` from those layout events.
- `vkCmdExecuteCommands`: append the secondaries' events. Writes inside a render pass get `kRender`.
- These hooks must not take `mu`, read the registry or allocate once warm (critique, P5 item 12): everything they need
  is in the image wrapper (`reserved`) and in the view and render-pass records made at creation.

### 3.4 Submit (`submit_impl`)

- Build the `SubmitTrace` (exec bits from `b_cb_for`, **`kExec*`**) only when `dd && dd->tracking`.
- **Prelude** for half `d`, inside the half's queue mutex (`aq_mutex` for A, `bq_mutex` with `b_usable()` re-checked
  for B), before the half's `QueueSubmit*`:
  1. Under `mu`: `q = joins[d].index(queue_key)`. A result of -1 (a 17th queue on one device) means a queue that
     cannot take part in joins: log `AFR_DEP_FAIL step=queues`, `turn_off(DepTransfer)` and claim nothing on it.
     Since the queue was registered in `register_queue`, this can be decided there instead, before any frame. Collect
     images with **`claimable(pending_in[d], frame, concurrent, last_family, qe.family)`**, then
     `claimed = `**`claim(pending_in[d], cur)`** for each one and **`Lifetime::pin`** its slot. A failed pin means a
     dead slot: skip it. Then, for every tracked half-submit (critique 1): `v = joins[d].`**`claim(q)`** if anything was
     claimed, else `v = joins[d].`**`advance(q)`**. This submit signals `t_in[q] = v`, and `v` is its
     `SubmitCtx::serial`. Then `nw = joins[d].`**`joins(q, waits)`**, and if anything was claimed `nw =
     joins[d].`**`use_waits(q, waits, nw)`**: the copy-in waits for every other queue's latest submit, which may still
     read the image (departure 20). Take the value and the waits in the same hold of `mu`, inside the queue mutex: that
     is what keeps the waits acyclic and each queue's signals increasing. Record the audit pre-phase set if this is the
     first submit of an audit frame on `d` (section 3.7).
  2. Outside `mu`: record the copy-ins (`xport::cmd_before_read`, then the barrier, the copy and the barrier back to
     **`claimed.layout`**, not a `layout_log` read later: departure 22). The leading barrier's `oldLayout` is
     `layout_dev[d]` as read in step 1. Critique 1: the leading barrier is `srcStage ALL_COMMANDS`, `srcAccess
     MEMORY_READ|MEMORY_WRITE`, not TOP_OF_PIPE. That orders the copy after this queue's earlier work; the
     `use_waits` of step 1 order it after the other queues' work.
  3. Under `mu`: check `SlotTable::get(slot, gen)` again (critique 6). If a slot died between the claim and this point,
     the application may already have destroyed the image: reset the command buffer and record it again without that
     image. A pin keeps the layer's channel alive, not the application's `VkImage`. To keep that window short and
     bounded, `dep_pre_destroy_image` waits (bounded, 50 ms slices) while the slot's lifetime is pinned by a prelude,
     so a claimed copy-in normally reaches its submit before the destroy goes ahead. After the submit, the copy is
     covered by the prelude's ticket, which the destroy waits for (section 3.2).
  4. Submit: wait for `t_bridge[d] >= max v` (gpu mode) and for the `waits[]` (each other queue's `t_in`), and signal
     this queue's `t_in = v`. A submit without copy-ins adds its waits and its signal to the application's batch (or
     to a signal-only batch right after it). If the submit fails, submit a signal-only batch on the same queue that
     signals `v`. If that also fails (device lost), host-signal `v` when it is above `vkGetSemaphoreCounterValue`. In cpu mode,
     first wait on the CPU for `t_bridge[d]` in 50 ms slices (bounded); a timeout is a transfer failure.
  5. Under `mu`: **`finish_copyin(pending_in[d], claimed, ok, alive, cur, d)`** for each image, then
     **`Lifetime::unpin`** (true means close the channel now). `finish_copyin` returns false, and the reader stays
     stale, when the bridge job failed while the copy-in was being issued (departure 21), when a write or discard was
     applied since the transfer was scheduled, or when the submit failed or the slot died.
  6. If there was nothing to claim, the joins and the signal go on the application's batch (step 4). The family's
     pre-recorded `join_cb` is needed only where that batch cannot carry them (a `vkQueueSubmit` whose `pNext` has
     no `VkTimelineSemaphoreSubmitInfo` gets one added, or `join_cb` is submitted before it).
- **`on_submitted`** after both halves (A's result not an error): under `mu`, for each command buffer in submission
  order, **`apply_log(ev, n, exec, SubmitCtx{qe.a, qe.family, afr->frame, serial}, lookup, on_diverged, stats)`**, where
  `lookup` is `SlotTable::get` returning `&DepImage::cur_rec` and `on_diverged` logs `AFR_DEP_DIVERGED` once.
  `serial` is the half's `t_in` value `v` from step 1.

### 3.5 Present (`hw_vkQueuePresentKHR`, after `begin_present`, before the handover / D2 split, no queue mutex)

1. **`decide_audit(f + 1, audit_every, afr->on(), audit_busy)`**: store the result in `AfrDev::next_audit`, which
   `end_present` only copies (critique 12). If AFR turns off before `end_present`, discard the prepared audit set
   explicitly. `end_present` skips the incomplete-run bookkeeping for audit frames.
2. Under `mu`, for each slot with policy `Transfer`: **`decide({cur, owner, next_exec, policy, when, copyable,
   owner_rendered})`**. Write `cur_after_always` back to `cur`. On `Transfer`, check **`transfer_skip`**; when it
   returns a reason, count it.
3. Slot reuse (P6.9): the copy-in that last read transport slot `i` is a `TicketRing` ticket. Use **`status`** /
   **`pin`**, and wait outside `mu`.
4. Record the copy-outs per last-write queue. The leading barrier's `srcStage` is ALL_COMMANDS and `srcAccess`
   MEMORY_WRITE (critique 1: name the source scope). Submit under that queue's mutex alone. Each submit takes its fence
   under the pool's `mu`: `nx = `**`TicketRing::take()`** (-1: fail the step). If `nx.must_wait`, wait outside the
   lock on that entry's fence (bounded), then under the lock **`retire(nx.prev)`**. Reset the fence only once
   **`resettable(idx)`**. While it is not, a waiter on the old ticket is still leaving `vkWaitForFences` on a fence
   that has already signalled: drop the lock, yield and check again. Then reset, **`commit(idx)`** and submit. A
   failure before the commit calls **`release(idx)`**; a failed submit after it calls **`retire(ticket)`**.
5. Reserve: under `tl_mu[r]`, `v = t_bridge_book[r].`**`reserve()`**. Then under `mu`, per image,
   **`reserve_pending(pending_in[r], job, v, from, slot, f + 1, cur.ver)`** (true means count `superseded`), and pin
   the image's lifetime for the job.
6. Outside every lock: `bridge.`**`push_wait(job, limit)`**.
7. `Ok`: under `mu`, call **`promote_pending`** for each image. `Full` or `Closed`: under `mu`, call
   **`revert_pending`** and unpin. Then under `tl_mu[r]`, call `complete(v)` and signal the returned value if it is
   non-zero. Then `AFR_DEP_FAIL step=ring` and `turn_off(DepTransfer)`.

### 3.6 Bridge thread

`pop_wait(job, 50 ms)`. Then, for each copy-out ticket of the job: under the pool's `mu`, **`pin`** (false: already
complete, no wait), and wait outside the lock on the entry's fence (50 ms slices; for B, check `b_usable()` before
each slice, inside `BSanctioned`). Then **`unpin`** and **`retire(ticket)`**. Then `xport::host_step`. On failure,
first, under `mu`, call **`bridge_failed(pending_in[to], job, ver_at_sched, cur, to)`** for each image: `Dropped`
(not claimed yet), `Poisoned` (claimed and being issued: the claimer's `finish_copyin` will claim nothing), `Cleared`
(already finished: the reader's bit is cleared) or `Kept` (a later write owns the bit). Mark the failure before
completing the value, so that a claimer released by the value finds the poison. Then, success or failure, under
`tl_mu[to]`, **`complete(job.v)`** once and signal the returned value (a second completion is ignored, departure 25,
but no path should rely on that). Finally, under `mu`, **`Lifetime::unpin`** each image (true means close the
channel).

### 3.7 Audit

- At `on_present` of f-1 when `next_audit` is set: under `mu`, build `AuditCand` in slot order. The tier is 0 when
  `match.rule >= 0` (or the default), 1 when `match.recon >= 0` with class persistent or unknown, and 2 otherwise.
  `skip` is `layout` (`mixed_dev`, `mixed_log`, or an `UNDEFINED` / `PREINITIALIZED` layout), `uncopyable`, or
  `undefined` (`Currency::undefined`, which `kSomeUndef` writes also set). Call **`select_audit_set(cands,
  audit_max_mb << 20, dd->audit_cursor)`**, store `next_cursor`, and count `skipped_cap` per image for the `cap` list.
- Coverage limit of `select_audit_set`: the round-robin pass reaches only images whose cost (both phases, about twice
  the aligned size) fits in what the first pass leaves. With a profile whose tier-0/1 images take about half of a
  small budget, a large unmatched image (a 57 MB history costs about 114 MB) may never fit. It is then never
  classified and no suggestion is made for it; it is reported as `skip=cap` on every audit and counted in
  `skipped_cap`. The audit-cap bench step must therefore assert `skip=cap` and the summary's `cap` list for such an
  image when `WDB_AFR_AUDIT_MAX_MB` is small, not a class. A larger budget, or a profile rule naming the image (tier
  0), makes it reachable.
- Pre phase: in the prelude (section 3.4, step 1). Post phase: in `on_present` of the audit frame. The backbuffer
  readback is done the way verify does it (critique 4): it takes the application's `pWaitSemaphores`, marks them
  consumed on A, and either waits for its fence (bounded) or signals a layer semaphore that the forwarded present waits
  for.
- Audit thread: per image and phase, **`compare_plan`**, then **`eq_of(res, ppm)`**, then **`classify(policy, pre,
  post, claim == kDevBoth)`**, **`AuditAgg::add`** and **`frame_result`**. Lines come from **`format_res`** (with
  **`locate`** for `first_diff`); the exit summary from **`format_summary`**, sorted by **`AuditAgg::rank`** (cap 256),
  and **`format_suggest`** for each image whose `suggest` is `transfer`, `transfer_always` or `discard`, printed as
  `AFR_PROFILE_SUGGEST <text>`.

## 4. Locks

Order: `aq_mutex(A queue)` -> `bq_mutex(B queue)` -> `KeyState::mu` -> `DepDev::mu` -> {`tl_mu[d]`, `Pool::mu`, the
`JobQueue`'s internal mutex}, all leaves. `ks.mu` and `mu` are never held together on the hot path (`image_created`
takes them one after the other).

Never held while waiting for a fence or a semaphore, while submitting, while calling `xport::host_step`, or in
`JobQueue::push_wait`: `DepDev::mu`, `KeyState::mu`. `tl_mu[d]` is held only across `TimelineBook::complete` /
`release_all` and the `vkSignalSemaphore` of the value they return, a host call that does not block. Its purpose is to
keep the signals in increasing order.

No prelude mutex is needed: claim-then-submit (critique 2, its first alternative) together with per-queue `t_in`
timelines makes concurrent preludes on two queues safe. The two-thread test in `test_afr_dep_logic.cpp` exercises this
protocol, and passes under ThreadSanitizer.

`AFR_DEP_INIT reason=` precedence (critique 8), first that applies: `profile_error`, `no_profile` (no `WDB_AFR_PROFILE`
while `WDB_AFR_AUDIT` is set: tracking on, transfers off), `afr_off`, `exec_both`, `no_timeline`, `no_transport`,
`internal`. Bench step 8.9 (vkcube, no profile, audit on) therefore expects `reason=no_profile`, not `no_timeline`.

## 5. What remains

Everything runtime: spec build-order steps 2 to 10, rewired as described above. In particular:

- `afr_logic.h`: `kCbReplicate = 8` (the next free bit after `kCbBIncomplete = 4`), `cb_runs_on` treating it like
  `kCbBoth`, `OffReason::DepTransfer` / `AuditMismatch` appended before `kCount`, with their `to_string` entries
  (critique 12). `route_for(..., audit_frame)`. These were not built here: `afr_logic.h` is shared with the lanes
  building tonight.
- `afr_dep.h` / `afr_dep.cpp` / `afr_audit.cpp`; knobs in `afr.cpp`; `CbEntry::dep`; `MDev::app_timeline`,
  `app_families`, `KeyState`; the codegen `dep` / `pre_destroy` directives (checked against the generated command list,
  P5 critique 11); the `FbExt` refactor through `fbext_get_or_make`, which never replaces an existing `FbExt`
  (critique 9); cap exemptions in `log.cpp`; `edit_swapchain_ci` adding `TRANSFER_SRC` under audit.
- `wdb_smoke` `afr_accum`, `afr_accum_rp`, `afr_accum_mq` (with H sampled on the async queue at the end of the frame,
  critique 1), and a resize step (critique 5). Bench steps 7.x and 8.x with the critique's corrected assertions: 7.3
  (critique 11); 8.6 with `submit_block_us_max`, plus 8.6b; an audit-cap step (critique 7); 8.9's reason (above). The
  bench environment is `WDB_TEST_MEM=shadow_cached`, as `test-afr-lavapipe.sh` sets it (critique 9).
- The `when=always` path in `decide` assumes the owner's invisible write is partial (C2). That is the conservative
  choice, but a `when=always` image whose owner did not hold it is then reported as diverged, not transferred. The
  audit shows this case. A profile option to declare full invisible writes was not built.
- Compilers: AppleClang (native, and under ASan / UBSan / TSan), GCC 12.2 (arm64 bookworm, `build-arm64-test.sh`), GCC 14
  (the lavapipe images) and GCC 10.3.0 in the sniper SDK container, the compiler the shipped layer is built with. With
  10.3 the three test sources, `main.cpp` and `wdb_profile_check.cpp` were compiled with `-std=c++20 -Wall -Wextra
  -Wpedantic -Wshadow -Wconversion` (no warnings), linked and run: 44 of 44 cases pass.
- The ctest `afr_profile_tool` runs in step 1 of every Docker lavapipe script (mirror, afr, hud, isolate, degrade),
  because they run the whole ctest. It is added only when CMake finds a Python 3 interpreter, so an image without
  python3 skips it rather than failing. The current images have python3.
- Critique 1 now rests on every tracked half-submit signalling its queue's `t_in` (section 3.4, steps 1 and 4).
  Nothing below the runtime can check that every submit path adds the signal (including `vkQueueSubmit` without
  timeline values and, if tracked, sparse binding). The `afr_accum_mq` scenario must exercise it.

## 6. First runtime cut (lane p6-sync, 2026-11-18)

Built: the profile-driven path only, wired more simply than section 3: `afr_depsync.{h,cpp}` (not `afr_dep.cpp`), transfers
at the present of the frame before an owner change, each step waited for on the CPU, through the transport's `dep` channels.
Of section 3 it uses `parse_profile`, `image_sig`, `match_image`; the rest of the pure core (`apply_log`, `decide`, `JoinBook`,
`TimelineBook`, `TicketRing`, `JobQueue`, `SlotTable`, the audit) is not called yet. What it does, its lines and every
departure: `docs/AFR.md` section 17. Results: the three dependency scenarios are correct under exec=owner pattern ab with
the profile and wrong without it (lavapipe bench step 19; the RTX 5080, one card as both devices), and afr_dep_mixed copies
nothing. Section 3.4-3.7 remain the plan for the overlapped (GPU-waited) version and the audit.

## 7. Second cut (lane p6-sync, 2026-11-18)

Built on the first cut, still CPU-ordered at the present (docs/AFR.md 17.5): `when=written` currency through the pure core's
`apply_write` / `decide` (wrapped as `written_decision`), fed by the recon's per-image write counters (`Tracker::write_seqs`)
instead of the per-event `apply_log` (the recon already applies every recording's log in submit order; a second log would
duplicate it); and the recon-driven selection under `WDB_AFR_DEPSYNC=auto`: candidates get the transport usage at creation,
channels at their first render write (a learning window of 8 presents), promotion on the recon classes persistent / cache /
uav, `AFR_DEP_AUTO_PROFILE` lines to freeze the result. Still open from sections 3.4-3.7 and 5: the bridge thread and GPU-side
waits, other queues before the copy-out (`afr_accum_mq`), the audit, per-subresource currency, `transfer_skip`'s family and
pending checks (no pending copy-ins exist in this cut).

## 8. The audit (lane p6-audit, 2026-11-18)

Section 3.7 is built in its own files, `src/layer/mirror/afr_audit.{h,cpp}` and `afr_audit_logic.h`, on top of the first
runtime cut (section 6); as built and measured: `docs/AFR.md` section 18. The readback reuses the dependency transfer's
channels and its `run_side` (one copy path: `dsync::audit_readback`). The shared files have additive hooks only:

- `afr.h`: `Options::audit_*`, `AfrDev::audit`, `AfrDev::audit_now`. `afr.cpp`: `audit::parse_options`,
  `audit::device_created` / `device_destroying`, `end_present` sets `audit_now` (owner A, not counted in `owner_forced_a`),
  `route_now` returns `Route::Mirror` while it is set.
- `afr_depsync.{h,cpp}`: `Img::audited` (audit-only images are tracked but never transferred: they are not `active`; at the join
  with section 7, `Img::xfer` became `!active`), `ImageDecision::audit / policy /
  when`, `device_created` makes the state for the audit without a profile, `image_precreate` asks `audit::wants`,
  `image_created` registers with `audit::image_registered`, `on_name` and `forget` call the audit, `audit_readback` (new).
- `memory.cpp`: `image_created` also for `dsd.audit`. `sync.cpp`: `audit::on_present` after `dsync::on_present`.
- `common/config.cpp`: the five knobs. `CMakeLists.txt`: the source and the test.

Departures from 3.7 (AFR.md 18.3): the pre phase is read at the present of f-1, the compare runs in the present call (no
audit thread), no backbuffer compare, no `WDB_AFR_AUDIT_ACTION`.

Joined with the second cut (section 7): an image can be both an auto candidate and an audit candidate. It then gets its
channels at creation (as an audit image) and stays an inactive candidate; a promotion reuses those channels and a dropped
learning image keeps them while the audit holds it. `audit_readback` reads only images the audit registered (`Img::audited`),
so auto candidates without channels are never touched. `AFR_DEP_INIT` carries both `depsync= currency=` and `audit=`.

## 9. The overlapped copy (DECISIONS ruling 57, lane w8-overlap, 2026-11-19)

`WDB_AFR_DEPSYNC_WAIT=gpu` (default `cpu`) is built in a narrower form than sections 3.4-3.6 lay out; `docs/AFR.md` 17.10 has the
mechanism, every resolve path and the measurements. Against this note:

- No per-queue `t_in` timelines, no `JoinBook` / `TimelineBook`, no pending copy-ins claimed by a reader's prelude, no bridge
  job ring. One timeline semaphore per device (the reader's copy-in waits for its value), one helper thread per device pair
  that waits for the copy-out, runs the host step and signals the value, and a ring of two jobs (back-pressure).
- The copy-in is submitted by the present itself, on the reader's half of the present queue, before any later submit of the
  application on that queue: queue order orders the application's next frame there, and no application submit info is
  edited (3.4 step 4's waits and signals on the application's batch are not needed). A submit on another queue of a device
  that a job in flight uses waits on the CPU until the job is resolved (in place of 3.4's `use_waits`).
- `xfer::record_consume_ahead` records the consume while the slot is still Producing (a `HOST_WRITE -> TRANSFER_READ` barrier
  first); `xfer::mark_consuming` moves it to Consuming after the host step.
- The pure parts: `afr_depsync_overlap.h` (knob, value book, ring, the resolve plan, the second-queue rule), tests
  `tests/unit/test_afr_depsync_overlap.cpp` (one of them drives present, helper and a second-queue submitter on three threads;
  the sanitizer bench runs it under ThreadSanitizer, and its step N.10 the layer itself).
- Lock order: `dsync::Dev::pool_mu` -> `Dev::job_mu` (a leaf); the helper takes `job_mu` only, never a queue mutex.
