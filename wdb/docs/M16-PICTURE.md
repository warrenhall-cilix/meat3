# M16-PICTURE: the brightness (layer round 16, lane "pic"), 2026-11-25

Mac only: no ssh, no hardware, no script under `driver/scripts` or `pairmode/scripts` run (only read), the Mesa tree only read, no Docker.
Branch **w16-pic** from 6d8e265 in `scratchpad/wt16/pic` (this report is also committed there as `wdb/docs/M16-PICTURE.md`, because
`wdb/dist/` is git-ignored). Classes: **MEASURED** (file and field), **READ FROM CODE** (file:line), **DERIVED** (arithmetic shown),
**GUESS**. No frame-rate predictions. Short paths: `layer/` = `scratchpad/wt16/pic/wdb/src/layer/pair/` (6d8e265 unless said),
`mesa/` = `scratchpad/mesa/src/src/` (0ea2704), `dryl` = `logs/6/cp77l/l-pic-dryl-2/wdb/layer-Cyberpunk2077.exe-3483018.log`,
`runs/` = `logs/6/cp77l/`. My scripts: `scratchpad/m16/lists.py`, `scratchpad/m16/freq.py`.

## 0. In short

1. **The lead's reading of the d8 run is wrong in one point (READ FROM CODE + MEASURED).** `WDB_PAIR_BIG_DISPATCHES=8` did NOT put "lists with
   fewer than 8 dispatches" on the owner. The size rule needs timestamps to call a list big (`is_big`, layer/pair_logic.h:300-303, the same
   in the pinned 5e1e100 at :292-295; the run's PAIR_INIT says `big=d8w0t1`, MEASURED `runs/l-pic-abm-d8-2/wdb/*.log`). So under d8 the owner
   got every conflict list with fewer than 8 dispatches **or without timestamps**: the two 5-dispatch lists (G5) AND the two 20-dispatch
   lists without timestamps (G20). All three owner_small runs had G5 and G20 owner-only; that is the set that holds both the brightness and
   the text. Which of the two groups holds which is **not known** and can be found **without a build**: `WDB_PAIR_BIG_TS=0` (G5 alone on the
   owner) and `WDB_PAIR_BIG_DISPATCHES=1` with timestamps required (G20 alone on the owner) are both accepted by the scripts in mode abm today
   (READ FROM CODE, section 5).
2. **The lists left whole in the split configuration are not the small lists (DERIVED).** In `dryl`, every second from frame 2481 to 9086 the
   count `why_driver` grows by exactly the number of frames (1.000 a frame): that is the one compute-queue conflict list (signature f18c...,
   queue 3 = family 1, 10 dispatches, 16 readbacks; reason slot 4 = "not of the graphics queue family"), 1.000 a frame in PAIR_LISTS. The rest
   (`why_unanchored`, 0.29 a frame, in bursts) are non-conflict lists on queues 0 and 1. G5 and G20 are graphics-queue lists and are SPLIT.
   The lead's proposal (act on "the lists left whole") would therefore not touch G5 / G20 in the split configuration. The knobs below act at
   placement, before the split, on any selected conflict list.
3. **X (two writers of a transfer readback) is weakened by the split data; it is not excluded (DERIVED, cross-build).** In a split list the
   transfers into host-visible memory are OWNER-class (the other card skips them), but the buffer-writing dispatches are BOTH-class (the other
   card runs them). The split configuration is still bright (57.0, 93.5). If G5/G20 hold the cause, a transfer readback cannot be it there;
   what remains on the other card is its buffer-writing dispatches: Y, or **X'** = the same dispatches STORING into host-visible memory (every
   conflict list binds host-visible storage buffers with a writing pipeline: flags `hvset+bufw_bind`, MEASURED). Caveats: the abm runs are on
   the pinned build / prefix-v8, the split runs on 6d8e265 / prefix-v11b; n = 1-2 grabs per configuration; the brightness is unstable.
4. **Under the kernel order card B's write usually lands last in BOTH kinds of frame (READ FROM CODE).** The driver submits a both-card
   batch card B first, then card A (mesa/amd/vulkan/winsys/amdgpu/radv_amdgpu_cs.c:2257), and card B's job waits for card A's EARLIER jobs
   (INTERFACE.md 5), not for card A's job of the same batch. So the two copies run concurrently; card B's starts only after all of card A's
   earlier work, so it normally ends later (GUESS for "normally": no measurement of the per-card end times exists). Frame owned by A: the
   non-owner (B) normally writes last, the processor reads B's value. Frame owned by B: the owner (B) writes last, the right value.
5. Built on w16-pic (section 6): `WDB_PAIR_CF_OTHER=full|twin|twinhv|nohv`, `WDB_PAIR_CF_OTHER_MAX` / `_MIN` (dispatch range),
   `WDB_PAIR_CF_OTHER_TS=any|ts|nots`, all off by default; counter line `PAIR_CFOTHER` with five must-be-zero counters. `twin` is the
   placement owner_small already makes, with a selection that can pick G5, G20 or the compute list alone; `twinhv` adds the readbacks to
   the twin (X without X' / Y); `nohv` = split with every pipeline BOTH (X absent, X' / Y present). Native unit tests: 6 new cases pass,
   the 74 existing pair cases and 21 config cases pass; every pair .cpp compiles with -Wall -Wextra -Werror. Docker / lavapipe bench: **not
   run: disk** (round rule); bench 40.19 written, not run.
6. **First machine runs need no build** (section 7, A1 / A2): the pinned build's owner_small with `WDB_PAIR_BIG_TS=0,WDB_PAIR_BIG_DISPATCHES=8`
   (G5 alone owner-only) and with `WDB_PAIR_BIG_DISPATCHES=1` (G20 alone owner-only). If brightness and text fall into different groups,
   `twin` on the brightness group is a fix candidate for the split build; if both fall into one group, list-level placement cannot fix the
   picture and the next step is per-pipeline (section 8).

## 1. Part 1a: what the OTHER card executes (READ FROM CODE)

Placement table: layer/pair_logic.h:477-533 (`place_cb_base`). A conflict is "ruling-60 buffer writes AND a non-timestamp side effect"
(:490-494). Cyberpunk's conflict lists all carry `render+bufw_bind+xfer+hvdst+hvset` (+`ts` for most), no query begin/end, no event, no
marker, no GPU wait, no query-result read (`qread` / `gpuwait` would be printed: layer/pair_diag.cpp:79; MEASURED in all 64 PAIR_LIST
lines of `dryl`, run with WDB_PAIR_SPLIT=1, under which `kPcQRead` is set: layer/pair_cmd.cpp:848). So their host-visible writes are
**buffer / image-to-buffer copies** (and possibly shader stores), never `vkCmdCopyQueryPoolResults`.

| case | what the other card runs | where |
|---|---|---|
| (i) conflict list, `WDB_PAIR_CONFLICT=all`, split off | **every command of the list**: one both-card batch, no owner structure; every draw, dispatch, copy (readbacks included), timestamp, reset, barrier | `cf_both` = conflict && all-like && no event (pair_logic.h:498-500); `both_wanted && !single` -> `Run::Both` (:501-512); INTERFACE.md 2.9: "Every command runs (1 on every card) for a batch without the structure" |
| (ii) split list (graphics queue, driver said split, `WDB_PAIR_SPLIT=1`) | **BOTH-class work**: draws / dispatches of pipelines the layer says may write a buffer (`split_pipes`, pair_obj.cpp:326-337: OWNER only when neither `kPipeWrites` nor `kPipeClassW`); copies / fills / updates into device-local buffers; copies, blits, resolves, clears, buffer-to-image into device-local images outside a render scope; structure work; under `WDB_PAIR_QP_TS=1` every command on a TIMESTAMP pool (writes, resets, result copies); and RADV's own work outside the classed commands (barriers, layout transitions, decompressions, end-of-rendering resolves) and every state packet. **Skipped** (OWNER-class): draws / dispatches of non-buffer-writing pipelines, copies into host-visible buffers or images (the readbacks), other query commands, `vkCmdClearAttachments`, transfers into swapchain images, markers | `split_npc` pair_logic.h:1019-1034; INTERFACE.md 2.9 "What is OWNER" / "How it is skipped"; COND_EXEC around CP-DMA copies: radv_pair_split.c:330-349 |
| (iii) list left whole in split mode (`split_decide` != Split) | the same as (i): everything | pair_logic.h:1075-1088; the batch has no `VkPairOwnerInfoWDB` (pair_submit.cpp:405 `pl.split` false) |
| (iv) conflict on its owner only (`owner_small` small, `owner`, or `owner_big` big) | **its twin**, as for any owner-placed list | `sized_owner` pair_logic.h:496-497 -> not `cf_both` -> `single` -> `Run::Owner, twin = true` (:514-518); the twin is submitted to the other card (pair_submit.cpp:613-615) |

**(iv) in detail: the twin** (layer/pair_cmd.cpp:24-31, recorded at record time with the application's arguments, outside a render scope
only):
- carried: pipeline barriers (`PAIR_BARRIER` :1139-1151: the layout changes); copies, fills and updates into DEVICE-LOCAL buffers
  (`PAIR_XFER` :1069-1083 via `xfer_to` :118-130: Twin unless the destination is host-visible / unknown / unbound); copies, blits,
  resolves, clears and buffer-to-image copies into device-local images (:1084-1107); image-to-buffer copies into device-local buffers
  (`PAIR_I2B` :1113-1131); `vkCmdWaitEvents*` replayed as a pipeline barrier (:857-891); legacy render passes replayed EMPTY (their
  attachment layout transitions, :659-690); executed secondaries' twins (:386-397);
- NOT carried: draws and dispatches (not intercepted at all, :4-5), pipeline / descriptor binds, `vkCmdClearAttachments`, every
  transfer into host-visible memory (the readbacks) or a swapchain image (:26-27, :120-127), queries, timestamps, events, markers (:28),
  query-result copies (:836).
- So the other card gets the uploads into device-local memory and the layout changes, and **none of the list's shader work**. Every
  device-local buffer or image the list's draws and dispatches write keeps, on the other card, whatever that card last wrote there.

## 2. Part 1b: the lists (MEASURED `dryl`, card B idle, split on, DRY; my `lists.py` / `freq.py`)

PAIR_LIST logs the first 64 conflict signatures with their flags; PAIR_LISTS gives per-signature counts per period (only the top 16 per
line, layer/pair_diag.cpp:1532-1544). Frequency below = mean of the last 60 periodic PAIR_LISTS lines (`freq.py dryl 60`). The signature
is not stable across runs (the big list is d305aa5b... in M2-DIAG's l2-dg1 and 5e9c66e8... here, same shape): lists are matched by shape.

| group | signature(s) | queue | draws | dispatches | flags | readbacks (hv) | per frame |
|---|---|---|---|---|---|---|---|
| **G5** (fewer than 8 dispatches, timestamps) | eacc2632b823c51f / 06f12989269cdefd | 2 (graphics) | 1 / 0 | 5 / 5 | render+**ts**+bufw_bind+xfer+hvdst+hvset | 10 x 4 MiB | 0.505 + 0.495 = **1.00** |
| rare, 1 dispatch | d78ae2862850e46a (29672 draws), 0e8649deb819e8ce | 2 | 29672 / 0 | 1 / 1 | no ts | 5 | about 0.002 each |
| **G20** (no timestamps) | 1d2daec4d0361fff / f5761923cff97953 | 2 | 30 / 31 | 20 / 20 | render+bufw_bind+xfer+hvdst+hvset | 4 / 5 | 0.553 + 0.444 = **1.00** |
| compute list | f18c2d2b724b7fa3 | **3** (family 1) | 0 | 10 | +ts | 16 x 16 MiB | **1.000** |
| big list and its 8-dispatch variants | 5e9c66e8..., 2a4c2b49..., c92896b1..., ~40 variants with 8 dispatches | 2 | 16-128 | 8-350 | +ts | 4-5 | 0.47 + 0.36 + 0.12 + ~0.4 tail |
| sum of all conflict lists | | | | | | | 4.84 |

Lists with fewer than 8 dispatches: **G5** (plus two 1-dispatch signatures seen a few times a run). Under the pinned build's d8 rule the
owner also got **G20** (no timestamps) and the rare 1-dispatch lists: big = timestamps AND dispatches >= 8 (READ FROM CODE above), so
owner-only per frame = G5 + G20 = about 2.0 here; PIC-RUNS's 1.76 (pinned build, whole launch) fits (DERIVED: G5 1.00 + G20 1.00 in this
window; whole-launch averages are lower because loading and menus have fewer).

**Which lists are left whole in the split configuration, and why** (PAIR_SUBLIST, READ FROM CODE for the meaning):
- `why_<reason>` counts the both-card lists in frames whose `split_decide` answer was that reason (pair_submit.cpp:403-404; order of the
  tests pair_logic.h:1075-1088: Loading, not both, unknown, exec_both, **unanchored**, event, gpuwait, accel, noinfo, **driver**, qpool).
  `why_unanchored`: the submit had no producer edge on another queue, so its frame is the counter (pair_sync.h:1162-1190) and its owner a
  guess (Q4); tested BEFORE the driver's answer. `why_driver`: the driver's `vkGetCommandBufferPairInfoWDB` said not split.
- `reasons=r1,...,r9` = the driver's `notSplitReason` totals over EVERY command buffer submitted in a frame, one-card lists included
  (pair_submit.cpp:344-347, printed pair_device.cpp:839-842): 1 simultaneous use, 2 a non-occlusion query, 3 secondary or executes
  secondaries, **4 not of the graphics queue family**, 5 not paired, **6 no OWNER-class command was recorded** (no predicated draw /
  dispatch and no COND_EXEC block: radv_pair_split.c:228-231 with :278 / :347), 7 no memory, 8 gang, 9 test. `dryl`: 0,0,0,50530,0,110070,0,0,0.
- **why_driver is exactly 1.000 a frame**: in each of the 73 periodic PAIR_SUBLIST lines from frame 2481 to 9086 the increase of
  `why_driver` equals the increase of `frames` (e.g. 3105 -> 3178: +73 / +73; 7458 -> 7549: +91 / +91) (DERIVED). The only conflict list at
  exactly 1.000 a frame is f18c on queue 3 = family 1 (PAIR_XQ q=3 family=1), i.e. reason 4. **why_driver = the compute list f18c.**
- **why_unanchored** over the same frames: 3970 - 2082 = 1888 in 6605 frames = 0.29 a frame, in bursts (up to 3 a frame around frames
  7458-8249) (DERIVED). PAIR_XQ: q=0 `both_unanchored=2484` + q=1 `both_unanchored=1486` = 3970 = `why_unanchored` (MEASURED); no PAIR_LIST
  line is on queue 0 or 1, so these are **not conflict lists** (both cards because unanchored and not single-card, pair_logic.h:502); GPU
  time 0.008 ms a frame (PAIR_SPLITTIME `unanchored=0.008/0.44`).
- The lead's 1.38 / 0.82 / 0.56 are whole-launch averages of the two-card runs (loading, menus and the results screen included).
- **Not the same lists**: G5 and G20 are graphics-queue lists that split; the whole ones are f18c (compute queue) and non-conflict unanchored
  lists.

## 3. Part 1c: why the counter text garbles under owner_small

- What the other card lacks for an owner-only conflict list is exactly its shader work (1a (iv)): every device-local buffer or image its
  draws and dispatches write stays at that card's older contents. Conflict lists bind writing pipelines whose writable bindless bindings
  reach 28-53 buffers, almost all device-local (M2-DIAG.md section 2, MEASURED there). That is ruling 60's reason to run buffer writers on
  both cards.
- So the text needs **device-local results of the draws / dispatches of G5 or G20** on the card that draws the next frames (READ FROM CODE for
  "lacks"; WHICH buffer and WHICH list is a GUESS: e.g. glyph quads / text vertices or indirect arguments written by a dispatch). Not the
  uploads (they ARE in the twin) and not the readbacks (the other card never needs host-visible results: the processor reads them).
- Data: all three abm runs garbled (d30, d15, d8: the common owner-only set is G5 + G20, DERIVED in section 2); right whenever G5 and G20 ran
  on both cards (abs, lkf-ts2, lkf-off; MEASURED PIC-RUNS). M3 saw the same with abx (every conflict owner-only).
- **Stays a guess**: which list (G5 or G20) and which buffer. The two buildless runs of section 5 separate the lists.

## 4. Part 1d: the two mechanisms (and a third)

| | X: two writers of a transfer readback | X': two writers by shader stores into host-visible buffers | Y: the other card's both-class dispatches compute persistent device-local state from its own stale / aliased images |
|---|---|---|---|
| present under abs (all, split off) | yes | yes | yes |
| present under owner_small / owner (abm, abx) | no (owner only) | no | no |
| present in a SPLIT list (G5, G20 in the split configuration) | **no**: readbacks are OWNER-class (pair_logic.h:1021-1023) | **yes**: buffer-writing pipelines are BOTH-class | **yes** for state written by buffer-writing pipelines; no for state written only by non-buffer-writing (image) pipelines |
| present in the whole list f18c (split configuration) | yes | yes | yes |
| fits "abs bright, abm right" | yes | yes | yes |
| fits "split configuration bright" | only through f18c, which ran on both cards in the right-brightness d8 run (cross-build) | yes | yes |
| predicts a frame-to-frame alternation | yes: the processor reads B's value for A-owned frames and B's (owner's) value for B-owned frames (0.4) | yes (same writer order) | not necessarily (each card pollutes its own state in the other card's frames: symmetric) |

Supports / excludes:
- X: supported by abs vs abm (MEASURED); weakened by the split runs (bright with G5 / G20 readbacks owner-only; DERIVED, cross-build); the
  1.44-1.48 frame-to-frame band ratio (REVIEW-P16 2.3 #2) fits it.
- X': fits every run; the layer cannot see whether a shader really stores into the host-visible buffers it can reach (bindless, an upper
  bound: pair_logic.h:229-232). GUESS: in Direct3D 12 a UAV on a host-visible heap needs a CUSTOM heap; whether this game has one is unknown.
- Y: fits every run except that it does not by itself predict the alternation.
- The alternation was seen in the split configuration too (ts-2's band ratio 1.48, MEASURED REVIEW-P16 2.1), where X is absent for split
  lists: so either the cause is X' / Y, or f18c (X present) matters after all.

**The measurements that separate them** (knobs of section 6; machine runs section 7):
- **X vs (X' or Y)**: `twinhv` = the other card runs the twin PLUS the list's copies into host-visible buffers (X present, no shader work, so
  no X' and no Y). Bright -> X suffices. Right brightness -> X is not needed; the cause is the shader work (X' or Y).
- **The same from the other side**: `nohv` = split with every pipeline BOTH-class: the other card runs all draws and dispatches but none of the
  readbacks (X absent, X' and Y present). Bright -> X' or Y.
- **X' vs Y**: no layer knob separates them (both come from the same dispatches); see section 8. The fix route is the same for both (keep the
  polluting work off the other card while it still gets what the text needs), which is why the list bisection (section 5) comes first.

## 5. Which of the existing knobs already express the bisection (READ FROM CODE; no build)

- `WDB_PAIR_CONFLICT=owner_small` puts a conflict on its owner when it is NOT big; big = (timestamps, unless `WDB_PAIR_BIG_TS=0`) AND
  dispatches >= `WDB_PAIR_BIG_DISPATCHES` (pair_logic.h:300-303, :496-497).
  - `WDB_PAIR_BIG_TS=0, WDB_PAIR_BIG_DISPATCHES=8`: big = 8 or more dispatches. Owner-only = G5 and the rare 1-dispatch lists; G20, f18c and
    the big lists on both cards.
  - `WDB_PAIR_BIG_DISPATCHES=1` (timestamps required): big = has timestamps. Owner-only = every conflict list WITHOUT timestamps = G20 and
    the rare no-timestamp lists; G5, f18c and the big lists on both cards.
- The scripts accept both in mode abm: cp77-l.sh:225 and cp77l-remote.sh:557-559 take `WDB_PAIR_BIG_(DISPATCHES|DRAWS)=<digits>` and
  `WDB_PAIR_BIG_TS=<0|1>` in modes abb / abm / dryb / drym; the PAIR_INIT expectation is built from them (cp77l-remote.sh:292,
  `d${BIGD}w${BIGW}t${BIGT}`). abm on prefix-v8 with the pinned build is what pic-abm-d8 ran (logs/14/lead-pic-abm-d8.log line 1).
  (I did not run either script: reading only.)

## 6. Part 2: what was built (branch w16-pic; commits b83b20b report part 1, bae41f9 layer, 6b6dbd0 unit tests, 6ee3a84 bench 40.19, d9fcbed docs)

New file `src/layer/pair/pair_cfother.h` (pure logic) and `tests/unit/test_pair_cfother.cpp`; small local edits elsewhere:

| file | edit |
|---|---|
| `pair_cfother.h` (new) | `CfOther`, `CfTs`, `CfOtherCfg`, `kCfBlock`, `cf_candidate`, `cf_decide`, `cf_apply`, `cf_pipe_class`, `cf_npc`, `cf_hv_to_twin`, `CfoCounters` |
| `pair_state.h` | include; `PCb::cfo_hv_in / cfo_hv_out` (reset per recording); `PInst::cfo, cfo_bad`; `PDev::cfo, cfo_hv, cfo_nohv, cfoc` |
| `pair_device.cpp` | knob parsing (after WDB_PAIR_GPUWAIT_B); the device decision after the split state is known (refusals as PAIR_KNOB); one `PAIR_CFOTHER why=init` line; `cfo_log` (PAIR_CFOTHER with every PAIR_STATS) |
| `pair_submit.cpp` | `cfo_place` (after `place_cb` and the GPUWAIT_B block, BEFORE `split_place`) and `cfo_after` (counts, must-be-zero checks) in `place_batch` |
| `pair_cmd.cpp` | `Cb::hv_twin` (twinhv); one `else if` in `PAIR_XFER` and `PAIR_I2B`; `Cb::cls` passes `split_npc`'s class through `cf_npc` |
| `pair_obj.cpp` | `split_pipes` passes the class through `cf_pipe_class` (counts `nohv_pipes`) |
| `config.cpp` | four knobs registered |
| `CMakeLists.txt` | the new unit test file in `wdb_mirror_tests` |
| `scripts/test-afr-lavapipe.sh` | sub-step 40.19 (written, not run) |
| `docs/PAIR_LOG_FORMAT.md`, `README.md` | round-16 section, two knob rows |

### 6.1 The values (READ FROM CODE, my code)

| value | what the card that does not own the frame runs for a selected list | lists it acts on |
|---|---|---|
| `full` (default) | as today: the whole list, or its split | - |
| `twin` | the list's twin: barriers, transfers into device-local buffers and images, empty legacy render passes; never a draw, dispatch, readback, query, timestamp, event or marker (1a (iv)) | event-free conflicts `all` places on both cards in frames (`cf_candidate`), selected by `_MAX` / `_MIN` / `_TS`; applied BEFORE the split decision, so in the split configuration it acts on split lists too (the improvement over the proposal, 0.2) |
| `twinhv` | the twin plus the list's copies into host-visible BUFFERS (`vkCmdCopyBuffer*`, `vkCmdFillBuffer`, `vkCmdUpdateBuffer`, `vkCmdCopyImageToBuffer*`) recorded outside a render scope after a buffer-writing pipeline was bound in the recording (`cf_hv_to_twin`). Not: query-result copies (a WAIT copy in a twin could wait for a write only the owner makes), copies into host-visible images, copies whose destination the layer does not know. Each copy left out is counted (`hv_out_treated_f`) | as twin |
| `nohv` | with `WDB_PAIR_SPLIT=1` active: every pipeline is handed BOTH and `vkCmdClearAttachments` BOTH, so in a split list the other card runs every draw and dispatch and skips only the OWNER-class non-pipeline commands: copies into host-visible memory (the readbacks), query commands of non-timestamp pools, timestamps unless `WDB_PAIR_QP_TS=1`, swapchain / host-visible image transfers, markers. `_MAX / _MIN / _TS` do not apply (the class belongs to the pipeline, set once at creation: INTERFACE.md 2.9) | every split list; lists the driver does not split (f18c: compute queue) stay whole, counted by PAIR_SUBLIST `why_driver` |

**The lead's proposal and where I differ (why):**
- **Scope**: the proposal acts on "the lists left whole" in split mode. Those are f18c and non-conflict unanchored lists (2), not G5 / G20.
  The knob acts at placement on any selected candidate, split or not; to act on f18c alone use `_MIN=9 _MAX=12` (unit-tested).
- **nohv as a re-recorded copy**: not possible at a reasonable size. The layer does not intercept draws, dispatches, binds, dynamic state
  or push constants (pair_cmd.cpp:4-5), so it cannot re-record a list; intercepting them all would put a hook on every draw of every frame.
  The driver already has the mechanism (the split predicate skips OWNER-class CP packets, INTERFACE.md 2.9), so nohv = the split with
  every pipeline BOTH. Cost: the split's gain on those lists is gone (it is a measurement value).
- **twinhv** is new: it is the clean "X without X' / Y" arm; nohv is "X' / Y without X".
- **Unanchored lists' owner**: the rule exists already and I keep it: `owner = frame_owner(pattern, frame)` with `frame` = the frame counter
  (presents made so far) at the submit when the submit has no producer edge (pair_sync.h:1162-1190, pair_submit.cpp:1430-1437); counted
  `unanch_f`. In the game: no conflict list is on queue 0 or 1 (MEASURED: every PAIR_LIST line is q=2 or q=3) and queue 3 had 2 unanchored
  submits in the whole dryl run (PAIR_XQ q=3 `unanchored=2`), so about 0 a frame is expected (DERIVED).
- **Timestamps** in a treated list stay with the owner (as in owner_small and as in every single-card timestamp list today); a twin that
  also carried timestamps would need a second twin per command buffer (the twin is shared with every owner-placed list): not built.

### 6.2 With the knobs unset nothing changes (READ FROM CODE)

- Placement: `place_batch` evaluates `cf_places(pd.cfo.mode)` (one compare of a value set at vkCreateDevice) per command buffer per
  submit; `cfo_place` / `cfo_after` are not called. `pd.cfo_hv` is false, so the second test is false.
- Recording: `PAIR_XFER` / `PAIR_I2B` gain `else if (... && c.h.pd->cfo_hv)`: evaluated only for a transfer that is NOT twin-class (a
  host-visible / swapchain destination, or inside a render scope); one bool read. `Cb::cls` passes the class through `cf_npc`, which is
  only reached inside `if (pd.split_on())` and is one bool test. No lock, no allocation, no clock read; nothing on draws or dispatches.
- Pipelines: `cf_pipe_class(false, cls) == cls` (unit-tested), once per pipeline creation.
- Dispatch counting: installed only when twin / twinhv with `_MAX` or `_MIN` is used (`count_work`), or as before under owner_big /
  owner_small.
- Logs: `PAIR_CFOTHER` only when the knob is used; `PAIR_INIT` unchanged.
- Memory: `PCb` gains two `uint32_t` zeroed per recording (in `reset_recording`, beside the existing resets).
- Unit test "exhaustive": for 2^15 flag combinations x owner x unanchored x twin_ok, `full` and `nohv` never treat a list.

### 6.3 The completion rules of rounds 11-13 (REVIEW-L12 / L13; tests10.sh lsplit2)

What the game must see completed: query slots it copies (with or without WAIT), events, fences and semaphores.

- **twin / twinhv**
  - Events, GPU-side waits (WAIT copies, `vkCmdWaitEvents*`), non-timestamp queries, query-result reads, markers, structure work,
    transform feedback, descriptor buffers, unknown secondaries: such a list is left alone (`left_block_f`; `mz_block` must be 0). Events
    in a conflict are already kept on the owner by `all`.
  - Timestamps of a treated list: reset and written by its owner only, the other card runs none of its query commands (the twin carries
    none: pair_cmd.cpp:28). The REVIEW-L12 hang needs a card whose reset of a slot lands after the only write of it; the other card makes no
    reset in such a list, so this list adds none. Its owner's resets and writes are in recording order on one ring.
  - A WAIT copy of those slots elsewhere (the M14 resolve list): it waits for a write submitted EARLIER in application order. If it runs on
    card A and the write was card B's, card A waits for card B's job, and card B's job waits only for card A's work submitted before it (not
    for this later copy): no cycle, a stall at most (the M14 situation of today).
  - The same mixture exists today: single-card lists with timestamps run on the owner only while split / whole lists write the same kind
    of pools on both cards. `cbs_ts` - `ts_both` = 259693 - 26438 = 233255 owner-placed timestamp lists in 9086 frames, about 25.7 a frame
    (DERIVED from dryl PAIR_STATS; whole launch).
  - Remaining assumption (GUESS, supported): vkd3d-proton resets a timestamp slot in the same list that writes it. Support: the game's
    resets equal its timestamps (MACHINE-A2 SEGMODEL `ts=17.8 query=17.8`, M9-SPLIT.md 13.2). If it were false, today's proven
    configuration would have the same exposure through its 25.7 owner-only timestamp lists a frame.
  - Fences and semaphores: a treated list becomes an owner-placed list. `plan_batch` and the sync plans handle it exactly as every
    owner-placed list (signals on the last driver batch of the application batch, the twin batch a planned batch, owed waits). That is the
    owner_small path that ran 4 + 2 two-card launches clean (PIC-RUNS, M3).
  - Split mode: a treated list is not on both cards, so `split_decide` returns NotBoth (unit-tested). The pool rule then sees it as a
    one-card list, as every owner-placed list (`qp_last1`, counted).
  - twinhv's extra commands are buffer copies into host-visible memory: no wait, no query, no event.
- **nohv**: the classes of query, timestamp, event and marker commands are unchanged (`cf_npc` changes only ClearAttachments,
  unit-tested). `split_decide` and the pool rule run unchanged, so lists with events or GPU waits stay whole and the per-pool sequences are
  those of round 13. What changes is only which DRAWS / DISPATCHES the other card runs: more of them, all of which it also runs in `full`.
- **full**: unchanged.

### 6.4 Safety on card B, per value

| value | GPU fault | GPU hang | wrong picture |
|---|---|---|---|
| full | as today | as today | as today (the brightness) |
| twin | possible in principle: later both-card work on card B reads device-local buffers the treated list wrote only on the owner (ruling 60's staleness). A stale value used as an index, an indirect count or an address could read out of range (GUESS: a VM fault on card B). Precedent: the same placement ran on the cards in abm (3 configurations, all PASS, kernel clean: PIC-RUNS) and abx / abm1 (rounds 2-3); a selection narrower than d8 makes FEWER lists owner-only than those runs | none added: no wait is placed in a twin and the twin carries no query (6.3) | yes, expected: the counter text garbled when G5 + G20 were owner-only (MEASURED); whether a narrower selection keeps it right is what A1 / A2 / B1 measure |
| twinhv | as twin. The extra copies read buffers / images that exist on card B and write shared system memory: no fault (GUESS for an image whose layout changed inside a render scope, which the twin does not replay: wrong data, not a fault) | none added (copies carry no wait) | as twin, plus the readbacks of the treated lists written by both cards (X), by intent |
| nohv | none added: card B runs a subset of what it runs under `full` (every draw and dispatch of the split list, minus OWNER-class non-pipeline commands) | none added: query / event classes unchanged; the predicate path is the one proven in the lsplit scenes and the 153-fps runs | the readbacks of split lists by the owner only (as the default split); X' / Y as under full |

What only the hardware can prove: that the predicate skips exactly the OWNER-class CP packets when every pipeline is BOTH (nohv: our
lsplit scenes with the knob); that no treated list's stale buffer faults card B (the dry counts cannot); the picture.

## 7. Proposed machine runs (the lead runs them through the reviewed scripts; I ran none)

**Phase A, no build** (pinned build, prefix-v8, mode abm; the abm gates as pic-abm-d8; the abs control can be today's l-pic-abs-2):
```
CP77L_CONFIRM="tester-present owner-go pic-abm-t0d8" CP77L_LAYER_EXTRA=WDB_PAIR_BIG_TS=0,WDB_PAIR_BIG_DISPATCHES=8 ./cp77-l.sh pic-abm-t0d8 ultra 60,0 abm prefix-v8
CP77L_CONFIRM="tester-present owner-go pic-abm-t1d1" CP77L_LAYER_EXTRA=WDB_PAIR_BIG_DISPATCHES=1 ./cp77-l.sh pic-abm-t1d1 ultra 60,0 abm prefix-v8
```
Check first: PAIR_INIT `big=d8w0t0` / `big=d1w0t1`; RESULT "layer round 3" small owner ~1.0 a frame in each (G5 alone / G20 alone);
kernel clean.

| A1 (G5 owner-only) | A2 (G20 owner-only) | reading |
|---|---|---|
| brightness right, text right | bright, text garbled | G5 holds the brightness, G20 the text: `twin` with `_MAX=8` is a fix candidate (B1) |
| bright, text garbled | brightness right, text right | the reverse: `twin` with `_TS=nots` is the candidate |
| right, garbled | bright, right | G5 holds both: list placement cannot fix it; section 8 |
| bright, right | right, garbled | G20 holds both: section 8 |
| right, right | right, right | either group alone suffices for the brightness and the text needs both owner-only to break: B1 with either |

**Phase B, the w16-pic build** (after the merge into w14-pair, a re-pin of PIN_SPLIT_LAYER, and the scripts letting
`WDB_PAIR_CF_OTHER`, `_MAX`, `_MIN`, `_TS` through; a new pin re-gates the proven two-card launch (REVIEW-P16 2.4): that cost is the
lead's to weigh). The proven configuration (`WDB_PAIR_SPLIT=1 WDB_PAIR_SHOW_DEFAULTS=0 WDB_PAIR_QP_TS=1`, abs, prefix-v11b) plus:

1. **B0 dry (card B idle)**, `WDB_PAIR_DRY=1 WDB_PAIR_DIAG_LISTS=1` and the selection from A (say `twin`, `_MAX=8`). Must be: `PAIR_CFOTHER`
   `mz_hv_other=mz_block=mz_both=mz_split=mz_off=0`, `left_block_f=0`, `left_twinbad_f=0`, `unanch_f` about 0; `treated_f` about 1.0 (G5) and
   PAIR_STATS `conflict` about 1.0 a frame; PAIR_SUBLIST `qp_mix=0 qp_stop=0`, `split_f` lower by about 1.0. The same with `twinhv`:
   additionally `hv_lists_f` about `treated_f` and `hv_out_treated_f` 0 (else part of X is missing: report it). The same with `nohv`:
   `nohv_pipes` > 0, PAIR_SUBLIST `split_f` about 3.2 (G5, G20 and the big list still split: they have readbacks), `qp_mix=0`.
2. **B1** two cards, the selection with `twin`: brightness and text (the fix candidate).
3. **B2** the same with `twinhv`: **brightness right -> X is not the cause (X' or Y); bright -> X suffices.**
4. **B3** `nohv`: **bright -> X' or Y in the same build (the cross-build caveat of 0.3 gone); right -> X, through a list the default split
   leaves to both cards' readbacks (f18c, or the QP_TS timestamp copies).**
5. **B4** the control in the same session: the proven configuration unchanged.

The brightness reading as PIC-RUNS (first grab, t about 32 s, one-card range 41.4-45.3); with n = 1 per arm and an unstable exposure, a
second launch per arm before any conclusion. Text: the counter in both grabs.

## 8. If brightness and text are in the same list (not built)

- X' and Y both come from the other card's dispatches; no list-level knob separates them, and the layer cannot make one card's stores into
  shared memory disappear.
- Per-pipeline placement exists in the driver: a pipeline handed OWNER is skipped by the other card in a split list (INTERFACE.md 2.9).
  A next round could:
  - hash each compute pipeline's SPIR-V at creation (a stable identity across runs, unlike the list signatures);
  - print those hashes per conflict list under `WDB_PAIR_DIAG_LISTS`;
  - add `WDB_PAIR_PIPE_OWNER=<hash,...>`, handing the named buffer-writing pipelines OWNER, so that the other card skips only them;
  - bisect the 5 (G5) or 20 (G20) dispatches.
  The risk is ruling 60's staleness for those pipelines' buffers on the other card (a wrong picture; the fault question as for twin).

## 9. Tests

| what | result |
|---|---|
| native unit tests (`clang++ -std=c++20 -O1 -Wall -Wextra -Werror`, `tests/unit/main.cpp test_pair_logic.cpp test_pair_sync.cpp test_pair_cfother.cpp`, build dir `wdb/build-ut` in my worktree) | **80 cases, 1,531,500 assertions, all pass**; of them the 6 new round-16 cases: 1,262,309 assertions, pass (`-tc="round 16*"`); the 74 others are the unchanged files' cases |
| native config tests (`test_config.cpp` + config.cpp, log.cpp, process_filter.cpp) | 21 cases, 179 assertions, pass (the four knobs registered) |
| `clang++ -fsyntax-only -Wall -Wextra -Werror` of every `src/layer/pair/*.cpp` and `src/common/config.cpp` | clean |
| `bash -n` of `scripts/test-afr-lavapipe.sh` (Homebrew bash 5 and /bin/bash) | OK |
| Docker lavapipe bench (ctest, steps 1 / 40 / 41, the new 40.19) | **not run: disk** (the round's rule: no Docker) |
| the pair mock natively | not possible: it does not compile on macOS (unchanged file); 40.19 encodes twin against the mock's owner_small model, written, not run. twinhv is not expressible in the mock (its twin model leaves out host-visible copies: twin_mismatch by design) |
| machine | nothing (Mac only) |

The build directory was deleted after the tests (`rm -rf` of its literal path).

## 10. Not done

- No Docker / lavapipe bench, no Linux build of the layer or the mock: the round's rule ("not run: disk").
- Bench 40.19 not run; no mock model for twinhv or nohv.
- nohv's `_MAX` / `_MIN` / `_TS` selection (the class is per pipeline at creation).
- A twin carrying the treated list's timestamps (needs a second twin per command buffer).
- Per-pipeline placement (section 8).
- Whether X' exists at all (whether the game stores into host-visible memory from shaders): no layer instrument sees it.
- The scripts (`pairmode/scripts/*`) untouched: phase B needs the whitelist entries and a re-pin.
