// The pair mock (pair mode milestone 1, design 8.1 as corrected by DESIGN-REVIEW.md PMR-11 and ruling 75): an ICD for tests that
// loads lavapipe and makes its one device look like a pair device of the patched pair driver (VK_WDB_pair, INTERFACE.md):
//   - vkEnumerateDeviceExtensionProperties lists VK_WDB_pair; vkCreateDevice removes it from the enabled names before lavapipe
//     sees them; vkGetDeviceProcAddr(device, "vkGetPairInfoWDB") returns the mock's (two cards, PCI 0000:03:00.0 / 0000:07:00.0);
//   - every vkQueueSubmit / vkQueueSubmit2(KHR) batch and every vkQueuePresentKHR is CHECKED, then forwarded to lavapipe with the
//     mock's structs (VkPairSubmitInfoWDB, VkPairTestFrameWDB) removed from the front of its chain.
// Lavapipe runs everything whatever the tag: the mock checks the layer's decisions, not the cards' contents (that is M2 / hardware).
//
// The checks (one stderr line per violation, "WDBPAIR_FAIL <what> ..."):
//   untagged       a batch or a present without a VkPairSubmitInfoWDB (ruling 73.2: nothing relies on the untagged default)
//   bad_mask       targetMask not 1, 2 or 3; bad_scope: signalScope not 0 or 1; wait_other: waitOtherCard on a batch without command
//                  buffers (the driver ignores it there), or on a card-A-only batch (card A never waits for card B in the lean plan: G2
//                  carries card A's owed binaries on a leading empty batch instead); the ordering model applies it (the lane of each card
//                  the batch runs on joins the other card's lane of the queue)
//   wrong_card     a batch with command buffers on the card that does NOT own the program's frame (stage 1 has no twins; with
//                  WDBPAIR_TWINS=1 such batches are allowed and counted as other-card batches). Frame 0 (before the first present) is
//                  Loading: A or both. The frame is the program's own (VkPairTestFrameWDB from wdb_smoke WDB_SMOKE_PAIR_FRAMES=1), never
//                  the mock's present count (PMR-11)
//   wrong_present  a present not tagged with its frame's owner (frame 0: A)
//   not_a          WDBPAIR_ALL_A_FROM=<f>: from program frame f on every batch and present must be tagged A (pair mode refused / off)
//   dup_cb         one application command buffer in two batches of one submit (design 3.2's hard rule)
//   b_after_fallback  a batch with command buffers tagged B or both after the injected fallback (PMR-4: the layer must stop)
//   not_a_dry      WDBPAIR_ALL_A=1 (the layer's DRY mode): a batch or present with any tag but A
// Stage 2 (WDBPAIR_TWINS=1; DESIGN-REVIEW.md PMR-11): the mock keeps its OWN model of what every command buffer recorded (it is the
// ICD, so it sees every vkCmd*), independent of the layer's classification:
//   - the twin-class operations recorded outside render scopes, each as a hash of its arguments: barriers (vkCmdWaitEvents* counted
//     as the barrier they carry, PMR-15), copies / blits / resolves / clears / fills / updates whose destination is neither in a
//     host-visible memory type nor a swapchain image, legacy render passes (begin, next subpass, end, nothing inside), and the
//     secondaries' operations at vkCmdExecuteCommands;
//   - whether it may write a buffer the GPU keeps (ruling 60: a bound pipeline whose SPIR-V may write a storage buffer, transform
//     feedback, an image-to-buffer / query-result copy into a buffer that is not host-visible), has a non-timestamp side effect
//     (queries, events, transfers into host-visible memory), or writes timestamps;
//   and checks
//   twin_missing   a batch tagged one card whose command buffers recorded twin-class operations is not followed (in the same submit) by
//                  a batch tagged the other card: an upload recorded in this card's frame never reaches the other card
//   twin_mismatch  that following batch's operations (concatenated over its command buffers) differ from the owner batch's: a hollow,
//                  partial or wrong twin
//   twin_render    a command buffer of a twin batch recorded render work, a pipeline, a side effect or a timestamp (a twin holds
//                  transfer-class work only)
//   side_both      a command buffer with a non-timestamp side effect in a both-card batch (73.6)
//   bufw_single    a buffer-writing command buffer without a non-timestamp side effect in a one-card batch (ruling 60, PMR-1: both)
//   cf_single      a conflict (buffer writes and a non-timestamp side effect) on one card that WDBPAIR_CONFLICT (else WDB_PAIR_CONFLICT;
//                  unset: all when the pattern gives frames to both cards, else both) runs on both cards: under both (ruling 81c) one
//                  whose only side effect is a readback into host-visible memory, under all (G1) every one without events (side_both
//                  does not apply to these); event_both: a conflict with events on both cards (it must stay on its owner: G1)
//   loading_single a batch with command buffers before the first present (program frame 0) on one card (ruling 81b: everything both;
//                  side_both does not apply there)
//   M1R-11: a buffer-writing pipeline bound with a descriptor set holding a storage (texel) buffer in host-visible memory is a side
//   effect (a shader store into shared memory): side_both if it runs on both cards outside Loading
//   other-card batches with command buffers are allowed only as such twin batches (else wrong_card).
// Memory (WDBPAIR_MEM, default split): the mock shows lavapipe's one memory type as the pair driver's classes (INTERFACE.md 3):
//   0 DEVICE_LOCAL (per card on the pair driver), 1 HOST_VISIBLE|COHERENT (shared, write-combined: upload), 2 HOST_VISIBLE|COHERENT|
//   CACHED (shared: readback); all three are lavapipe's type 0 underneath. WDBPAIR_MEM=lvp shows lavapipe's own types.
// Stage 3 (WDBPAIR_SYNC, default on): the mock's own model of the pair driver's ordering (INTERFACE.md 2.2, 5), with vector clocks: one
// lane per (queue, card); a one-card batch runs on its lane, a both-card batch on both, a batch without command buffers folds its waits
// into both lanes and runs nothing; a this-card signal carries the lane's clock, a merged one the join of the queue's two lanes. It
// checks
//   cross_wait     a one-card batch on card X waits on a signal that covered the other card's work on its queue beyond what X had
//                  already observed (the shadow rule should have removed it); a binary consumed on card B is allowed (W2). A failure
//                  only with WDBPAIR_CROSS=fail, or (unset) when the layer's shadow timelines are on (WDB_PAIR_SHADOW=1 or
//                  WDB_PAIR_DRY=2); with them off (ruling 81e's default) cross-card waits are by design and only counted
//   lost_wait      a batch with work on card X, made from a program batch whose waits the program stated (VkPairTestFrameWDB batch /
//                  waits), has not observed card X's share of one of those waits (as the program's own signal covered it)
//   lost_inherited (G3) the inherited-wait clock per (queue, card): a batch with work on card X has not observed card X's share of a wait
//                  stated by an EARLIER program batch on its queue (Vulkan orders a wait before all later work of the queue); the
//                  queue's vkQueueWaitIdle and vkDeviceWaitIdle clear it (everything earlier is done)
//   signal_place   the program batch's signals are not all on the last driver batch made from it, or that batch is not merged scope
//                  (PMR-18), or one of them appears on an earlier batch
//   fence_scope    a call with a fence whose last batch has this-card scope (the fence would not cover the other card)
//   early_wait     a wait on a value a later batch of the same call signals (the driver waits 5 s, then loses the device)
//   A "sink" batch (command buffers that recorded nothing at all: the layer's own) is not a twin, not on the wrong card, and its
//   command buffer may appear in several batches.
// Batches without the frame struct are counted (noframe=) and checked for the tag only.
// Round 3 (spec 4, WDBPAIR_SPEC=4; INTERFACE-v7.md 2.6): VK_WDB_pair is listed with that spec version and VkPairBatchInfoWDB is
// honoured as the round-7 driver does: VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB on a batch WITHOUT command buffers tagged one card puts its
// waits on that card's lane only (the ordering model), per-signal scopes (merged, this card, card A, card B) give each signal its own
// clock. Checks: spec3_forms (the structure under spec 3: the driver would ignore it, tags on empty batches and the scopes would be
// lost), bad_scope (a scope above 1 under spec 3, above 3 under spec 4), scope_count (more scopes than signals, or above 64), d7_cbs
// (the flag on a batch with command buffers: it changes nothing there); signal_place and fence_scope read the per-signal scope of the
// program's signals and the batch scope of the fence. WDBPAIR_SPEC=3 (the default) is the earlier mock exactly.
// Ruling 89d: WDBPAIR_CONFLICT / WDB_PAIR_CONFLICT owner_big | owner_small: the mock counts each command buffer's dispatches and draws
// itself and judges "big" by WDB_PAIR_BIG_DISPATCHES / _DRAWS / _TS (the layer's knobs, same defaults 30 / 0 / 1): under owner_big a big
// event-free conflict must be single-card and every other event-free conflict both (cf_single otherwise), under owner_small the inverse.
// Round 6 (M5-REVIEW F1-F4, F9): the mock's own model of acceleration structures, per card:
//   as_stale       a batch with command buffers on card X reads (updates from, copies from, queries the properties of) a structure whose
//                  latest content card X did not build: a card that never built it, or one that missed a later build / update / copy into
//                  it. Every batch, including those after the layer turned pair mode off (the fallback route, F1): the hazard that made the
//                  93c reset. A both-card batch builds a new version on both cards, a one-card batch on that card only.
//   accel_shared   a both-card batch with a command buffer that writes a structure, its build scratch or a serialization into host-visible
//                  memory (the structure's buffer, the scratch / destination address mapped back to a buffer): both cards would build
//                  into ONE object (F4 / F9)
//   rt_bufw_single with ray tracing shown (WDB_PAIR_RT=1, the layer's knob) and no solo, a buffer-writing command buffer (ruling 60) on one
//                  card after Loading (F2); the mock also expects conflict=all then (the layer refuses the other settings)
//   WDBPAIR_LAYER_DIAG=1: batches without the program's frame id (the layer's own diagnostic batches, WDB_PAIR_DIAG_ASCMP) are checked
//   for the tag only; WDBPAIR_ASQ_SKEW=1: an acceleration-structure property written by a batch tagged card B reads back 4096 larger
//   (vkGetQueryPoolResults): a card that computes another compacted size (the F3 measurement's own control).
// Stage 0 (SUBLIST-DESIGN.md 8 item 4; WDBPAIR_SEG=1): the mock offers the test entry vkCmdPairTestClassWDB (pair_test_frame.h); the layer
// (WDB_PAIR_SEGMODEL=1) calls it with each command's class right before the command. The mock's OWN per-command model (its own pipeline
// reflection, ray-tracing pipelines included; what each command writes, as above) gives what a split must respect, and checks
//   seg_bufw_owner    a draw / dispatch / trace whose bound pipeline may write a buffer (or under transform feedback), or a copy / fill /
//                     update / image-to-buffer copy into a buffer that is not host-visible, classed OWNER (the other card would miss it)
//   seg_side_both     a timestamp, query begin / end / reset, query-result copy, structure property write, or a transfer into host-visible
//                     memory classed BOTH (two writers of one result)
//   seg_accel_owner   a structure build / update / copy classed OWNER (the driver will force these to both cards anyway)
//   seg_trace_unbuilt the split world simulated at each submit, per card (the program frame's owner runs every command of a list, the other
//                     card only its BOTH-class ones; Loading both): a trace, or a dispatch / draw with a structure bound in its descriptor
//                     sets (ray query), on a card whose copy of that structure is not the latest the simulation built
//   seg_unclassed     a command of a kind the layer classes, on a command buffer the layer classed other commands of, without a class
//                     (layer-made command buffers, twins and the layer's stamps get none: counted as seg_layer_cmds)
// BOTH where the mock's model would allow OWNER is never a failure (seg_both_extra: undecided, conditional rendering, the safe side).
//
// Round 8 (M8-XWAIT.md; WDBPAIR_XSYNC=1): the driver under RADV_PAIR_XSYNC, which gives NO implicit "card B after card A" order. The
// ordering model above never modelled that wait (its clocks hold only semaphores, waitOtherCard and, in this mode, what the host observed:
// fences, semaphore waits and counter reads, idles); this mode adds the DATA check the implicit wait made unnecessary. The mock's own record
// of what each command buffer does to SHARED memory (host-visible buffers, query pools, events; a shader store into host-visible storage
// through a descriptor, or through a device address while host-visible device-address memory lives: "any host-visible buffer"), per card:
//   xorder         a batch with command buffers on card B reads or writes a shared object whose latest write on card A (or, for a write,
//                  whose latest card-A read, for query pools and events) it has not observed (a write after card A's read of a
//                  host-visible BUFFER is counted as war_buf, not failed): under the switch nothing orders them (the same check for card A after card
//                  B is counted as xorder_ab, never a failure: card A never waited for card B in either driver mode, M7-STAGE0.md row 11).
//                  A GPU-side wait among them (vkCmdWaitEvents*, a query-result copy with VK_QUERY_RESULT_WAIT_BIT) is counted as gpuwait_ba
//                  / gpuwait_ab (REVIEW10 R10-F6). The two parts of ONE both-card batch are not checked against each other (row 7).
// At vkDestroyDevice: "WDBPAIR_XSYNC_SUMMARY xsync= checks= xorder_ba= xorder_ab= gpuwait_ba= gpuwait_ab= host_joins= hv_bda=".
// Round 14 (M14-GPUWAIT.md; always on): the GPU-side WAIT of a query-result copy with VK_QUERY_RESULT_WAIT_BIT, per card. Every query
// write (begin / end / reset / timestamp) is recorded per card and lane; a batch with command buffers on card X that WAIT-copies a pool
// whose latest write on the other card Y it has not observed:
//   X = A: nothing orders it on the pair driver (card A never waits for card B): card A's queue BLOCKS there until card B's write lands.
//          Modelled: card A's lane joins the clock of that write (all later work of A's lane is after it), counted gw_block_ab, and with
//          WDBPAIR_GW_STALL_US=<n> the submit sleeps n microseconds per blocked batch (what the cost looks like in a frame time);
//   X = B: the driver's implicit B-after-A order covers it (every card-B job waits for card A's earlier jobs): counted gw_implicit_ba
//          (under WDBPAIR_XSYNC the xorder check above decides).
// WDB_PAIR_GPUWAIT_B=1 (the layer's knob, read here as WDB_PAIR_CONFLICT is): a batch on card B in a card-A frame is allowed (not
// wrong_card) when every command buffer in it is a list the knob may move: a WAIT query copy into a readback buffer (memory type 2) and
// nothing else one-card (gw_moved_ok); any other such batch is still wrong_card. "WDBPAIR_GW_SUMMARY gw_b= gw_waits= gw_block_ab=
// gw_implicit_ba= gw_moved_ok= stall_us=" at vkDestroyDevice.
// Round 9 (REVIEW10B R10B-L1): with WDBPAIR_SPEC=5 the mock lists VK_WDB_pair spec 5 and reports this mode as the real driver reports its
// switch (VkPairDeviceSyncInfoWDB::noImplicitCrossCardWait chained into vkGetPairInfoWDB); at spec 3 / 4 nothing is reported (as before).
// Round 10 (sub-list stage 1; WDBPAIR_SPEC=6, M9-SPLIT.md): the mock lists VK_WDB_pair spec 6 and offers what the real driver offers
// (INTERFACE.md 2.9): VkPairSplitPropertiesWDB in vkGetPairInfoWDB (supported unless WDBPAIR_SPLIT_UNSUP=1 or one card),
// vkSetPipelinePairClassWDB, vkCmdSetPairClassWDB, vkGetCommandBufferPairInfoWDB (its own split decision per recording, the driver's
// rules: reason 3 secondary or executes secondaries, 1 simultaneous use, 2 a query other than occlusion begun, 6 no OWNER-class
// command; WDBPAIR_SPLIT_NOT=<reason> answers that reason for every primary), and VkPairOwnerInfoWDB on a batch. The CLASS each command
// gets is the driver's: a draw / dispatch / trace the class of the pipeline bound at its bind point (BOTH under transform feedback), a
// transfer / clear / query / timestamp / marker the current non-pipeline class, structure commands BOTH whatever was set.
// With WDBPAIR_SPLIT=1 the stage-0 checks run on THESE classes (not on the test entry's), and the split world is the real one:
// per batch, the cards its tag names; the card that is not the batch's owner skips the OWNER-class commands of a command buffer the
// mock split. Checks:
//   seg_bufw_owner / seg_side_both / seg_accel_owner / seg_trace_unbuilt  as stage 0, on the classes handed over (property writes
//                  excepted from seg_side_both: the driver writes them on both cards whatever the class)
//   seg_upload_owner  a transfer into a device-local image outside a render scope (what a twin replays on the other card) classed OWNER:
//                  in a split list the other card would never get the upload
//   split_owner    VkPairOwnerInfoWDB naming a card that does not own the program's frame; split_loading: an owner on a batch of frame 0
//   split_unsplit  an owner on a batch with a command buffer the mock did not split (the layer must follow vkGetCommandBufferPairInfoWDB;
//                  reason 6, nothing to skip, excepted: the layer's GPUTIME stamp command buffers share the batch)
//   split_vouch    an owner on a batch with a command buffer with events or a GPU-side wait (vkCmdWaitEvents*, a WAIT query-result copy),
//                  or with structure work / traces unless the layer's WDB_PAIR_SPLIT_RT=1
//   split_unsup    a class call while the mock reports no split support
// Counted: split_batches, split_cbs (sent with an owner), split_onecard (an owner on a one-card batch: the driver ignores it), split_missed
// (a both-card frame batch the mock would split, sent without an owner), cls_calls, pipe_cls. "WDBPAIR_SPLIT_SUMMARY" at vkDestroyDevice.
// Round 11 (REVIEW11 R11-F1, spec 6, always): one class per query pool across lists (INTERFACE.md 2.9 rule (1)), in frames:
//   split_qmix     a query pool touched (reset, begin, end, timestamp, result copy) by the OWNER-class commands of a list the mock split
//                  (owner on its both-card batch) AND by a list run WHOLE on both cards that could not have been split (the mock's own
//                  not-split reason, events, a GPU-side wait, structures / traces without WDB_PAIR_SPLIT_RT), in either order; or a
//                  structure property write (BOTH by the floor) into a pool a split list's OWNER commands touch. Counted qp_split /
//                  qp_whole (pools). A list run whole only because the layer's pool rule held it back is not a "could not": not marked.
// Round 13 (M9-SPLIT.md 13; WDB_PAIR_QP_TS): the mock records each query command's pool by the class the DRIVER gives it (the current
// non-pipeline class): OWNER-class into CbRec::qps, BOTH-class into CbRec::qps_bc. A BOTH-class query command runs on both cards in any
// list, as in a list run whole, so in a split list its pool counts as a WHOLE touch (split_qmix, qp_order) and not as a split use: a
// split list whose only query use is BOTH-class timestamps is not a split use of the pool; a pool used OWNER and BOTH (two classes, in one
// list or across lists) still fails split_qmix. Timestamp-pool commands (a TIMESTAMP pool's reset, write, copy) may be either class
// (seg_side_both no longer requires OWNER for them: both cards write the slot, as a whole list does); every other query command must stay
// OWNER, and:
//   split_qocc     a query of a pool that is not a TIMESTAMP pool (occlusion, ...) begun BOTH-class in a list the mock split, with an
//                  OWNER-class draw / dispatch while it is active: the card that is not the owner skips the work and counts nothing, and
//                  its result can be the last written (counted qp_bc: split lists with BOTH-class query pools)
// Round 11 (R11-F9): the mock's "this module may write a buffer" for the scenes' OWN shaders comes from a hand-written list read from
// their GLSL sources (tools/common/shaders), matched by the SPIR-V's hash, not from the reflection the layer also uses; the reflection
// answers only for other modules (counted refl_only) and is checked against the list (refl_disagree, WDBPAIR_FAIL seg_refl_mismatch).
// Round 12 (VK_EXT_descriptor_buffer; M11-EXTENSIONS.md): vkGetDescriptorEXT of a storage (texel) buffer in host-visible memory (address mapped
// back to a buffer; unmapped: host-visible) makes every later list that binds descriptor buffers a possible host-visible store (CbRec::hvset):
// side_both / cf_single then judge the layer's placement of it as for a descriptor set. "WDBPAIR_DB_SUMMARY desc= desc_hv= binds= offsets=
// hv_cbs=" at vkDestroyDevice when any was seen.
// SN2-IMAGE-STATE-PLAN.md P2 (WDB_PAIR_IMG_BOTH=all, the layer's knob, read here as WDB_PAIR_CONFLICT is; ignored where the layer refuses it: a
// one-card pattern, solo, WDB_PAIR_SPLIT=1, WDB_PAIR_GPUWAIT_B=1, WDB_PAIR_CF_OTHER=twin / twinhv; DRY does not turn it off): the mock's own model of image writes (CbRec::imgw: a graphics or compute
// pipeline bound, a render scope, vkCmdClearAttachments) and of swapchain writes (CbRec::swapw: a render scope with a swapchain image's view,
// through the mock's own view / framebuffer maps, or a transfer into a swapchain image), and checks
//   img_single     outside Loading, a command buffer that writes images (and no swapchain image), with no buffer write, side effect, event or
//                  structure work, on one card (the layer must put it on both: the timestamped image-only list is the case that matters)
//   img_swap_both  a command buffer that writes a swapchain image, with no buffer write, side effect or structure work, on both cards (it keeps
//                  today's placement)
// WDBPAIR_IMG_BOTH=all (control): the checks run whatever the layer's knob and refusals are (knob off: img_single must fail).
// "WDBPAIR_IMG_SUMMARY img_both= img_lists_both= img_ts_both= swap_lists= swap_both=" at vkDestroyDevice with the knob on.
// Knobs (prefix WDBPAIR_, not WDB_: the layer warns about unknown WDB_* variables):
//   WDBPAIR_LVP            lavapipe library (default libvulkan_lvp.so)
//   WDBPAIR_PATTERN        the frame pattern the program's frames are checked against (default: WDB_AFR_PATTERN, else ab)
//   WDBPAIR_CARDS          cardCount reported (default 2; 1 = the driver could not attach card B)
//   WDBPAIR_CARD_LOST      1: cardLost[1] reported from the start
//   WDBPAIR_NO_EXT         1: VK_WDB_pair not listed (a plain device)
//   WDBPAIR_NO_ENTRY       1: vkGetPairInfoWDB not offered
//   WDBPAIR_TWINS          1: the twin checks above; other-card batches allowed only as twins (stage 2)
//   WDBPAIR_ALL_A          1: every batch and present must be tagged A (the layer's DRY mode; WDB_PAIR_DRY=1)
//   WDBPAIR_MEM            split (default) | lvp
//   WDBPAIR_ALL_A_FROM     f: every tag from program frame f on must be A
//   WDBPAIR_ALL_A_FROM_SUBMIT n: every tag (presents too) from the n-th vkQueueSubmit* call on must be A (a layer exception, 81d)
//   WDBPAIR_FALLBACK_AT    f: at the present of program frame f the driver "runs a both-card submit on card A only":
//                          fallbackSubmits becomes 1. From then on a batch with command buffers tagged B is refused as the driver
//                          refuses it (refusedSubmits + 1, deviceLost, VK_ERROR_DEVICE_LOST; lavapipe still runs it so nothing
//                          hangs) and one tagged both counts another fallback
//   WDBPAIR_HIDE_FALLBACK  1 (negative control): vkGetPairInfoWDB keeps reporting 0 fallbacks after the injection, so a layer cannot
//                          see it; the next card-B batch then loses the device
//   WDBPAIR_TRACE          1: one stderr line per batch and present
//   WDBPAIR_GHOST          1 (P4-DIAG G, the layer's WDB_PAIR_DRY=3: card B's lists dropped; with WDBPAIR_ALL_A=1): the wait checker. ghost_wait: a
//                          command buffer that copies query results with VK_QUERY_RESULT_WAIT_BIT, or waits for an event, names a query slot / an event
//                          that no command buffer submitted before it (or itself) wrote / set: a wait nothing answers (the dropped list's wait).
//                          A host read (vkGetQueryPoolResults) of a timestamp slot that no submitted command buffer wrote since its last reset fails the same way.
//                          A reset forgets the slots it covers.
//                          Summary line WDBPAIR_GHOST_SUMMARY ghost=1 cbs= qwrites= qwaits= ewaits= hostreads= wait_fail=
//   WDBPAIR_STREAM         1: one stderr line per command buffer that recorded something, in submit order: "WDBPAIR_STREAM q=<queue ordinal>
//                          frame=<program frame> tag=<a|b|both> sig=<hash of what the mock saw recorded> ts_only=<1: nothing
//                          but timestamps>" (the bench compares card A's stream of a two-card run with a ghost run's)
//   WDBPAIR_TEST_TWIN_FULL   1 (round 18d, bench 40.19's control for REVIEW-BENCH4019 B2): a frame batch on one card holding a BIG
//                          event-free conflict (the knob WDB_PAIR_CF_OTHER=twin's treated list, by the mock's own size rule) and the twin
//                          batch next to it on the other card: the twin batch is CHECKED as if it carried the owner batch's command
//                          buffers (the list's draws and dispatches on the other card); twin_render must fire. Only the checks' view
//                          changes (after the ordering and split models ran): lavapipe runs what the layer sent
//   WDBPAIR_TEST_OWNER_OTHER 1 (the same control's second form): that owner batch is CHECKED as if tagged the OTHER card (the treated list
//                          on the card that does not own the frame); wrong_card must fire (twin_missing follows from the lost pairing).
//                          "WDBPAIR_TEST_SUMMARY twin_full= owner_other= injected=" at vkDestroyDevice when either is set
//   WDBPAIR_SYNC           0: the stage-3 model and its checks off (default 1)
//   WDBPAIR_QUEUES         2 (default): lavapipe's graphics family shows two queues where it has one (this image's lavapipe has
//                          queueCount 1); queue 1 is the mock's own dispatchable handle over lavapipe's one queue, every call on either
//                          serialised by one mutex (the pair driver's graphics family has one queue too, but its compute family has
//                          more: this stands in for a second queue the layer must keep apart). 1: lavapipe's own count
// At vkDestroyDevice: "WDBPAIR_SUMMARY submits= batches= cb_batches= a= b= both= empty= untagged= presents= present_a= present_b=
// noframe= other_card= dup= fails= fallback= refused= lost= b_after_fallback= injected= twin_batches= twin_ok= twin_missing=
// twin_mismatch= twin_ops= bufw_both= bufw_conflict= ts_both= side_cbs= mem= cf_both= hvstore_cbs= loading_both= loading_single=
// loading_side_both= conflict= sync= cross_wait= lost_wait= lost_inherited= inherited_checks= signal_place= fence_scope=
// early_wait= sinks= groups= group_waits= waits_known= waits_unknown= wait_card_checks=", and one "WDBPAIR_XQ q= batches= a= b= both= empty=
// sinks=" per queue.
// One device at a time (the tests create one); built only with the tests on Linux (CMakeLists.txt), never shipped.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "layer/mirror/spirv_reflect.h"
// round 11 (R11-F9): the scenes' own SPIR-V (tools/common/shaders), for the mock's independent write list
#include "bda_read.spv.h"
#include "bw_read.spv.h"
#include "smoke_bda.comp.spv.h"
#include "smoke_bufstate.comp.spv.h"
#include "smoke_bufstate.frag.spv.h"
#include "smoke_content.frag.spv.h"
#include "smoke_desc.comp.spv.h"
#include "smoke_gl.frag.spv.h"
#include "smoke_gl.vert.spv.h"
#include "smoke_gl_pass.frag.spv.h"
#include "smoke_late.comp.spv.h"
#include "smoke_load.frag.spv.h"
#include "smoke_rect.frag.spv.h"
#include "smoke_rect.vert.spv.h"
#include "smoke_split.rchit.spv.h"
#include "smoke_split.rgen.spv.h"
#include "smoke_split.rmiss.spv.h"
#include "smoke_split_bw.rgen.spv.h"
#include "smoke_split_rq.comp.spv.h"
#include "smoke_split_w.comp.spv.h"
#include "smoke_split_w.frag.spv.h"
#include "smoke_tex.frag.spv.h"
#include "smoke_texarr.frag.spv.h"
#include "smoke_upro.comp.spv.h"
#include "smoke_xform.comp.spv.h"
#include "smoke_xq.comp.spv.h"
#include "layer/pair/pair_pipeown.h"  // round 19: the pipeline hash (its definition; the mock computes it itself)
#include "layer/pair/pair_test_frame.h"
#include "layer/pair/vk_wdb_pair.h"

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

struct Lvp {
    void* h = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpdpa = nullptr;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion neg = nullptr;
} lvp;

struct Knobs {
    std::string pattern = "ab";
    uint32_t cards = 2;
    bool card_lost = false, no_ext = false, no_entry = false, twins = false, hide_fallback = false, trace = false, all_a = false, mem_split = true;
    bool ghost = false, stream = false;  // P4-DIAG G: WDBPAIR_GHOST (the wait checker), WDBPAIR_STREAM (the per-command-buffer stream lines)
    bool sync = true;
    int conflict = 1;  // WDBPAIR_CONFLICT (else WDB_PAIR_CONFLICT): 0 owner, 1 both (ruling 81c), 2 all (G1); unset: all when the pattern
                       // gives frames to both cards, else both
    bool cross_fail = false;    // WDBPAIR_CROSS=fail|count: cross_wait a failure (the shadow plan) or counted only (shadow off: by design)
    uint32_t queues = 2;
    int64_t all_a_from = -1, fallback_at = -1;
    int64_t all_a_from_submit = -1;  // WDBPAIR_ALL_A_FROM_SUBMIT: every tag from this vkQueueSubmit call (1-based) on must be A
    uint32_t spec = 3;               // WDBPAIR_SPEC: the VK_WDB_pair spec version listed (3, 4, or 5: round 9's switch report)
    uint32_t big_disp = 30, big_draw = 0;  // WDB_PAIR_BIG_DISPATCHES / _DRAWS (conflict 3 = owner_big, 4 = owner_small)
    bool big_ts = true;
    // round 5: WDB_PAIR_ONECARD (the layer's knob): in a one-card pattern (no a and b letters both) solo unless "twins": after Loading every
    // batch with command buffers must be on the frame's owner (no twin, nothing on both cards; solo_both / wrong_card otherwise)
    bool solo = false;
    bool rt = false;          // round 6: WDB_PAIR_RT (the layer's knob): ray tracing shown
    bool layer_diag = false;  // round 6: WDBPAIR_LAYER_DIAG
    bool asq_skew = false;    // round 6: WDBPAIR_ASQ_SKEW
    bool seg = false;         // stage 0: WDBPAIR_SEG (the class checks)
    bool xsync = false;       // round 8: WDBPAIR_XSYNC (no implicit B-after-A order: the xorder check)
    bool xwait = false;       // round 8: WDB_PAIR_XWAIT (the layer's knob): card B may wait on card A's one-card (shadow) signals
    bool img_dem = false;     // SN2 P3: the layer's WDB_PAIR_IMG_OWNER list demotes the scene's image pipelines (WDBPAIR_IMG_DEMOTED=1): img_single is not asked
    bool img_both = false;    // SN2-IMAGE-STATE-PLAN.md P2: WDB_PAIR_IMG_BOTH=all, and the layer does not refuse it (the checks above)
    bool gw_b = false;        // round 14: WDB_PAIR_GPUWAIT_B (the layer's knob): moved query-wait lists allowed on card B in card-A frames
    uint32_t gw_stall_us = 0; // round 14: WDBPAIR_GW_STALL_US (a blocked card-A batch sleeps this long in its submit)
    // round 10 (spec 6): WDBPAIR_SPLIT (the checks on the handed classes, the real split world), WDBPAIR_SPLIT_UNSUP (no split support
    // reported), WDBPAIR_SPLIT_NOT (every primary answered "not split" with this reason), WDB_PAIR_SPLIT_RT (the layer's knob)
    bool split = false, split_unsup = false, split_rt = false;
    uint32_t split_not = 0;
    // round 19 (M19-PIPE-OWNER.md): the layer's WDB_PAIR_PIPE_OWNER / _KEEP as the mock reads them (WDBPAIR_PIPE_OWNER, when set, replaces
    // the first: the negative control, the mock believes another list than the layer's)
    std::unordered_set<uint64_t> po_named, po_keep;
    bool po_on = false;
    bool test_twin_full = false, test_owner_other = false;  // round 18d: WDBPAIR_TEST_TWIN_FULL / WDBPAIR_TEST_OWNER_OTHER (controls)
    // round 22 (M22-CHAIN-SCOPE.md): the layer's WDB_PAIR_CHAIN_SCOPE=card: a BINARY program signal may carry card B's scope alone (outside
    // Loading), whatever the frame's owner (the chain semaphore's consumer is card B, W2)
    bool chain = false;
} K;
uint64_t test_injected = 0;  // round 18d: treated-list batches the two controls changed in the checks' view

std::mutex mu;
std::once_flag once;
bool ok_init = false;

// The device's state (one at a time).
struct Dev {
    VkDevice dev = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkDestroyDevice destroy = nullptr;
    PFN_vkQueueSubmit submit = nullptr;
    PFN_vkQueueSubmit2 submit2 = nullptr, submit2khr = nullptr;
    PFN_vkQueuePresentKHR present = nullptr;
    uint64_t submits = 0, batches = 0, cb_batches = 0, a = 0, b = 0, both = 0, empty = 0, untagged = 0, presents = 0, present_a = 0,
             present_b = 0, noframe = 0, other_card = 0, dup = 0, fails = 0, b_after_fallback = 0;
    uint64_t twin_batches = 0, twin_ok = 0, twin_missing = 0, twin_mismatch = 0, twin_ops = 0, bufw_both = 0, bufw_conflict = 0, ts_both = 0,
             side_cbs = 0;
    uint64_t cf_both = 0, hvstore_cbs = 0, loading_both = 0, loading_single = 0, loading_side_both = 0, wait_other = 0, twin_before = 0;
    uint64_t binfo = 0, d7 = 0, scoped_sigs = 0, cf_sized_owner = 0, cf_sized_both = 0;  // round 3
    uint64_t accel_both = 0, accel_single = 0, accel_loading = 0, accel_solo = 0, solo_owner = 0, solo_both = 0;  // round 5
    uint64_t img_lists = 0, img_lists_both = 0, img_ts_both = 0, swap_lists = 0, swap_both = 0, img_single = 0, img_swap_both = 0;  // SN2 P2
    uint64_t as_reads = 0, as_stale = 0, as_writes = 0, accel_shared = 0, rt_bufw_single = 0, rt_bufw_both = 0, asq_skewed = 0;  // round 6
    // stage 0 (WDBPAIR_SEG)
    uint64_t seg_cmds = 0, seg_owner = 0, seg_both = 0, seg_bufw_owner = 0, seg_side_both = 0, seg_accel_owner = 0, seg_trace_unbuilt = 0,
             seg_unclassed = 0, seg_layer_cmds = 0, seg_both_extra = 0, seg_as_reads = 0, seg_as_writes = 0, rt_pipes = 0, rt_pipes_write = 0;
    uint64_t cross_wait = 0, lost_wait = 0, signal_place = 0, fence_scope = 0, early_wait = 0, sinks = 0, groups = 0, group_waits = 0, waits_known = 0,
             waits_unknown = 0, wait_card_checks = 0, lost_inherited = 0, inherited_checks = 0, event_both = 0, cf_all_both = 0, idle_clears = 0;
    uint64_t xwait_lane = 0;  // round 8
    uint64_t ghost_hostreads = 0, ghost_cbs = 0, ghost_qwrites = 0, ghost_qwaits = 0, ghost_ewaits = 0, ghost_wait_fail = 0;  // P4-DIAG G
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): program binary signals with the owner card's scope alone; GPU waits on them; presents
    // waiting on such a signal / on merged ones; of the owner-scoped, those released before the other card's share was done; the checks
    uint64_t cs_sigs = 0, bin_b = 0, bin_cross_b = 0;  // round 22: card-B-scoped program binaries (K.chain); binaries consumed by card-B
                                                       // one-card batches, and of them those whose signal covered card A's work beyond B's
    uint64_t ps_sigs = 0, ps_consumed = 0, ps_present_owner = 0, ps_present_merged = 0, ps_present_released = 0, ps_present_early = 0,
             ps_consumer = 0;
    // round 10 (spec 6)
    uint64_t cls_calls = 0, pipe_cls = 0, pipe_owner = 0, split_batches = 0, split_cbs = 0, split_onecard = 0, split_missed = 0, split_owner = 0,
             split_loading = 0, split_unsplit = 0, split_vouch = 0, split_unsup = 0, seg_upload_owner = 0, cbinfo = 0, split_skips = 0;
    uint64_t skip_work = 0, po_skips = 0, po_owner_cmds = 0, po_both_cmds = 0;  // round 19 (WDBPAIR_PIPEOWN_SUMMARY)
    // round 11: R11-F1 (split_qmix; pools touched split-owner-only / whole) and R11-F9 (modules answered by the list / by reflection only;
    // the reflection disagreeing with the list)
    uint64_t qp_unordered = 0, qp_could = 0;  // round 12b: split_qmix by order (L11-2) / whole lists the layer held back (L11-1)
    uint64_t split_qmix = 0, qp_split = 0, qp_whole = 0, refl_list = 0, refl_only = 0, refl_disagree = 0;
    uint64_t split_qocc = 0, qp_bc = 0;  // round 13
    bool injected = false, lost = false;
    uint64_t fallback = 0, refused = 0;
} D;

// WDBPAIR_QUEUES=2: queue (0, 1) is the mock's own dispatchable object over lavapipe's queue (0, 0).
struct FakeQueue {
    void* loader = nullptr;  // the loader's dispatch pointer (ICD_LOADER_MAGIC until the loader sets it)
    VkQueue real = VK_NULL_HANDLE;
};
FakeQueue* g_fake = nullptr;      // the device's queue (0, 1), when the application asked for it
uint32_t g_fake_family = ~0u;     // the family whose count the mock raised
std::mutex qmu;                   // lavapipe's one queue is used by both handles: every call on either is serialised
VkQueue real_q(VkQueue q) { return g_fake && q == reinterpret_cast<VkQueue>(g_fake) ? g_fake->real : q; }
bool shared_q(VkQueue q) { return g_fake && (q == reinterpret_cast<VkQueue>(g_fake) || q == g_fake->real); }

PFN_vkVoidFunction sym(void* h, const char* name) {
    void* p = dlsym(h, name);
    PFN_vkVoidFunction f;
    std::memcpy(&f, &p, sizeof f);
    return f;
}
bool flag(const char* n) {
    const char* v = std::getenv(n);
    return v && *v && *v != '0';
}
int64_t num(const char* n, int64_t def) {
    const char* v = std::getenv(n);
    return v && *v ? std::strtoll(v, nullptr, 10) : def;
}

const char* cf_name() {
    static const char* const k[] = {"owner", "both", "all", "owner_big", "owner_small"};
    return K.conflict >= 0 && K.conflict <= 4 ? k[K.conflict] : "?";
}
bool init() {
    std::call_once(once, [] {
        const char* path = std::getenv("WDBPAIR_LVP");
        lvp.h = dlopen(path && *path ? path : "libvulkan_lvp.so", RTLD_NOW | RTLD_LOCAL);
        if (!lvp.h) {
            std::fprintf(stderr, "WDBPAIR_FAIL init dlopen: %s\n", dlerror());
            return;
        }
        lvp.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(sym(lvp.h, "vk_icdGetInstanceProcAddr"));
        lvp.gpdpa = reinterpret_cast<PFN_vk_icdGetPhysicalDeviceProcAddr>(sym(lvp.h, "vk_icdGetPhysicalDeviceProcAddr"));
        lvp.neg = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(sym(lvp.h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        if (const char* p = std::getenv("WDBPAIR_PATTERN"); p && *p) K.pattern = p;
        else if (const char* q = std::getenv("WDB_AFR_PATTERN"); q && *q) K.pattern = q;
        for (char& c : K.pattern) c = static_cast<char>(c == 'B' ? 'b' : c == 'A' ? 'a' : c);
        K.cards = static_cast<uint32_t>(num("WDBPAIR_CARDS", 2));
        K.card_lost = flag("WDBPAIR_CARD_LOST");
        K.no_ext = flag("WDBPAIR_NO_EXT");
        K.no_entry = flag("WDBPAIR_NO_ENTRY");
        K.twins = flag("WDBPAIR_TWINS");
        K.all_a = flag("WDBPAIR_ALL_A");
        K.ghost = flag("WDBPAIR_GHOST");
        K.stream = flag("WDBPAIR_STREAM");
        if (const char* m = std::getenv("WDBPAIR_MEM"); m && !std::strcmp(m, "lvp")) K.mem_split = false;
        K.hide_fallback = flag("WDBPAIR_HIDE_FALLBACK");
        K.trace = flag("WDBPAIR_TRACE");
        K.sync = num("WDBPAIR_SYNC", 1) != 0;
        K.queues = static_cast<uint32_t>(num("WDBPAIR_QUEUES", 2));
        {
            const char* c = std::getenv("WDBPAIR_CONFLICT");
            if (!c || !*c) c = std::getenv("WDB_PAIR_CONFLICT");
            const bool both_cards = K.pattern.find('a') != std::string::npos && K.pattern.find('b') != std::string::npos;
            K.conflict = !c || !*c                         ? (both_cards ? 2 : 1)
                         : !std::strcmp(c, "owner")       ? 0
                         : !std::strcmp(c, "all")         ? 2
                         : !std::strcmp(c, "owner_big")   ? 3
                         : !std::strcmp(c, "owner_small") ? 4
                                                          : 1;
            K.big_disp = static_cast<uint32_t>(num("WDB_PAIR_BIG_DISPATCHES", 30));
            K.big_draw = static_cast<uint32_t>(num("WDB_PAIR_BIG_DRAWS", 0));
            K.big_ts = num("WDB_PAIR_BIG_TS", 1) != 0;
            K.spec = static_cast<uint32_t>(num("WDBPAIR_SPEC", 3));
            const char* oc = std::getenv("WDB_PAIR_ONECARD");
            K.solo = !both_cards && !(oc && !std::strcmp(oc, "twins"));
            // round 6 (F2): with ray tracing shown and no solo the layer runs every event-free conflict on both cards (conflict=all)
            K.rt = flag("WDB_PAIR_RT");
            if (K.rt && !K.solo) K.conflict = 2;
            // cross-card waits are what the shadow timelines remove: with them off (the layer's default, ruling 81e) they are by design
            const char* x = std::getenv("WDBPAIR_CROSS");
            if (x && *x) K.cross_fail = !std::strcmp(x, "fail");
            else {
                const char* sh = std::getenv("WDB_PAIR_SHADOW");
                const char* dr = std::getenv("WDB_PAIR_DRY");
                K.cross_fail = (sh && *sh && *sh != '0') || (dr && !std::strcmp(dr, "2"));
            }
        }
        K.all_a_from = num("WDBPAIR_ALL_A_FROM", -1);
        K.all_a_from_submit = num("WDBPAIR_ALL_A_FROM_SUBMIT", -1);
        K.fallback_at = num("WDBPAIR_FALLBACK_AT", -1);
        K.layer_diag = flag("WDBPAIR_LAYER_DIAG");
        K.asq_skew = flag("WDBPAIR_ASQ_SKEW");
        K.seg = flag("WDBPAIR_SEG");
        K.xsync = flag("WDBPAIR_XSYNC");
        K.xwait = flag("WDB_PAIR_XWAIT");
        K.gw_b = flag("WDB_PAIR_GPUWAIT_B");
        {
            const char* ib = std::getenv("WDB_PAIR_IMG_BOTH");
            const char* sp = std::getenv("WDB_PAIR_SPLIT");
            const char* co = std::getenv("WDB_PAIR_CF_OTHER");
            K.img_both = ib && !std::strcmp(ib, "all") && K.pattern.find('a') != std::string::npos && K.pattern.find('b') != std::string::npos && !K.solo &&
                         !K.gw_b && !(sp && *sp && *sp != '0') && !(co && (!std::strcmp(co, "twin") || !std::strcmp(co, "twinhv")));
            if (const char* f = std::getenv("WDBPAIR_IMG_BOTH"); f && !std::strcmp(f, "all")) K.img_both = true;  // the control: expected whatever the layer does
            K.img_dem = flag("WDBPAIR_IMG_DEMOTED");  // SN2 P3: image lists may be single again (the script checks img_lists_both in WDBPAIR_IMG_SUMMARY)
        }
        K.gw_stall_us = static_cast<uint32_t>(num("WDBPAIR_GW_STALL_US", 0));
        K.split = flag("WDBPAIR_SPLIT");
        K.split_unsup = flag("WDBPAIR_SPLIT_UNSUP");
        K.split_rt = flag("WDB_PAIR_SPLIT_RT");
        K.split_not = static_cast<uint32_t>(num("WDBPAIR_SPLIT_NOT", 0));
        K.test_twin_full = flag("WDBPAIR_TEST_TWIN_FULL");
        K.test_owner_other = flag("WDBPAIR_TEST_OWNER_OTHER");
        {  // round 22
            const char* cs = std::getenv("WDB_PAIR_CHAIN_SCOPE");
            const char* ps = std::getenv("WDB_PAIR_PRESENT_SCOPE");
            // (the layer refuses it while round 18's knob acts: one new behaviour per launch)
            K.chain = cs && !std::strcmp(cs, "card") && !(ps && !std::strcmp(ps, "owner"));
        }
        {  // round 19
            const char* o = std::getenv("WDBPAIR_PIPE_OWNER");
            if (!o || !*o) o = std::getenv("WDB_PAIR_PIPE_OWNER");
            const char* kp = std::getenv("WDB_PAIR_PIPE_KEEP");
            for (uint64_t h : wdb::pair::parse_pipe_list(o ? o : "").hashes) K.po_named.insert(h);
            for (uint64_t h : wdb::pair::parse_pipe_list(kp ? kp : "").hashes) K.po_keep.insert(h);
            K.po_on = !K.po_named.empty();
        }
        ok_init = lvp.gipa && lvp.neg;
        std::fprintf(stderr, "WDBPAIR_INIT ok=%d pattern=%s cards=%u card_lost=%d no_ext=%d no_entry=%d twins=%d all_a_from=%" PRId64
                             " fallback_at=%" PRId64 " hide_fallback=%d all_a=%d mem=%s sync=%d conflict=%s cross=%s spec=%u big=d%uw%ut%d solo=%d rt=%d layer_diag=%d asq_skew=%d seg=%d xsync=%d split=%d split_unsup=%d split_not=%u\n",
                     ok_init ? 1 : 0, K.pattern.c_str(), K.cards, K.card_lost, K.no_ext, K.no_entry, K.twins, K.all_a_from, K.fallback_at,
                     K.hide_fallback, K.all_a, K.mem_split ? "split" : "lvp", K.sync ? 1 : 0, cf_name(), K.cross_fail ? "fail" : "count", K.spec,
                     K.big_disp, K.big_draw, K.big_ts ? 1 : 0, K.solo ? 1 : 0, K.rt ? 1 : 0, K.layer_diag ? 1 : 0, K.asq_skew ? 1 : 0, K.seg ? 1 : 0, K.xsync ? 1 : 0,
                     K.split ? 1 : 0, K.split_unsup ? 1 : 0, K.split_not);
    });
    return ok_init;
}

// The card that owns program frame f: frame 0 is Loading (A runs its single-card work); else the pattern's letter at f % len.
uint32_t owner_of(uint64_t f) {
    if (f == 0 || K.pattern.empty()) return VK_PAIR_TARGET_A_BIT_WDB;
    return K.pattern[f % K.pattern.size()] == 'b' ? VK_PAIR_TARGET_B_BIT_WDB : VK_PAIR_TARGET_A_BIT_WDB;
}
const char* cname(uint32_t m) { return m == 1 ? "a" : m == 2 ? "b" : m == 3 ? "both" : m == 0 ? "untagged" : "?"; }

void fail(const char* what, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void fail(const char* what, const char* fmt, ...) {
    ++D.fails;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (D.fails <= 200) std::fprintf(stderr, "WDBPAIR_FAIL %s %s\n", what, buf);
}

// The mock's structs at the front of a chain (where the layer puts them): read them and return the rest of the chain.
struct Head {
    const VkPairSubmitInfoWDB* tag = nullptr;
    const VkPairTestFrameWDB* frame = nullptr;
    const VkPairBatchInfoWDB* bi = nullptr;  // spec 4 (round 3)
    const VkPairOwnerInfoWDB* owner = nullptr;  // spec 6 (round 10)
    const void* rest = nullptr;
};
Head strip(const void* chain) {
    Head h;
    auto* s = static_cast<const VkBaseInStructure*>(chain);
    while (s) {
        if (s->sType == VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB) {
            if (!h.tag) h.tag = reinterpret_cast<const VkPairSubmitInfoWDB*>(s);
        } else if (s->sType == VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB) {
            if (!h.frame) h.frame = reinterpret_cast<const VkPairTestFrameWDB*>(s);
        } else if (s->sType == VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB) {
            if (!h.bi) h.bi = reinterpret_cast<const VkPairBatchInfoWDB*>(s);
        } else if (s->sType == VK_STRUCTURE_TYPE_PAIR_OWNER_INFO_WDB) {
            if (!h.owner) h.owner = reinterpret_cast<const VkPairOwnerInfoWDB*>(s);
        } else {
            break;
        }
        s = s->pNext;
    }
    h.rest = s;
    // anything of ours further down cannot be removed without copying structs of unknown size: lavapipe ignores unknown sTypes
    for (auto* t = s; t; t = t->pNext) {
        if (t->sType == VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB || t->sType == VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB ||
            t->sType == VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB || t->sType == VK_STRUCTURE_TYPE_PAIR_OWNER_INFO_WDB) {
            fail("chain_order", "a pair struct (sType 0x%x) behind another struct: the layer must put its tag in front", static_cast<unsigned>(t->sType));
            if (!h.tag && t->sType == VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB) h.tag = reinterpret_cast<const VkPairSubmitInfoWDB*>(t);
            if (!h.frame && t->sType == VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB) h.frame = reinterpret_cast<const VkPairTestFrameWDB*>(t);
        }
    }
    return h;
}

// Checks one batch; returns true when the driver would refuse it (a B batch after the fallback).
bool subm_all_a() { return K.all_a_from_submit >= 0 && D.submits >= static_cast<uint64_t>(K.all_a_from_submit); }
bool check_batch(uint32_t i, const Head& h, uint32_t ncb) {
    ++D.batches;
    if (ncb) ++D.cb_batches;
    else ++D.empty;
    if (!h.tag) {
        ++D.untagged;
        fail("untagged", "submit=%" PRIu64 " batch=%u cbs=%u frame=%s", D.submits, i, ncb, h.frame ? std::to_string(h.frame->frame).c_str() : "-");
        return false;
    }
    const uint32_t m = h.tag->targetMask;
    if (m == 1) ++D.a;
    else if (m == 2) ++D.b;
    else if (m == 3) ++D.both;
    if (m < 1 || m > 3) fail("bad_mask", "submit=%" PRIu64 " batch=%u mask=%u", D.submits, i, m);
    if (h.tag->signalScope > (K.spec >= 4 ? 3u : 1u)) fail("bad_scope", "submit=%" PRIu64 " batch=%u scope=%u spec=%u", D.submits, i, h.tag->signalScope, K.spec);
    if (h.bi) {
        ++D.binfo;
        if (K.spec < 4)
            fail("spec3_forms", "submit=%" PRIu64 " batch=%u: VkPairBatchInfoWDB on a spec-%u driver (ignored there: tags on empty batches and the "
                 "per-signal scopes would be lost)", D.submits, i, K.spec);
        if ((h.bi->flags & VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB) && ncb)
            fail("d7_cbs", "submit=%" PRIu64 " batch=%u cbs=%u: the tagged-empty flag on a batch with command buffers", D.submits, i, ncb);
        if ((h.bi->flags & VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB) && !ncb && (m == 1 || m == 2)) ++D.d7;
    }
    if (h.tag->waitOtherCard) {
        ++D.wait_other;
        if (m == VK_PAIR_TARGET_A_BIT_WDB || !ncb) fail("wait_other", "submit=%" PRIu64 " batch=%u tag=%s cbs=%u (waitOtherCard only on a batch with work that runs on card B)", D.submits, i, cname(m), ncb);
    }
    if (K.all_a && m != VK_PAIR_TARGET_A_BIT_WDB) fail("not_a_dry", "submit=%" PRIu64 " batch=%u cbs=%u tag=%s (WDBPAIR_ALL_A: card B must execute nothing)", D.submits, i, ncb, cname(m));
    if (!h.frame) {
        if (ncb) ++D.noframe;
    } else if (ncb) {
        const uint64_t f = h.frame->frame;
        const uint32_t own = owner_of(f);
        if ((K.all_a_from >= 0 && f >= static_cast<uint64_t>(K.all_a_from)) || subm_all_a()) {
            if (m != VK_PAIR_TARGET_A_BIT_WDB) fail("not_a", "submit=%" PRIu64 " batch=%u frame=%" PRIu64 " tag=%s", D.submits, i, f, cname(m));
        } else if (m == VK_PAIR_TARGET_A_BIT_WDB || m == VK_PAIR_TARGET_B_BIT_WDB) {
            if (m != own) {
                ++D.other_card;
                if (!K.twins)  // with twins: check_submit decides (a twin batch is allowed)
                    fail("wrong_card", "submit=%" PRIu64 " batch=%u cbs=%u frame=%" PRIu64 " owner=%s tag=%s", D.submits, i, ncb, f, cname(own),
                         cname(m));
            }
        }
    }
    if (K.trace)
        std::fprintf(stderr, "WDBPAIR_BATCH submit=%" PRIu64 " batch=%u cbs=%u frame=%s tag=%s scope=%u d7=%d scopes=%u\n", D.submits, i, ncb,
                     h.frame ? std::to_string(h.frame->frame).c_str() : "-", cname(m), h.tag->signalScope,
                     h.bi && (h.bi->flags & VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB) ? 1 : 0, h.bi ? h.bi->signalScopeCount : 0u);
    if (D.injected && ncb && (m & VK_PAIR_TARGET_B_BIT_WDB)) {
        ++D.b_after_fallback;
        fail("b_after_fallback", "submit=%" PRIu64 " batch=%u cbs=%u tag=%s: work for card B after the driver reported a fallback", D.submits, i, ncb,
             cname(m));
        if (m == VK_PAIR_TARGET_B_BIT_WDB) {
            ++D.refused;
            D.lost = true;
            std::fprintf(stderr, "WDBPAIR_LOST submit=%" PRIu64 " batch=%u: card-B submit refused (device lost), as the driver does\n", D.submits, i);
            return true;
        }
        ++D.fallback;  // both: runs on card A only
    }
    return false;
}



// ---- the mock's own model of what each command buffer recorded (stage 2, PMR-11) ------------------------------------------------
// One mutex (the mock is a test tool; lavapipe is slower than any lock here).
std::mutex rec_mu;
struct CbRec {
    bool secondary = false;
    int rdepth = 0;
    std::vector<uint64_t> ops;  // twin-class operations outside render scopes (hashes)
    bool render = false, bufw = false, side = false, ts = false;
    bool imgw = false, swapw = false;  // SN2 P2 (WDB_PAIR_IMG_BOTH): writes images / writes a swapchain image (the mock's own model)
    bool hvdst = false;     // a transfer / copy into host-visible memory (a readback): ruling 81c's conflict that may run on both cards
    bool bufw_bind = false; // a bound pipeline that may write a buffer (ruling 60 bufw_bind)
    bool hvset = false;     // a descriptor set with a storage (texel) buffer in host-visible memory was bound (M1R-11)
    bool event = false;     // set / reset / wait events (G1: such a conflict stays on its owner)
    // round 8 (WDBPAIR_XSYNC): its accesses to shared objects (key, kXr | kXw | kXgw | kXbuf); a bound pipeline that may store through an address
    std::vector<std::pair<uint64_t, uint8_t>> xacc;
    bool addr = false;
    uint32_t ndisp = 0, ndraw = 0;  // ruling 89d: the mock's own count (owner_big / owner_small)
    bool accel = false;     // round 5: built, updated or copied an acceleration structure (it must run on both cards outside Loading)
    // round 6: the structures it reads (false) and writes (true), in order; whether it writes a structure / scratch / serialization into
    // host-visible memory; its property-query writes (pool, first, count)
    std::vector<std::pair<uint64_t, bool>> as_ops;
    bool accel_hv = false;
    // stage 0 (WDBPAIR_SEG): the pipeline bound per bind point (graphics, compute, ray tracing), the descriptor sets bound per bind point (the
    // structures a ray query / trace may read), transform feedback, the layer's pending class, the ops the split simulation replays
    uint64_t bound[3] = {0, 0, 0};
    uint64_t sets[3][8] = {};
    bool xfb = false;
    uint32_t pend_cls = 0, pend_kind = 0;
    bool classed = false;  // the layer classed a command of this recording (an application command buffer)
    // round 10 (spec 6): the non-pipeline class set now (VK_PAIR_CLASS_*; BOTH at begin), class calls in this recording, the class of
    // the work command being checked (1 OWNER, 2 BOTH), what decides the mock's split answer, its counts, ended (vkEndCommandBuffer)
    uint32_t npc = 0, split_calls = 0, work_cls = 0;
    bool simultaneous = false, nonocc_query = false, exec_sec = false, gpuwait = false, trace = false, ended = false;
    uint32_t owner_work = 0, both_work = 0, owner_writes = 0, forced_both = 0;
    // round 19: work commands of a pipeline named by WDB_PAIR_PIPE_OWNER (and not kept) classed OWNER / BOTH; all OWNER-class work commands
    uint32_t po_owner = 0, po_both = 0, owner_cmds = 0;
    // round 11 (R11-F1): the query pools its query commands name; those written by structure property writes (BOTH by the floor)
    std::vector<uint64_t> qps, qps_both;
    // round 13: pools named by BOTH-class query commands (the current non-pipeline class BOTH); BOTH-class non-timestamp queries active;
    // an OWNER-class work command while one was active (split_qocc)
    std::vector<uint64_t> qps_bc;
    uint32_t occ_both = 0;
    bool occ_both_owner = false;
    struct SegOp {
        uint32_t cls = 0;
        std::vector<uint64_t> w, r;
    };
    std::vector<SegOp> seg_ops;
    struct Asq {
        uint64_t pool = 0;
        uint32_t first = 0, n = 0;
    };
    std::vector<Asq> asq;
    bool big() const {
        if (K.big_ts && !ts) return false;
        return (K.big_disp && ndisp >= K.big_disp) || (K.big_draw && ndraw >= K.big_draw);
    }
    // round 14: query pools written (kXw) and WAIT-copied (kXgw), always recorded; host-visible writes, and WAIT copies into a readback
    // buffer (memory type 2) among them
    std::vector<std::pair<uint64_t, uint8_t>> gq;
    uint32_t hv_n = 0, gw_rb_n = 0;
    // P4-DIAG G (WDBPAIR_GHOST): query slots written (timestamps, ended queries), query slots a WAIT copy reads (pool, first, count), events set / waited
    // in recording order: {pool, slot, 0} a write, {pool, first, n > 0} a reset of [first, first + n) (the checker forgets those slots)
    std::vector<std::array<uint64_t, 3>> qw;
    std::vector<std::array<uint64_t, 3>> qwait;
    std::vector<uint64_t> evset, evwait;
    bool hvstore() const { return hvset && bufw_bind; }
    bool other_side() const { return side || hvstore(); }  // a side effect that is never written by both cards (outside Loading)
    bool any_side() const { return other_side() || hvdst; }
};
struct Model {
    std::unordered_map<VkCommandBuffer, CbRec> cbs;
    std::unordered_map<VkDeviceMemory, bool> mem_hv;
    std::unordered_set<VkDeviceMemory> mem_rb;   // round 14: readback memory (type 2: host-visible, cached)
    std::unordered_set<uint64_t> buf_rb;         // round 14: buffers bound to it
    std::unordered_map<uint64_t, bool> buf_hv, img_hv;  // bound to host-visible memory
    std::unordered_set<uint64_t> swap_imgs;
    std::unordered_map<uint64_t, uint64_t> view_img;                  // SN2 P2: image view -> its image
    std::unordered_map<uint64_t, std::vector<uint64_t>> fb_views;    // SN2 P2: framebuffer -> its attachments' views (not imageless)
    std::unordered_map<uint64_t, bool> module_writes, pipe_writes;
    std::unordered_map<uint64_t, bool> qpool_ts;
    std::unordered_map<uint64_t, bool> dset_hv;  // descriptor set -> holds a storage (texel) buffer descriptor in host-visible memory
    std::unordered_map<uint64_t, bool> bview_hv;
    // round 6: structures -> their buffer; buffer sizes; device addresses -> (end, buffer); per structure the latest version and each
    // card's; property slots a card-B batch wrote (WDBPAIR_ASQ_SKEW)
    std::unordered_map<uint64_t, uint64_t> as_buf, buf_size;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> addrs;
    std::unordered_map<uint64_t, uint64_t> as_latest, as_ver[2];
    std::set<std::pair<uint64_t, uint32_t>> skew;
    // stage 0: descriptor sets -> the acceleration structures written into them; the split simulation's structure versions per card
    std::unordered_map<uint64_t, std::vector<uint64_t>> dset_as;
    // round 8: modules / pipelines that may store through a buffer device address; host-visible device-address memory alive
    std::unordered_map<uint64_t, bool> module_addr, pipe_addr;
    std::unordered_set<VkDeviceMemory> mem_bda;
    std::unordered_map<uint64_t, uint64_t> seg_latest, seg_ver[2];
    // round 10 (spec 6): the class handed for each pipeline (VK_PAIR_CLASS_*; absent: BOTH); query pools' types
    std::unordered_map<uint64_t, uint32_t> pipe_cls, qpool_type;
    std::unordered_map<uint64_t, uint64_t> module_hash, pipe_hash;  // round 19: FNV-1a 64 of the SPIR-V; the pipeline hash (pair_pipeown.h)
    // round 11 (R11-F1): per pool, 1 = an OWNER-class touch in a list the mock split, 2 = a touch on both cards by a list that could not split
    std::unordered_map<uint64_t, uint8_t> qp_cls;
    // round 12b (REVIEW-L11 L11-1 / L11-2): per pool, per card, where whole touches ran: (lane, the lane's count at that batch), the latest
    // per lane (check_sync's clocks: a split list's owner lane must have observed every one on the other card)
    std::unordered_map<uint64_t, std::array<std::vector<std::pair<size_t, uint64_t>>, 2>> qp_wt;
    // round 12 (VK_EXT_descriptor_buffer): the mock's own model, coarse but independent of the layer's: vkGetDescriptorEXT made a storage
    // (texel) buffer descriptor of host-visible memory (its address mapped back to a buffer through vkGetBufferDeviceAddress; an address
    // it cannot map counts as host-visible). From then on any list that binds descriptor buffers may store into host-visible memory with a
    // buffer-writing pipeline (CbRec::hvset): the M1R-11 checks (side_both, cf_single) apply to it as to a descriptor set
    // P4-DIAG G: query slots and events some submitted command buffer wrote / set (WDBPAIR_GHOST's wait checker)
    std::set<std::pair<uint64_t, uint32_t>> g_qwritten;
    std::unordered_set<uint64_t> g_evset;
    bool db_hv = false;
    uint64_t db_desc = 0, db_desc_hv = 0, db_binds = 0, db_offsets = 0, db_hv_cbs = 0;
} M;
void qp_note(std::vector<uint64_t>& v, uint64_t k) {
    if (std::find(v.begin(), v.end(), k) == v.end()) v.push_back(k);
}
// round 13: a query command's pool, by the class the driver gives it now (R.npc: 1 OWNER, 0 BOTH)
void qp_note_cls(CbRec& R, uint64_t k) { qp_note(R.npc == 1 ? R.qps : R.qps_bc, k); }
bool qpool_is_ts(uint64_t k) {
    auto it = M.qpool_ts.find(k);
    return it != M.qpool_ts.end() && it->second;
}
// The stage-3 ordering model (under mu; reset with the device).
using Clock = std::vector<uint64_t>;
void join(Clock& a, const Clock& b) {
    if (a.size() < b.size()) a.resize(b.size(), 0);
    for (size_t i = 0; i < b.size(); ++i) a[i] = std::max(a[i], b[i]);
}
uint64_t at(const Clock& c, size_t i) { return i < c.size() ? c[i] : 0; }
struct SigRec {
    Clock clk;
    int q = 0;          // the signalling queue
    uint32_t cards = 3; // the cards whose work on q the signal covered (this-card scope on one card: that card; else both)
    // round 18: a program binary sent with one card's scope (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB): what a MERGED signal at the same point
    // would have carried (the join of the queue's two lanes); the program's obligation for whoever waits on it
    bool narrowed = false;
    Clock full;
};
struct SyncModel {
    std::unordered_map<VkQueue, int> qidx;
    std::vector<Clock> lane;  // 2 per queue: lane 2q + (card B ? 1 : 0)
    std::unordered_set<uint64_t> timeline;
    std::unordered_map<uint64_t, std::map<uint64_t, SigRec>> tl;
    std::unordered_map<uint64_t, SigRec> bin;
    struct Qc {
        uint64_t batches = 0, a = 0, b = 0, both = 0, empty = 0, sinks = 0;
    };
    std::vector<Qc> qc;
    std::vector<Clock> inherited;  // G3: per queue, the join of every wait the program stated on it so far (its signals' clocks)
    int queue(VkQueue q) {
        auto it = qidx.find(q);
        if (it != qidx.end()) return it->second;
        const int i = static_cast<int>(qc.size());
        qidx[q] = i;
        qc.emplace_back();
        lane.resize(2 * qc.size());
        inherited.resize(qc.size());
        return i;
    }
} Y;
// Round 8 (WDBPAIR_XSYNC): what the host has observed done, the fences' clocks, and per shared object the latest access per card and lane.
struct XState {
    Clock host;
    Clock seen;  // round 12b: what the host has observed done (fences, semaphore reads / waits, idles), ALWAYS kept: qp_order's host order
    std::unordered_map<uint64_t, Clock> fence;
    struct Acc {
        std::vector<std::pair<size_t, uint64_t>> w[2], r[2];  // per card: (lane, the lane's value at the access), the latest per lane
    };
    std::unordered_map<uint64_t, Acc> acc;
    uint64_t checks = 0, ba = 0, ab = 0, gw_ba = 0, gw_ab = 0, host_joins = 0, war_buf = 0;
} X;
void x_put(std::vector<std::pair<size_t, uint64_t>>& v, size_t lane, uint64_t val) {
    for (auto& e : v)
        if (e.first == lane) {
            e.second = std::max(e.second, val);
            return;
        }
    v.push_back({lane, val});
}
void host_join(const Clock& c) {
    join(X.seen, c);  // round 12b: always (qp_order); the xsync model's own host clock only under WDBPAIR_XSYNC
    if (!K.xsync) return;
    join(X.host, c);
    ++X.host_joins;
}
uint32_t mem_type_flags[3] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT};
bool lvp_one_type = false;  // lavapipe shows one memory type (then the split applies)

template <class H>
uint64_t hk(H h) {
    if constexpr (std::is_pointer_v<H>) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
    else return static_cast<uint64_t>(h);
}
struct Hash {
    uint64_t v = 1469598103934665603ull;
    Hash& add(uint64_t x) {
        for (int i = 0; i < 8; ++i) {
            v ^= (x >> (8 * i)) & 0xffu;
            v *= 1099511628211ull;
        }
        return *this;
    }
    Hash& bytes(const void* p, size_t n) {
        auto* b = static_cast<const unsigned char*>(p);
        for (size_t i = 0; i < n; ++i) {
            v ^= b[i];
            v *= 1099511628211ull;
        }
        return *this;
    }
};
bool buf_is_hv(VkBuffer b) {
    auto it = M.buf_hv.find(hk(b));
    return it == M.buf_hv.end() || it->second;  // unknown / unbound: host-visible (the layer's safe side too)
}
// A transfer into image `i`: false when it is left out of a twin (host-visible memory: a side effect; swapchain image)
bool img_twin(VkImage i, CbRec& r) {
    auto it = M.img_hv.find(hk(i));
    if (it != M.img_hv.end() && it->second) {
        r.hvdst = true;
        ++r.hv_n;  // round 14
        return false;
    }
    if (M.swap_imgs.count(hk(i))) {
        r.swapw = true;  // SN2 P2: a transfer into a swapchain image
        return false;
    }
    return true;
}
bool img_hv_of(VkImage i) {  // stage 0: an image in host-visible memory (a transfer into it is a side effect)
    auto it = M.img_hv.find(hk(i));
    return it != M.img_hv.end() && it->second;
}
// Round 10: what a transfer into image `i` requires of its class: 1 OWNER (host-visible: a side effect), 4 BOTH (an upload the twin would
// replay: device-local, not a swapchain image, outside a render scope), 0 either.
int img_need(VkImage i, const CbRec& r) {
    if (img_hv_of(i)) return 1;
    return (!M.swap_imgs.count(hk(i)) && r.rdepth == 0) ? 4 : 0;
}
bool buf_twin(VkBuffer b, CbRec& r) {
    if (buf_is_hv(b)) {
        r.hvdst = true;
        ++r.hv_n;  // round 14
        return false;
    }
    return true;
}
CbRec* rec(VkCommandBuffer cb) {
    auto it = M.cbs.find(cb);
    return it == M.cbs.end() ? nullptr : &it->second;
}
void op(CbRec& r, uint64_t h) {
    if (r.rdepth == 0) r.ops.push_back(h);
}
// round 8: a shared-memory access (buffers only when host-visible)
constexpr uint8_t kXr = 1, kXw = 2, kXgw = 4, kXbuf = 8;
constexpr uint64_t kXAnyBuf = 1;  // "any host-visible buffer" (a store whose target the mock cannot know)
void xacc(CbRec& r, uint64_t key, uint8_t bits) {
    if (K.xsync) r.xacc.push_back({key, bits});
}
void xbuf(CbRec& r, VkBuffer b, uint8_t bits) {
    if (K.xsync && buf_is_hv(b)) r.xacc.push_back({hk(b), static_cast<uint8_t>(bits | kXbuf)});
}
uint64_t h_barrier1(uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im) {
    Hash h;
    h.add(1).add(nm).add(nb).add(ni);
    for (uint32_t i = 0; i < nm; ++i) h.add(m[i].srcAccessMask).add(m[i].dstAccessMask);
    for (uint32_t i = 0; i < nb; ++i) h.add(hk(b[i].buffer)).add(b[i].offset).add(b[i].size).add(b[i].srcAccessMask).add(b[i].dstAccessMask);
    for (uint32_t i = 0; i < ni; ++i)
        h.add(hk(im[i].image)).add(im[i].oldLayout).add(im[i].newLayout).add(im[i].srcAccessMask).add(im[i].dstAccessMask).bytes(&im[i].subresourceRange, sizeof im[i].subresourceRange);
    return h.v;
}
uint64_t h_barrier2(const VkDependencyInfo* d) {
    Hash h;
    h.add(2);
    if (!d) return h.v;
    h.add(d->memoryBarrierCount).add(d->bufferMemoryBarrierCount).add(d->imageMemoryBarrierCount);
    for (uint32_t i = 0; i < d->memoryBarrierCount; ++i) {
        const VkMemoryBarrier2& m = d->pMemoryBarriers[i];
        h.add(m.srcStageMask).add(m.srcAccessMask).add(m.dstStageMask).add(m.dstAccessMask);
    }
    for (uint32_t i = 0; i < d->bufferMemoryBarrierCount; ++i) {
        const VkBufferMemoryBarrier2& b = d->pBufferMemoryBarriers[i];
        h.add(hk(b.buffer)).add(b.offset).add(b.size).add(b.srcAccessMask).add(b.dstAccessMask);
    }
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount; ++i) {
        const VkImageMemoryBarrier2& im = d->pImageMemoryBarriers[i];
        h.add(hk(im.image)).add(im.oldLayout).add(im.newLayout).add(im.srcAccessMask).add(im.dstAccessMask).bytes(&im.subresourceRange, sizeof im.subresourceRange);
    }
    return h.v;
}
uint64_t h_xfer(uint64_t code, uint64_t dst, uint64_t n, uint64_t extra = 0) { return Hash().add(code).add(dst).add(n).add(extra).v; }

struct Lv {
#define LV(n) PFN_vk##n n = nullptr;
    LV(AllocateCommandBuffers) LV(FreeCommandBuffers) LV(BeginCommandBuffer) LV(EndCommandBuffer) LV(ResetCommandBuffer) LV(ResetCommandPool)
    LV(AllocateMemory) LV(FreeMemory) LV(BindBufferMemory) LV(BindBufferMemory2) LV(BindImageMemory) LV(BindImageMemory2)
    LV(GetBufferMemoryRequirements) LV(GetBufferMemoryRequirements2) LV(GetImageMemoryRequirements) LV(GetImageMemoryRequirements2)
    LV(GetDeviceBufferMemoryRequirements) LV(GetDeviceImageMemoryRequirements) LV(DestroyBuffer) LV(DestroyImage) LV(CreateImageView) LV(DestroyImageView) LV(CreateFramebuffer) LV(DestroyFramebuffer)
    LV(GetSwapchainImagesKHR) LV(CreateShaderModule) LV(CreateGraphicsPipelines) LV(CreateComputePipelines) LV(CreateQueryPool)
    LV(CreateSemaphore) LV(DestroySemaphore) LV(GetDeviceQueue) LV(GetDeviceQueue2) LV(QueueWaitIdle) LV(DeviceWaitIdle) LV(QueueBindSparse)
    LV(CmdExecuteCommands) LV(CmdBindPipeline) LV(CmdBeginRendering) LV(CmdEndRendering) LV(CmdBeginRenderPass) LV(CmdBeginRenderPass2)
    LV(CmdNextSubpass) LV(CmdNextSubpass2) LV(CmdEndRenderPass) LV(CmdEndRenderPass2) LV(CmdBeginQuery) LV(CmdEndQuery)
    LV(CmdResetQueryPool) LV(CmdWriteTimestamp) LV(CmdWriteTimestamp2) LV(CmdCopyQueryPoolResults) LV(CmdSetEvent) LV(CmdSetEvent2)
    LV(CmdResetEvent) LV(CmdResetEvent2) LV(CmdWaitEvents) LV(CmdWaitEvents2) LV(CmdPipelineBarrier) LV(CmdPipelineBarrier2)
    LV(CmdCopyBuffer) LV(CmdCopyBuffer2) LV(CmdCopyImage) LV(CmdCopyImage2) LV(CmdCopyBufferToImage) LV(CmdCopyBufferToImage2)
    LV(CmdCopyImageToBuffer) LV(CmdCopyImageToBuffer2) LV(CmdBlitImage) LV(CmdBlitImage2) LV(CmdResolveImage) LV(CmdResolveImage2)
    LV(CmdClearColorImage) LV(CmdClearDepthStencilImage) LV(CmdClearAttachments) LV(CmdFillBuffer) LV(CmdUpdateBuffer) LV(CmdBeginTransformFeedbackEXT)
    LV(AllocateDescriptorSets) LV(UpdateDescriptorSets) LV(CreateBufferView) LV(CmdBindDescriptorSets)
    LV(CmdDispatch) LV(CmdDispatchBase) LV(CmdDispatchIndirect) LV(CmdDraw) LV(CmdDrawIndexed) LV(CmdDrawIndirect) LV(CmdDrawIndexedIndirect)
    LV(CmdBuildAccelerationStructuresKHR) LV(CmdBuildAccelerationStructuresIndirectKHR) LV(CmdCopyAccelerationStructureKHR)
    LV(CmdCopyAccelerationStructureToMemoryKHR) LV(CmdCopyMemoryToAccelerationStructureKHR) LV(CmdWriteAccelerationStructuresPropertiesKHR)
    LV(CreateBuffer) LV(GetBufferDeviceAddress) LV(CreateAccelerationStructureKHR) LV(GetQueryPoolResults)
    LV(CreateRayTracingPipelinesKHR) LV(CmdTraceRaysKHR) LV(CmdTraceRaysIndirectKHR)
    LV(WaitForFences) LV(GetFenceStatus) LV(WaitSemaphores) LV(GetSemaphoreCounterValue)
    LV(GetDescriptorEXT) LV(CmdBindDescriptorBuffersEXT) LV(CmdSetDescriptorBufferOffsetsEXT)
#undef LV
} L;

// ---- memory as the pair driver shows it (WDBPAIR_MEM=split) ----------------------------------------------------------------------
uint32_t split_bits(uint32_t bits) { return (K.mem_split && lvp_one_type && (bits & 1u)) ? 0x7u : bits; }
void split_props(VkPhysicalDeviceMemoryProperties* p) {
    if (!p) return;
    lvp_one_type = p->memoryTypeCount == 1;
    if (!K.mem_split || !lvp_one_type) return;
    const uint32_t heap = p->memoryTypes[0].heapIndex;
    p->memoryTypeCount = 3;
    for (uint32_t i = 0; i < 3; ++i) {
        p->memoryTypes[i].propertyFlags = mem_type_flags[i];
        p->memoryTypes[i].heapIndex = heap;
    }
}
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* p);
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* p);
VKAPI_ATTR VkResult VKAPI_CALL m_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    VkMemoryAllocateInfo x = *ai;
    bool hv = true, rb = false;
    if (K.mem_split && lvp_one_type && x.memoryTypeIndex < 3) {
        hv = (mem_type_flags[x.memoryTypeIndex] & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        rb = x.memoryTypeIndex == 2;  // round 14
        x.memoryTypeIndex = 0;
    }
    const VkResult r = L.AllocateMemory(d, &x, a, m);
    if (r == VK_SUCCESS) {
        bool bda = false;
        for (auto* p = static_cast<const VkBaseInStructure*>(ai->pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)
                bda = (reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(p)->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT) != 0;
        std::lock_guard<std::mutex> lk(rec_mu);
        M.mem_hv[*m] = hv;
        if (rb) M.mem_rb.insert(*m);  // round 14
        if (hv && bda) M.mem_bda.insert(*m);  // round 8
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.mem_hv.erase(m);
        M.mem_rb.erase(m);
        M.mem_bda.erase(m);
    }
    L.FreeMemory(d, m, a);
}
bool mem_hv(VkDeviceMemory m) {
    auto it = M.mem_hv.find(m);
    return it == M.mem_hv.end() || it->second;
}
VKAPI_ATTR VkResult VKAPI_CALL m_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) {
    const VkResult r = L.BindBufferMemory(d, b, m, o);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS) {
        M.buf_hv[hk(b)] = mem_hv(m);
        if (M.mem_rb.count(m)) M.buf_rb.insert(hk(b));  // round 14
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    const VkResult r = L.BindBufferMemory2(d, n, bi);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i) {
            M.buf_hv[hk(bi[i].buffer)] = mem_hv(bi[i].memory);
            if (M.mem_rb.count(bi[i].memory)) M.buf_rb.insert(hk(bi[i].buffer));  // round 14
        }
    return r;
}
// M1R-11: which descriptor sets hold a storage (texel) buffer descriptor in host-visible memory (the mock's own model)
VKAPI_ATTR VkResult VKAPI_CALL m_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* sets) {
    const VkResult r = L.AllocateDescriptorSets(d, ai, sets);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS && ai)
        for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) M.dset_hv[hk(sets[i])] = false;
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        for (uint32_t i = 0; i < nw; ++i) {
            bool hv = false;
            const VkDescriptorType t = w[i].descriptorType;
            if ((t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) && w[i].pBufferInfo)
                for (uint32_t k = 0; k < w[i].descriptorCount; ++k) hv = hv || (w[i].pBufferInfo[k].buffer && buf_is_hv(w[i].pBufferInfo[k].buffer));
            if (t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && w[i].pTexelBufferView)
                for (uint32_t k = 0; k < w[i].descriptorCount; ++k) {
                    auto it = M.bview_hv.find(hk(w[i].pTexelBufferView[k]));
                    hv = hv || it == M.bview_hv.end() || it->second;
                }
            if (hv) M.dset_hv[hk(w[i].dstSet)] = true;
            if (t == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR)  // stage 0: what a ray query / trace bound with this set reads
                for (auto* x = static_cast<const VkBaseInStructure*>(w[i].pNext); x; x = x->pNext)
                    if (x->sType == VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR) {
                        auto* a = reinterpret_cast<const VkWriteDescriptorSetAccelerationStructureKHR*>(x);
                        auto& v = M.dset_as[hk(w[i].dstSet)];
                        for (uint32_t k = 0; k < a->accelerationStructureCount; ++k)
                            if (std::find(v.begin(), v.end(), hk(a->pAccelerationStructures[k])) == v.end()) v.push_back(hk(a->pAccelerationStructures[k]));
                    }
        }
        for (uint32_t i = 0; i < nc; ++i)
            if (M.dset_hv[hk(c[i].srcSet)]) M.dset_hv[hk(c[i].dstSet)] = true;
    }
    L.UpdateDescriptorSets(d, nw, w, nc, c);
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateBufferView(VkDevice d, const VkBufferViewCreateInfo* ci, const VkAllocationCallbacks* a, VkBufferView* v) {
    const VkResult r = L.CreateBufferView(d, ci, a, v);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS && ci) M.bview_hv[hk(*v)] = buf_is_hv(ci->buffer);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_BindImageMemory(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) {
    const VkResult r = L.BindImageMemory(d, i, m, o);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS) M.img_hv[hk(i)] = mem_hv(m);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo* bi) {
    const VkResult r = L.BindImageMemory2(d, n, bi);
    std::lock_guard<std::mutex> lk(rec_mu);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i)
            if (bi[i].memory) M.img_hv[hk(bi[i].image)] = mem_hv(bi[i].memory);
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.buf_hv.erase(hk(b));
        M.buf_rb.erase(hk(b));
        M.buf_size.erase(hk(b));
        for (auto it = M.addrs.begin(); it != M.addrs.end();) it = it->second.second == hk(b) ? M.addrs.erase(it) : std::next(it);
    }
    L.DestroyBuffer(d, b, a);
}
// round 6: buffer sizes and device addresses, structures and their buffers (the mock's own memory-class model of F4 / F9)
VKAPI_ATTR VkResult VKAPI_CALL m_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* b) {
    const VkResult r = L.CreateBuffer(d, ci, a, b);
    if (r == VK_SUCCESS && ci) {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.buf_size[hk(*b)] = ci->size;
    }
    return r;
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL m_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    const VkDeviceAddress x = L.GetBufferDeviceAddress(d, i);
    if (x && i) {
        std::lock_guard<std::mutex> lk(rec_mu);
        auto sz = M.buf_size.find(hk(i->buffer));
        M.addrs[x] = {x + (sz == M.buf_size.end() || !sz->second ? 1 : sz->second), hk(i->buffer)};
    }
    return x;
}
// Round 12: a descriptor made for a descriptor buffer (see Model::db_hv)
VKAPI_ATTR void VKAPI_CALL m_GetDescriptorEXT(VkDevice d, const VkDescriptorGetInfoEXT* gi, size_t size, void* out) {
    if (gi && (gi->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || gi->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)) {
        const VkDescriptorAddressInfoEXT* ai = gi->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? gi->data.pStorageBuffer : gi->data.pStorageTexelBuffer;
        std::lock_guard<std::mutex> lk(rec_mu);
        ++M.db_desc;
        bool hv = true;  // a null descriptor or an address the mock cannot map: host-visible (the safe side)
        if (ai && ai->address) {
            auto it = M.addrs.upper_bound(ai->address);
            if (it != M.addrs.begin()) {
                --it;
                if (ai->address < it->second.first) hv = buf_is_hv(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(it->second.second)));
            }
        } else {
            hv = false;  // a null descriptor reaches no memory
        }
        if (hv) {
            ++M.db_desc_hv;
            M.db_hv = true;
        }
    }
    L.GetDescriptorEXT(d, gi, size, out);
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateAccelerationStructureKHR(VkDevice d, const VkAccelerationStructureCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                                                VkAccelerationStructureKHR* as) {
    const VkResult r = L.CreateAccelerationStructureKHR(d, ci, a, as);
    if (r == VK_SUCCESS && ci) {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.as_buf[hk(*as)] = hk(ci->buffer);
        M.as_latest.erase(hk(*as));  // a reused handle starts unbuilt
        M.as_ver[0].erase(hk(*as));
        M.as_ver[1].erase(hk(*as));
    }
    return r;
}
// WDBPAIR_ASQ_SKEW: an acceleration-structure property a card-B batch wrote reads back 4096 larger
VKAPI_ATTR VkResult VKAPI_CALL m_GetQueryPoolResults(VkDevice d, VkQueryPool q, uint32_t first, uint32_t n, size_t size, void* data, VkDeviceSize stride,
                                                     VkQueryResultFlags fl) {
    const VkResult r = L.GetQueryPoolResults(d, q, first, n, size, data, stride, fl);
    if (K.ghost) {  // P4-DIAG G: the application reads a timestamp slot no submitted command buffer wrote since its last reset (its writer was dropped)
        std::lock_guard<std::mutex> lk(rec_mu);
        if (qpool_is_ts(hk(q)))
            for (uint32_t i = 0; i < n; ++i) {
                ++D.ghost_hostreads;
                if (M.g_qwritten.count({hk(q), first + i})) continue;
                ++D.ghost_wait_fail;
                fail("ghost_wait", "a host read of timestamp slot %u of pool 0x%" PRIx64 ", which no submitted command buffer wrote since its last reset "
                     "(its writer was dropped)", first + i, hk(q));
            }
    }
    if (r == VK_SUCCESS && K.asq_skew && data) {
        std::lock_guard<std::mutex> lk(rec_mu);
        for (uint32_t i = 0; i < n; ++i) {
            if (!M.skew.count({hk(q), first + i})) continue;
            auto* p = static_cast<unsigned char*>(data) + static_cast<size_t>(stride) * i;
            if (fl & VK_QUERY_RESULT_64_BIT) {
                uint64_t v;
                std::memcpy(&v, p, 8);
                v += 4096;
                std::memcpy(p, &v, 8);
            } else {
                uint32_t v;
                std::memcpy(&v, p, 4);
                v += 4096;
                std::memcpy(p, &v, 4);
            }
            ++D.asq_skewed;
        }
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.img_hv.erase(hk(i));
        M.swap_imgs.erase(hk(i));
    }
    L.DestroyImage(d, i, a);
}
// SN2 P2: the mock's own view and framebuffer maps (which render scopes write a swapchain image)
VKAPI_ATTR VkResult VKAPI_CALL m_CreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v) {
    const VkResult r = L.CreateImageView(d, ci, a, v);
    if (r == VK_SUCCESS && ci && v) {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.view_img[hk(*v)] = hk(ci->image);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.view_img.erase(hk(v));
    }
    L.DestroyImageView(d, v, a);
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* f) {
    const VkResult r = L.CreateFramebuffer(d, ci, a, f);
    if (r == VK_SUCCESS && ci && f && !(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && ci->pAttachments) {
        std::lock_guard<std::mutex> lk(rec_mu);
        auto& v = M.fb_views[hk(*f)];
        for (uint32_t i = 0; i < ci->attachmentCount; ++i) v.push_back(hk(ci->pAttachments[i]));
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroyFramebuffer(VkDevice d, VkFramebuffer f, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.fb_views.erase(hk(f));
    }
    L.DestroyFramebuffer(d, f, a);
}
bool view_is_swap(uint64_t v) {  // (called under rec_mu: the command intercepts)
    auto it = M.view_img.find(v);
    return it != M.view_img.end() && M.swap_imgs.count(it->second);
}
// a render scope's image writes (SN2 P2): a swapchain image's view among its attachments makes the recording a swapchain writer
void img_scope(CbRec& R, bool swap) {
    if (swap) R.swapw = true;
    else R.imgw = true;
}
bool rendering_swap(const VkRenderingInfo* ri) {
    if (!ri) return false;
    bool s = false;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && ri->pColorAttachments && !s; ++i)
        s = view_is_swap(hk(ri->pColorAttachments[i].imageView)) || view_is_swap(hk(ri->pColorAttachments[i].resolveImageView));
    for (const VkRenderingAttachmentInfo* a : {ri->pDepthAttachment, ri->pStencilAttachment})
        if (a && !s) s = view_is_swap(hk(a->imageView)) || view_is_swap(hk(a->resolveImageView));
    return s;
}
bool renderpass_swap(const VkRenderPassBeginInfo* bi) {
    if (!bi) return false;
    std::vector<uint64_t> vs;
    if (auto it = M.fb_views.find(hk(bi->framebuffer)); it != M.fb_views.end()) vs = it->second;
    for (const auto* x = static_cast<const VkBaseInStructure*>(bi->pNext); x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(x);
            for (uint32_t i = 0; ab->pAttachments && i < ab->attachmentCount; ++i) vs.push_back(hk(ab->pAttachments[i]));
        }
    for (uint64_t v : vs)
        if (view_is_swap(v)) return true;
    return false;
}
VKAPI_ATTR void VKAPI_CALL m_GetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements* r) {
    L.GetBufferMemoryRequirements(d, b, r);
    if (r) r->memoryTypeBits = split_bits(r->memoryTypeBits);
}
VKAPI_ATTR void VKAPI_CALL m_GetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements* r) {
    L.GetImageMemoryRequirements(d, i, r);
    if (r) r->memoryTypeBits = split_bits(r->memoryTypeBits);
}
VKAPI_ATTR void VKAPI_CALL m_GetBufferMemoryRequirements2(VkDevice d, const VkBufferMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    L.GetBufferMemoryRequirements2(d, i, r);
    if (r) r->memoryRequirements.memoryTypeBits = split_bits(r->memoryRequirements.memoryTypeBits);
}
VKAPI_ATTR void VKAPI_CALL m_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2* i, VkMemoryRequirements2* r) {
    L.GetImageMemoryRequirements2(d, i, r);
    if (r) r->memoryRequirements.memoryTypeBits = split_bits(r->memoryRequirements.memoryTypeBits);
}
VKAPI_ATTR void VKAPI_CALL m_GetDeviceBufferMemoryRequirements(VkDevice d, const VkDeviceBufferMemoryRequirements* i, VkMemoryRequirements2* r) {
    L.GetDeviceBufferMemoryRequirements(d, i, r);
    if (r) r->memoryRequirements.memoryTypeBits = split_bits(r->memoryRequirements.memoryTypeBits);
}
VKAPI_ATTR void VKAPI_CALL m_GetDeviceImageMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements* i, VkMemoryRequirements2* r) {
    L.GetDeviceImageMemoryRequirements(d, i, r);
    if (r) r->memoryRequirements.memoryTypeBits = split_bits(r->memoryRequirements.memoryTypeBits);
}
VKAPI_ATTR VkResult VKAPI_CALL m_GetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t* n, VkImage* out) {
    const VkResult r = L.GetSwapchainImagesKHR(d, sc, n, out);
    if (r >= 0 && out && n) {
        std::lock_guard<std::mutex> lk(rec_mu);
        for (uint32_t i = 0; i < *n; ++i) M.swap_imgs.insert(hk(out[i]));
    }
    return r;
}

// ---- shaders, pipelines, query pools (what may write a buffer; timestamp pools) ---------------------------------------------------
bool spv_writes(const uint32_t* w, size_t bytes) {
    std::vector<wdb::mirror::spirv::StorageBinding> sb;
    if (!wdb::mirror::spirv::reflect_storage(w, bytes / 4, &sb)) return true;
    for (const auto& b : sb)
        if (b.writable && (!b.image || b.texel)) return true;
    return wdb::mirror::spirv::stores_physical(w, bytes / 4) ||
           wdb::mirror::spirv::stores_class(w, bytes / 4, wdb::mirror::spirv::kScShaderRecordBufferKHR);  // stage 0 (ray-tracing stages)
}
// Round 11 (R11-F9): the scenes' own shaders and whether each may write a buffer, read by hand from its GLSL source in
// tools/common/shaders (a storage-buffer member assigned, an atomic on one, a store through a buffer_reference): independent of
// wdb::mirror::spirv, which the layer's reflection uses too. 0 = not in the list.
uint64_t spv_hash(const uint32_t* w, size_t bytes) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < bytes / 4; ++i) {
        h ^= w[i];
        h *= 1099511628211ull;
    }
    return h ^ bytes;
}
int listed_writes(const uint32_t* w, size_t bytes) {
    struct Item {
        uint64_t h;
        size_t n;
        bool writes;
    };
    static const std::vector<Item> list = [] {
        std::vector<Item> v;
        auto add = [&](const uint32_t* a, size_t n, bool wr) { v.push_back({spv_hash(a, n), n, wr}); };
        // may write a buffer
        add(bda_read_spv, sizeof bda_read_spv, true);                      // d.w[0] = ... (buffer_reference Dst)
        add(bw_read_spv, sizeof bw_read_spv, true);                        // d.w[...] = ... (buffer_reference Dst)
        add(smoke_bda_comp_spv, sizeof smoke_bda_comp_spv, true);          // d.w[i] = ... (buffer_reference Dst)
        add(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv, true);  // s.v[0] = ... (SSBO State)
        add(smoke_desc_comp_spv, sizeof smoke_desc_comp_spv, true);        // sout.o[0] = ... (writeonly SSBO)
        add(smoke_late_comp_spv, sizeof smoke_late_comp_spv, true);        // dst.o[i] = ...
        add(smoke_split_w_comp_spv, sizeof smoke_split_w_comp_spv, true);  // d.x[i] = ...
        add(smoke_split_w_frag_spv, sizeof smoke_split_w_frag_spv, true);  // atomicAdd(cnt.n, 1)
        add(smoke_split_bw_rgen_spv, sizeof smoke_split_bw_rgen_spv, true);  // o.v[...] = ...
        add(smoke_upro_comp_spv, sizeof smoke_upro_comp_spv, true);        // o.r[0] = ...
        add(smoke_xform_comp_spv, sizeof smoke_xform_comp_spv, true);      // dst.o[i] = ... (writeonly SSBO)
        add(smoke_xq_comp_spv, sizeof smoke_xq_comp_spv, true);            // args.a[0] = ..., hv.v[...] = ...
        // write no buffer (colour outputs, storage IMAGES, read-only SSBOs)
        add(smoke_bufstate_frag_spv, sizeof smoke_bufstate_frag_spv, false);  // readonly SSBO
        add(smoke_content_frag_spv, sizeof smoke_content_frag_spv, false);
        add(smoke_gl_frag_spv, sizeof smoke_gl_frag_spv, false);
        add(smoke_gl_pass_frag_spv, sizeof smoke_gl_pass_frag_spv, false);
        add(smoke_gl_vert_spv, sizeof smoke_gl_vert_spv, false);              // readonly SSBO D
        add(smoke_load_frag_spv, sizeof smoke_load_frag_spv, false);
        add(smoke_rect_frag_spv, sizeof smoke_rect_frag_spv, false);
        add(smoke_rect_vert_spv, sizeof smoke_rect_vert_spv, false);
        add(smoke_split_rq_comp_spv, sizeof smoke_split_rq_comp_spv, false);  // imageStore only
        add(smoke_split_rgen_spv, sizeof smoke_split_rgen_spv, false);        // imageStore only
        add(smoke_split_rchit_spv, sizeof smoke_split_rchit_spv, false);
        add(smoke_split_rmiss_spv, sizeof smoke_split_rmiss_spv, false);
        add(smoke_tex_frag_spv, sizeof smoke_tex_frag_spv, false);
        add(smoke_texarr_frag_spv, sizeof smoke_texarr_frag_spv, false);
        return v;
    }();
    const uint64_t h = spv_hash(w, bytes);
    for (const Item& i : list)
        if (i.h == h && i.n == bytes) return i.writes ? 1 : -1;
    return 0;
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* m) {
    const VkResult r = L.CreateShaderModule(d, ci, a, m);
    if (r == VK_SUCCESS) {
        const bool refl = spv_writes(ci->pCode, ci->codeSize);
        const int listed = listed_writes(ci->pCode, ci->codeSize);  // round 11 (R11-F9): the list wins for the scenes' own shaders
        const bool w = listed ? listed > 0 : refl;
        if (listed) {
            std::lock_guard<std::mutex> lk(rec_mu);
            ++D.refl_list;
            if ((listed > 0) != refl) {
                ++D.refl_disagree;
                fail("seg_refl_mismatch", "module %p: the shared reflection says %s, the scene's own write list says %s", static_cast<void*>(*m),
                     refl ? "writes a buffer" : "writes no buffer", listed > 0 ? "writes a buffer" : "writes no buffer");
            }
        } else {
            std::lock_guard<std::mutex> lk(rec_mu);
            ++D.refl_only;
        }
        const bool ad = wdb::mirror::spirv::stores_physical(ci->pCode, ci->codeSize / 4);
        std::lock_guard<std::mutex> lk(rec_mu);
        M.module_writes[hk(*m)] = w;
        M.module_addr[hk(*m)] = ad;
        M.module_hash[hk(*m)] = wdb::pair::spv_hash(ci->pCode, ci->codeSize);  // round 19
    }
    return r;
}
// Round 19: the pipeline hash by pair_pipeown.h's definition from the mock's own module hashes (a library or a stage without a module the
// mock saw: 0, never named)
uint64_t mock_pipe_hash(uint32_t kind, const VkPipelineShaderStageCreateInfo* st, uint32_t n, const void* pnext) {
    for (auto* x = static_cast<const VkBaseInStructure*>(pnext); x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) return 0;
    std::vector<wdb::pair::PoStage> v;
    for (uint32_t k = 0; k < n && st; ++k) {
        wdb::pair::PoStage s;
        s.stage = static_cast<uint32_t>(st[k].stage);
        s.entry = st[k].pName ? st[k].pName : "";
        auto it = M.module_hash.find(hk(st[k].module));
        s.module = it == M.module_hash.end() ? 0 : it->second;
        s.spec_bad = !wdb::pair::po_spec(st[k].pSpecializationInfo, s.spec);
        v.push_back(std::move(s));
    }
    return wdb::pair::pipe_hash(kind, std::move(v), {});
}
// Round 19: a pipeline WDB_PAIR_PIPE_OWNER names (and _KEEP does not)
bool po_named(uint64_t p) {
    if (!K.po_on) return false;
    auto it = M.pipe_hash.find(p);
    return it != M.pipe_hash.end() && it->second && K.po_named.count(it->second) && !K.po_keep.count(it->second);
}
bool stage_writes(const VkPipelineShaderStageCreateInfo& st) {
    auto it = M.module_writes.find(hk(st.module));
    return it == M.module_writes.end() || it->second;
}
bool stage_addr(const VkPipelineShaderStageCreateInfo& st) {  // round 8
    auto it = M.module_addr.find(hk(st.module));
    return it == M.module_addr.end() || it->second;
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                                         const VkAllocationCallbacks* a, VkPipeline* p) {
    const VkResult r = L.CreateGraphicsPipelines(d, c, n, ci, a, p);
    std::lock_guard<std::mutex> lk(rec_mu);
    for (uint32_t i = 0; r >= 0 && i < n; ++i) {
        if (!p[i]) continue;
        bool w = false, ad = false;
        for (uint32_t k = 0; k < ci[i].stageCount; ++k) {
            w = w || stage_writes(ci[i].pStages[k]);
            ad = ad || stage_addr(ci[i].pStages[k]);
        }
        M.pipe_writes[hk(p[i])] = w;
        M.pipe_cls.erase(hk(p[i]));  // round 10: a new pipeline is BOTH until the layer hands its class (a reused handle forgets the old)
        M.pipe_addr[hk(p[i])] = ad;
        M.pipe_hash[hk(p[i])] = mock_pipe_hash(wdb::pair::kPoGraphics, ci[i].pStages, ci[i].stageCount, ci[i].pNext);  // round 19
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                                        const VkAllocationCallbacks* a, VkPipeline* p) {
    const VkResult r = L.CreateComputePipelines(d, c, n, ci, a, p);
    std::lock_guard<std::mutex> lk(rec_mu);
    for (uint32_t i = 0; r >= 0 && i < n; ++i)
        if (p[i]) {
            M.pipe_hash[hk(p[i])] = mock_pipe_hash(wdb::pair::kPoCompute, &ci[i].stage, 1, ci[i].pNext);  // round 19
            M.pipe_writes[hk(p[i])] = stage_writes(ci[i].stage);
            M.pipe_cls.erase(hk(p[i]));  // round 10: a new pipeline is BOTH until the layer hands its class (a reused handle forgets the old)
            M.pipe_addr[hk(p[i])] = stage_addr(ci[i].stage);
        }
    return r;
}
// stage 0: ray-tracing pipelines, the mock's own reflection (every stage; every library, from pLibraryInfo and the pNext chain)
VKAPI_ATTR VkResult VKAPI_CALL m_CreateRayTracingPipelinesKHR(VkDevice d, VkDeferredOperationKHR op, VkPipelineCache c, uint32_t n,
                                                              const VkRayTracingPipelineCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkPipeline* p) {
    const VkResult r = L.CreateRayTracingPipelinesKHR(d, op, c, n, ci, a, p);
    if (r < 0 || r == VK_OPERATION_DEFERRED_KHR) return r;
    std::lock_guard<std::mutex> lk(rec_mu);
    for (uint32_t i = 0; i < n; ++i) {
        if (!p[i]) continue;
        bool w = false;
        for (uint32_t k = 0; k < ci[i].stageCount; ++k) w = w || stage_writes(ci[i].pStages[k]);
        auto libs = [&](const VkPipelineLibraryCreateInfoKHR* li) {
            for (uint32_t k = 0; li && k < li->libraryCount; ++k) {
                auto it = M.pipe_writes.find(hk(li->pLibraries[k]));
                w = w || it == M.pipe_writes.end() || it->second;
            }
        };
        libs(ci[i].pLibraryInfo);
        for (auto* x = static_cast<const VkBaseInStructure*>(ci[i].pNext); x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) libs(reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(x));
        M.pipe_writes[hk(p[i])] = w;
        M.pipe_cls.erase(hk(p[i]));  // round 10: a new pipeline is BOTH until the layer hands its class (a reused handle forgets the old)
        bool ad = false;
        for (uint32_t k = 0; k < ci[i].stageCount; ++k) ad = ad || stage_addr(ci[i].pStages[k]);
        M.pipe_addr[hk(p[i])] = ad;  // (round 8: libraries not followed; the scenes use none)
        ++D.rt_pipes;
        if (w) ++D.rt_pipes_write;
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo* ci, const VkAllocationCallbacks* a, VkQueryPool* q) {
    const VkResult r = L.CreateQueryPool(d, ci, a, q);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(rec_mu);
        M.qpool_ts[hk(*q)] = ci->queryType == VK_QUERY_TYPE_TIMESTAMP;
        M.qpool_type[hk(*q)] = static_cast<uint32_t>(ci->queryType);
        M.qp_cls.erase(hk(*q));  // round 11: a reused handle starts clean
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL m_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks* a, VkSemaphore* sem) {
    const VkResult r = L.CreateSemaphore(d, ci, a, sem);
    if (r == VK_SUCCESS) {
        bool tl = false;
        for (auto* p = ci ? static_cast<const VkBaseInStructure*>(ci->pNext) : nullptr; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
                tl = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(p)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        std::lock_guard<std::mutex> lk(mu);
        const uint64_t k = hk(*sem);
        Y.tl.erase(k);
        Y.bin.erase(k);
        if (tl) Y.timeline.insert(k);
        else Y.timeline.erase(k);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroySemaphore(VkDevice d, VkSemaphore sem, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(mu);
        Y.timeline.erase(hk(sem));
        Y.tl.erase(hk(sem));
        Y.bin.erase(hk(sem));
    }
    L.DestroySemaphore(d, sem, a);
}

// ---- command buffers ----------------------------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL m_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    const VkResult r = L.AllocateCommandBuffers(d, ai, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(rec_mu);
        for (uint32_t i = 0; i < ai->commandBufferCount; ++i) {
            CbRec c;
            c.secondary = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            M.cbs[out[i]] = c;
        }
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer* cbs) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        for (uint32_t i = 0; i < n; ++i) M.cbs.erase(cbs[i]);
    }
    L.FreeCommandBuffers(d, p, n, cbs);
}
void reset_rec(CbRec& r) {
    const bool sec = r.secondary;
    r = CbRec{};
    r.secondary = sec;
}
VKAPI_ATTR VkResult VKAPI_CALL m_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        if (CbRec* r = rec(cb)) {
            reset_rec(*r);
            if (r->secondary && bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) r->rdepth = 1;
            r->simultaneous = bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
        }
    }
    return L.BeginCommandBuffer(cb, bi);
}
VKAPI_ATTR VkResult VKAPI_CALL m_EndCommandBuffer(VkCommandBuffer cb) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        if (CbRec* r = rec(cb)) r->ended = true;
    }
    return L.EndCommandBuffer(cb);
}
// ---- round 10 (spec 6): the split entry points, as the driver offers them (INTERFACE.md 2.9) -------------------------------------
// The mock's own split answer for one recording (the driver's rules that apply to what the mock sees).
uint32_t split_reason(const CbRec& r) {
    if (r.secondary || r.exec_sec) return VK_PAIR_NOT_SPLIT_SECONDARY_WDB;
    if (r.simultaneous) return VK_PAIR_NOT_SPLIT_SIMULTANEOUS_WDB;
    if (r.nonocc_query) return VK_PAIR_NOT_SPLIT_QUERY_WDB;
    if (K.cards < 2) return VK_PAIR_NOT_SPLIT_NOT_PAIRED_WDB;
    if (K.split_not) return K.split_not;
    if (!r.owner_work && !r.owner_writes) return VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB;
    return VK_PAIR_NOT_SPLIT_NONE_WDB;
}
bool split_supported() { return K.spec >= 6 && !K.split_unsup && K.cards >= 2; }
VKAPI_ATTR void VKAPI_CALL m_SetPipelinePairClassWDB(VkDevice, VkPipeline p, uint32_t cls) {
    std::lock_guard<std::mutex> lk(rec_mu);
    ++D.pipe_cls;
    if (cls == VK_PAIR_CLASS_OWNER_WDB) ++D.pipe_owner;
    if (!split_supported()) {
        ++D.split_unsup;
        fail("split_unsup", "vkSetPipelinePairClassWDB while the driver reports no split support");
    }
    M.pipe_cls[hk(p)] = cls == VK_PAIR_CLASS_OWNER_WDB ? 1u : 0u;
}
VKAPI_ATTR void VKAPI_CALL m_CmdSetPairClassWDB(VkCommandBuffer cb, uint32_t cls) {
    std::lock_guard<std::mutex> lk(rec_mu);
    ++D.cls_calls;
    if (!split_supported()) {
        ++D.split_unsup;
        fail("split_unsup", "vkCmdSetPairClassWDB while the driver reports no split support");
    }
    if (CbRec* r = rec(cb)) {
        r->npc = cls == VK_PAIR_CLASS_OWNER_WDB ? 1u : 0u;
        ++r->split_calls;
    }
}
VKAPI_ATTR VkResult VKAPI_CALL m_GetCommandBufferPairInfoWDB(VkCommandBuffer cb, VkPairCommandBufferInfoWDB* i) {
    if (!i || i->sType != VK_STRUCTURE_TYPE_PAIR_CMDBUF_INFO_WDB) return VK_ERROR_INITIALIZATION_FAILED;
    std::lock_guard<std::mutex> lk(rec_mu);
    const CbRec* r = rec(cb);
    if (!r || !r->ended) return VK_NOT_READY;
    ++D.cbinfo;
    const uint32_t why = split_reason(*r);
    i->split = why == VK_PAIR_NOT_SPLIT_NONE_WDB ? VK_TRUE : VK_FALSE;
    i->notSplitReason = why;
    i->ownerWork = r->owner_work;
    i->bothWork = r->both_work;
    i->ownerWrites = r->owner_writes;
    i->forcedBoth = r->forced_both;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    {
        std::lock_guard<std::mutex> lk(rec_mu);
        if (CbRec* r = rec(cb)) reset_rec(*r);
    }
    return L.ResetCommandBuffer(cb, f);
}
VKAPI_ATTR VkResult VKAPI_CALL m_ResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {
    return L.ResetCommandPool(d, p, f);  // the next vkBeginCommandBuffer resets each record
}
// ---- stage 0 (WDBPAIR_SEG): the class checks ---------------------------------------------------------------------------------------
// The layer's test entry: the class of the command that follows on this command buffer.
VKAPI_ATTR void VKAPI_CALL m_CmdPairTestClassWDB(VkCommandBuffer cb, uint32_t cls, uint32_t kind) {
    std::lock_guard<std::mutex> lk(rec_mu);
    if (CbRec* r = rec(cb)) {
        r->pend_cls = cls;
        r->pend_kind = kind;
        if (cls) r->classed = true;  // (class 0: the layer's own next command, round 7)
    }
}
// What the mock requires of a command's class: 0 nothing (either is safe), 1 OWNER (a one-writer result), 2 BOTH (a buffer write), 3 BOTH (structure work),
// 4 BOTH (round 10: an upload a twin would replay on the other card).
// Returns the layer's class (0: none given).
// Round 10 (WDBPAIR_SPLIT=1): the class is the one the driver would use (split_class), and the counts the driver reports are kept.
uint32_t split_class(CbRec& R, uint32_t kind, const char* what);
uint32_t seg_check(CbRec& R, VkCommandBuffer cb, uint32_t kind, int need, const char* what) {
    // (the counts of vkGetCommandBufferPairInfoWDB also without WDBPAIR_SPLIT: a non-pipeline command under OWNER)
    if (!K.split && K.spec >= 6 && kind >= 4 && kind <= 14 && kind != 11 && kind != 12 && kind != 13 && R.npc == 1) ++R.owner_writes;
    if (K.split) {
        if (kind == 15) return 0;  // vkCmdExecuteCommands: no class (the primary is not split, reason 3)
        uint32_t c = split_class(R, kind, what);
        if (need == 1 && c == 2 && R.split_calls == 0) {  // no class call in this recording at all: the layer's own (GPUTIME stamps)
            ++D.seg_layer_cmds;
            return c;
        }
        if (kind == 13 && need == 1) need = 0;  // structure property writes: BOTH by the driver's floor whatever was handed
        if (need == 4 && c == 1) {
            ++D.seg_upload_owner;
            fail("seg_upload_owner", "cb=%p kind=%u (%s): an upload into a device-local image classed OWNER: the other card never gets it", static_cast<void*>(cb), kind, what);
        }
        if (need == 4) need = 0;
        R.pend_cls = R.pend_kind = 0;
        R.pend_cls = c;
        R.pend_kind = kind;
        R.classed = true;
    } else if (need == 4) {
        need = 0;  // (stage 0: an image write either way)
    }
    if (!K.seg && !K.split) return 0;
    const bool have = R.pend_kind != 0 && R.pend_kind == kind;
    const uint32_t c = have ? R.pend_cls : 0;
    R.pend_cls = R.pend_kind = 0;
    if (have && c == 0) {  // the layer's own command inside an application command buffer (SEGTIME's stamps): not checked
        ++D.seg_layer_cmds;
        return 0;
    }
    if (!have) {
        if (!R.classed) {
            ++D.seg_layer_cmds;  // a layer-made command buffer (twin, stamps, diagnostics): not classed by design
            return 0;
        }
        ++D.seg_unclassed;
        fail("seg_unclassed", "cb=%p kind=%u (%s): no class from the layer", static_cast<void*>(cb), kind, what);
        return 0;
    }
    ++D.seg_cmds;
    ++(c == 1 ? D.seg_owner : D.seg_both);
    if (need == 2 && c == 1) {
        ++D.seg_bufw_owner;
        fail("seg_bufw_owner", "cb=%p kind=%u (%s): a buffer write classed OWNER: the other card would miss it", static_cast<void*>(cb), kind, what);
    } else if (need == 3 && c == 1) {
        ++D.seg_accel_owner;
        fail("seg_accel_owner", "cb=%p kind=%u (%s): structure work classed OWNER", static_cast<void*>(cb), kind, what);
    } else if (need == 1 && c == 2) {
        ++D.seg_side_both;
        fail("seg_side_both", "cb=%p kind=%u (%s): a one-writer result classed BOTH (two writers)", static_cast<void*>(cb), kind, what);
    } else if (need == 0 && c == 2) {
        ++D.seg_both_extra;
    }
    return c;
}
bool pipe_may_write(uint64_t p) {
    auto it = M.pipe_writes.find(p);
    return it == M.pipe_writes.end() || it->second;
}
// Round 10: the class the DRIVER gives a command (1 OWNER, 2 BOTH) and the counts vkGetCommandBufferPairInfoWDB reports (the mock's,
// per command: the driver's ownerWrites counts COND_EXEC blocks, which may be more than one per command). Work commands take
// R.work_cls (set by seg_work from the bound pipeline); structure commands are BOTH whatever was set (the floor, counted forced_both
// when OWNER was set); every other classed command the current non-pipeline class.
uint32_t split_class(CbRec& R, uint32_t kind, const char*) {
    if (kind >= 1 && kind <= 3) {
        if (R.work_cls == 1) ++R.owner_work;
        else ++R.both_work;
        return R.work_cls ? R.work_cls : 2;
    }
    if (kind == 11 || kind == 12 || kind == 13) {  // the handed class is checked; the driver runs these BOTH (seg_accel: the split world)
        if (R.npc == 1) ++R.forced_both;
        return R.npc == 1 ? 1 : 2;
    }
    if (R.npc == 1) ++R.owner_writes;
    return R.npc == 1 ? 1 : 2;
}
// a draw / dispatch / trace: the bound pipeline's reflection; the structures in the sets bound at that bind point are read (ray query, trace)
void seg_work(CbRec& R, VkCommandBuffer cb, uint32_t kind, int bp, const char* what) {
    if (kind == 3) R.trace = true;
    if (K.spec >= 6) {  // round 10: the driver's class of this work command (the bound pipeline's; BOTH under transform feedback)
        auto it = M.pipe_cls.find(R.bound[bp]);
        const bool owner = it != M.pipe_cls.end() && it->second == 1;
        R.work_cls = owner && !(bp == 0 && R.xfb) ? 1 : 2;
        if (owner && bp == 0 && R.xfb) ++R.forced_both;
        if (!K.split) {  // (the counts the driver reports, also without the checks)
            if (R.work_cls == 1) ++R.owner_work;
            else ++R.both_work;
        }
        if (R.occ_both && R.work_cls == 1) R.occ_both_owner = true;  // round 13 (split_qocc)
    }
    if (!K.seg && !K.split) return;
    const bool w = pipe_may_write(R.bound[bp]) || (bp == 0 && R.xfb);
    // round 19: a buffer writer WDB_PAIR_PIPE_OWNER names may be OWNER (not seg_bufw_owner); counted by class
    const bool nm = w && !(bp == 0 && R.xfb) && po_named(R.bound[bp]);
    const uint32_t c = seg_check(R, cb, kind, w && !nm ? 2 : 0, what);
    if (c == 1) ++R.owner_cmds;
    if (nm && c) {
        ++(c == 1 ? R.po_owner : R.po_both);
        ++(c == 1 ? D.po_owner_cmds : D.po_both_cmds);
    }
    if (!c) return;
    CbRec::SegOp op;
    op.cls = c;
    for (uint64_t set : R.sets[bp]) {
        auto it = M.dset_as.find(set);
        if (set && it != M.dset_as.end()) op.r.insert(op.r.end(), it->second.begin(), it->second.end());
    }
    if (!op.r.empty()) R.seg_ops.push_back(std::move(op));
}
// structure work: written (and read: an update's source, a copy's source)
void seg_accel(CbRec& R, VkCommandBuffer cb, uint32_t kind, std::vector<uint64_t> w, std::vector<uint64_t> r, const char* what) {
    if (!K.seg && !K.split) return;
    const uint32_t c = seg_check(R, cb, kind, 3, what);
    if (!c) return;
    CbRec::SegOp op;
    op.cls = K.split ? 2u : c;  // round 10: the driver runs structure work on both cards whatever was handed (its floor)
    op.w = std::move(w);
    op.r = std::move(r);
    R.seg_ops.push_back(std::move(op));
}

// One intercept: the model under rec_mu, then lavapipe.
#define M_CMD(name, params, args, body)                     \
    VKAPI_ATTR void VKAPI_CALL m_##name params {             \
        {                                                    \
            std::lock_guard<std::mutex> lk(rec_mu);          \
            if (CbRec* rp_ = rec(cb)) {                      \
                CbRec& R = *rp_;                             \
                body;                                        \
            }                                                \
        }                                                    \
        L.name args;                                         \
    }
M_CMD(CmdExecuteCommands, (VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* s), (cb, n, s), {
    for (uint32_t i = 0; i < n; ++i) {
        const CbRec* x = rec(s[i]);
        if (!x) continue;
        R.render |= x->render;
        R.imgw |= x->imgw;
        R.swapw |= x->swapw;
        R.bufw |= x->bufw;
        R.side |= x->side;
        R.ts |= x->ts;
        R.hvdst |= x->hvdst;
        R.bufw_bind |= x->bufw_bind;
        R.hvset |= x->hvset;
        R.event |= x->event;
        R.addr |= x->addr;
        R.xacc.insert(R.xacc.end(), x->xacc.begin(), x->xacc.end());
        R.gq.insert(R.gq.end(), x->gq.begin(), x->gq.end());  // round 14
        R.hv_n += x->hv_n;
        R.gw_rb_n += x->gw_rb_n;
        R.gpuwait |= x->gpuwait;
        R.accel |= x->accel;
        R.accel_hv |= x->accel_hv;
        R.as_ops.insert(R.as_ops.end(), x->as_ops.begin(), x->as_ops.end());
        R.asq.insert(R.asq.end(), x->asq.begin(), x->asq.end());
        R.seg_ops.insert(R.seg_ops.end(), x->seg_ops.begin(), x->seg_ops.end());  // stage 0
        for (uint64_t k : x->qps) qp_note(R.qps, k);  // round 11
        for (uint64_t k : x->qps_both) qp_note(R.qps_both, k);
        for (uint64_t k : x->qps_bc) qp_note(R.qps_bc, k);  // round 13
        R.occ_both_owner |= x->occ_both_owner;
        R.ndisp += x->ndisp;
        R.ndraw += x->ndraw;
        if (R.rdepth == 0) R.ops.insert(R.ops.end(), x->ops.begin(), x->ops.end());
    }
    R.exec_sec = true;  // round 10: the driver does not split a primary that executes secondaries (reason 3)
    seg_check(R, cb, 15, 0, "execute commands");
})
M_CMD(CmdBindPipeline, (VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p), (cb, bp, p), {
    R.render = true;
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS || bp == VK_PIPELINE_BIND_POINT_COMPUTE) R.imgw = true;  // SN2 P2
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) R.bound[0] = hk(p);
    else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) R.bound[1] = hk(p);
    else if (bp == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) R.bound[2] = hk(p);
    auto it = M.pipe_writes.find(hk(p));
    if (it == M.pipe_writes.end() || it->second) R.bufw = R.bufw_bind = true;
    auto ia = M.pipe_addr.find(hk(p));
    if (ia == M.pipe_addr.end() || ia->second) R.addr = true;
})
M_CMD(CmdBindDescriptorSets, (VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t n, const VkDescriptorSet* sets,
                              uint32_t nd, const uint32_t* dyn),
      (cb, bp, l, f, n, sets, nd, dyn), {
          for (uint32_t i = 0; i < n; ++i) {
              auto it = M.dset_hv.find(hk(sets[i]));
              if (it != M.dset_hv.end() && it->second) R.hvset = true;
          }
          const int bpi = bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : bp == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR ? 2 : -1;
          for (uint32_t i = 0; bpi >= 0 && i < n && f + i < 8; ++i) R.sets[bpi][f + i] = hk(sets[i]);
      })
// round 12: descriptor buffers (Model::db_hv)
M_CMD(CmdBindDescriptorBuffersEXT, (VkCommandBuffer cb, uint32_t n, const VkDescriptorBufferBindingInfoEXT* bi), (cb, n, bi), {
    ++M.db_binds;
    if (M.db_hv && !R.hvset) {
        R.hvset = true;
        ++M.db_hv_cbs;
    }
})
M_CMD(CmdSetDescriptorBufferOffsetsEXT, (VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t n, const uint32_t* idx,
                                         const VkDeviceSize* off),
      (cb, bp, l, f, n, idx, off), {
          ++M.db_offsets;
          if (M.db_hv && !R.hvset) {
              R.hvset = true;
              ++M.db_hv_cbs;
          }
      })
M_CMD(CmdBeginRendering, (VkCommandBuffer cb, const VkRenderingInfo* ri), (cb, ri), {
    R.render = true;
    img_scope(R, rendering_swap(ri));
    ++R.rdepth;
})
M_CMD(CmdEndRendering, (VkCommandBuffer cb), (cb), {
    if (R.rdepth) --R.rdepth;
})
M_CMD(CmdBeginRenderPass, (VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents c), (cb, bi, c), {
    // not "render": a twin replays legacy render passes empty (their layout transitions); the pipeline bind marks render work
    op(R, h_xfer(20, hk(bi->renderPass), hk(bi->framebuffer)));
    img_scope(R, renderpass_swap(bi));
    ++R.rdepth;
})
M_CMD(CmdBeginRenderPass2, (VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si), (cb, bi, si), {
    // not "render": a twin replays legacy render passes empty (their layout transitions); the pipeline bind marks render work
    op(R, h_xfer(20, hk(bi->renderPass), hk(bi->framebuffer)));
    img_scope(R, renderpass_swap(bi));
    ++R.rdepth;
})
M_CMD(CmdNextSubpass, (VkCommandBuffer cb, VkSubpassContents c), (cb, c), {
    if (R.rdepth == 1) R.ops.push_back(h_xfer(21, 0, 0));
})
M_CMD(CmdNextSubpass2, (VkCommandBuffer cb, const VkSubpassBeginInfo* si, const VkSubpassEndInfo* ei), (cb, si, ei), {
    if (R.rdepth == 1) R.ops.push_back(h_xfer(21, 0, 0));
})
M_CMD(CmdEndRenderPass, (VkCommandBuffer cb), (cb), {
    if (R.rdepth) --R.rdepth;
    op(R, h_xfer(22, 0, 0));
})
M_CMD(CmdEndRenderPass2, (VkCommandBuffer cb, const VkSubpassEndInfo* ei), (cb, ei), {
    if (R.rdepth) --R.rdepth;
    op(R, h_xfer(22, 0, 0));
})
M_CMD(CmdBeginQuery, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f), (cb, q, i, f), {
    R.side = true;
    xacc(R, hk(q), kXw);
    R.gq.push_back({hk(q), kXw});  // round 14
    {  // round 10: the driver splits only command buffers whose queries are occlusion queries (reason 2)
        auto it = M.qpool_type.find(hk(q));
        if (it == M.qpool_type.end() || it->second != VK_QUERY_TYPE_OCCLUSION) R.nonocc_query = true;
    }
    qp_note_cls(R, hk(q));
    // round 13 (split_qocc; no class call needed before it: BOTH is the class at vkBeginCommandBuffer)
    if (K.spec >= 6 && R.npc == 0 && !qpool_is_ts(hk(q))) ++R.occ_both;
    seg_check(R, cb, 9, 1, "begin query");
})
M_CMD(CmdEndQuery, (VkCommandBuffer cb, VkQueryPool q, uint32_t i), (cb, q, i), {
    R.side = true;
    R.qw.push_back({hk(q), i, 0});  // P4-DIAG G
    xacc(R, hk(q), kXw);
    R.gq.push_back({hk(q), kXw});  // round 14
    qp_note_cls(R, hk(q));
    if (R.occ_both) --R.occ_both;
    seg_check(R, cb, 9, 1, "end query");
})
M_CMD(CmdResetQueryPool, (VkCommandBuffer cb, VkQueryPool q, uint32_t f, uint32_t n), (cb, q, f, n), {
    if (n) R.qw.push_back({hk(q), f, n});  // P4-DIAG G
    auto it = M.qpool_ts.find(hk(q));
    if (it != M.qpool_ts.end() && it->second) R.ts = true;
    else R.side = true;
    xacc(R, hk(q), kXw);
    R.gq.push_back({hk(q), kXw});  // round 14
    qp_note_cls(R, hk(q));
    seg_check(R, cb, 9, (K.split && qpool_is_ts(hk(q))) ? 0 : 1, "reset query pool");  // round 13: a timestamp pool's: either class
})
M_CMD(CmdWriteTimestamp, (VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool q, uint32_t i), (cb, st, q, i), {
    R.ts = true;
    R.qw.push_back({hk(q), i, 0});  // P4-DIAG G
    xacc(R, hk(q), kXw);
    R.gq.push_back({hk(q), kXw});  // round 14
    qp_note_cls(R, hk(q));
    seg_check(R, cb, 8, K.split ? 0 : 1, "timestamp");  // round 13: both cards may write a timestamp slot (as a whole list does)
})
M_CMD(CmdWriteTimestamp2, (VkCommandBuffer cb, VkPipelineStageFlags2 st, VkQueryPool q, uint32_t i), (cb, st, q, i), {
    R.ts = true;
    R.qw.push_back({hk(q), i, 0});  // P4-DIAG G
    xacc(R, hk(q), kXw);
    R.gq.push_back({hk(q), kXw});  // round 14
    qp_note_cls(R, hk(q));
    seg_check(R, cb, 8, K.split ? 0 : 1, "timestamp2");
})
M_CMD(CmdCopyQueryPoolResults,
      (VkCommandBuffer cb, VkQueryPool q, uint32_t f, uint32_t n, VkBuffer d, VkDeviceSize o, VkDeviceSize s, VkQueryResultFlags fl),
      (cb, q, f, n, d, o, s, fl), {
          if (buf_is_hv(d)) {
              R.hvdst = true;
              ++R.hv_n;  // round 14
              if ((fl & VK_QUERY_RESULT_WAIT_BIT) && M.buf_rb.count(hk(d))) ++R.gw_rb_n;
          } else {
              R.bufw = true;
          }
          if (fl & VK_QUERY_RESULT_WAIT_BIT) R.gq.push_back({hk(q), static_cast<uint8_t>(kXr | kXgw)});  // round 14
          xacc(R, hk(q), static_cast<uint8_t>(kXr | ((fl & VK_QUERY_RESULT_WAIT_BIT) ? kXgw : 0)));
          if (fl & VK_QUERY_RESULT_WAIT_BIT) R.gpuwait = true;  // round 10 (split_vouch)
          if (fl & VK_QUERY_RESULT_WAIT_BIT) R.qwait.push_back({hk(q), f, n});  // P4-DIAG G
          qp_note_cls(R, hk(q));
          xbuf(R, d, kXw);
          // OWNER wherever it goes (the other card never wrote the slots), except a timestamp pool's under round 13: either class
          seg_check(R, cb, 7, (K.split && qpool_is_ts(hk(q))) ? 0 : 1, "query-result copy");
      })
M_CMD(CmdSetEvent, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s), (cb, e, s), { R.side = R.event = true; xacc(R, hk(e), kXw); R.evset.push_back(hk(e)); })
M_CMD(CmdSetEvent2, (VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* d), (cb, e, d), { R.side = R.event = true; xacc(R, hk(e), kXw); R.evset.push_back(hk(e)); })
M_CMD(CmdResetEvent, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s), (cb, e, s), { R.side = R.event = true; xacc(R, hk(e), kXw); })
M_CMD(CmdResetEvent2, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags2 s), (cb, e, s), { R.side = R.event = true; xacc(R, hk(e), kXw); })
M_CMD(CmdWaitEvents,
      (VkCommandBuffer cb, uint32_t ne, const VkEvent* e, VkPipelineStageFlags s, VkPipelineStageFlags d, uint32_t nm, const VkMemoryBarrier* m,
       uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im),
      (cb, ne, e, s, d, nm, m, nb, b, ni, im), {
          R.side = R.event = true;
          for (uint32_t k = 0; e && k < ne; ++k) {
              xacc(R, hk(e[k]), kXr | kXgw);
              R.evwait.push_back(hk(e[k]));  // P4-DIAG G
          }
          if (nm || nb || ni) op(R, h_barrier1(nm, m, nb, b, ni, im));  // the twin's barrier (PMR-15)
      })
M_CMD(CmdWaitEvents2, (VkCommandBuffer cb, uint32_t ne, const VkEvent* e, const VkDependencyInfo* d), (cb, ne, e, d), {
    R.side = R.event = true;
    for (uint32_t k = 0; e && k < ne; ++k) {
        xacc(R, hk(e[k]), kXr | kXgw);
        R.evwait.push_back(hk(e[k]));  // P4-DIAG G
    }
    for (uint32_t i = 0; d && i < ne; ++i)
        if (d[i].memoryBarrierCount || d[i].bufferMemoryBarrierCount || d[i].imageMemoryBarrierCount) op(R, h_barrier2(&d[i]));
})
M_CMD(CmdPipelineBarrier,
      (VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb,
       const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im),
      (cb, s, d, f, nm, m, nb, b, ni, im), { op(R, h_barrier1(nm, m, nb, b, ni, im)); })
M_CMD(CmdPipelineBarrier2, (VkCommandBuffer cb, const VkDependencyInfo* d), (cb, d), { op(R, h_barrier2(d)); })
M_CMD(CmdCopyBuffer, (VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* r), (cb, s, d, n, r), {
    if (buf_twin(d, R)) op(R, h_xfer(3, hk(d), n, hk(s)));
    xbuf(R, s, kXr);
    xbuf(R, d, kXw);
    seg_check(R, cb, 4, buf_is_hv(d) ? 1 : 2, "copy buffer");
})
M_CMD(CmdCopyBuffer2, (VkCommandBuffer cb, const VkCopyBufferInfo2* i), (cb, i), {
    if (buf_twin(i->dstBuffer, R)) op(R, h_xfer(3, hk(i->dstBuffer), i->regionCount, hk(i->srcBuffer)));
    xbuf(R, i->srcBuffer, kXr);
    xbuf(R, i->dstBuffer, kXw);
    seg_check(R, cb, 4, buf_is_hv(i->dstBuffer) ? 1 : 2, "copy buffer2");
})
M_CMD(CmdFillBuffer, (VkCommandBuffer cb, VkBuffer d, VkDeviceSize o, VkDeviceSize sz, uint32_t v), (cb, d, o, sz, v), {
    if (buf_twin(d, R)) op(R, h_xfer(4, hk(d), o, v));
    xbuf(R, d, kXw);
    seg_check(R, cb, 4, buf_is_hv(d) ? 1 : 2, "fill buffer");
})
M_CMD(CmdUpdateBuffer, (VkCommandBuffer cb, VkBuffer d, VkDeviceSize o, VkDeviceSize sz, const void* p), (cb, d, o, sz, p), {
    if (buf_twin(d, R)) op(R, h_xfer(5, hk(d), o, sz));
    xbuf(R, d, kXw);
    seg_check(R, cb, 4, buf_is_hv(d) ? 1 : 2, "update buffer");
})
M_CMD(CmdCopyImage, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r),
      (cb, s, sl, d, dl, n, r), {
          if (img_twin(d, R)) op(R, h_xfer(6, hk(d), n, hk(s)));
    seg_check(R, cb, 5, img_need(d, R), "copy image");
      })
M_CMD(CmdCopyImage2, (VkCommandBuffer cb, const VkCopyImageInfo2* i), (cb, i), {
    if (img_twin(i->dstImage, R)) op(R, h_xfer(6, hk(i->dstImage), i->regionCount, hk(i->srcImage)));
    seg_check(R, cb, 5, img_need(i->dstImage, R), "copy image2");
})
M_CMD(CmdCopyBufferToImage, (VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy* r), (cb, s, d, l, n, r), {
    if (img_twin(d, R)) op(R, h_xfer(7, hk(d), n, hk(s)));
    xbuf(R, s, kXr);
    seg_check(R, cb, 5, img_need(d, R), "buffer to image");
})
M_CMD(CmdCopyBufferToImage2, (VkCommandBuffer cb, const VkCopyBufferToImageInfo2* i), (cb, i), {
    if (img_twin(i->dstImage, R)) op(R, h_xfer(7, hk(i->dstImage), i->regionCount, hk(i->srcBuffer)));
    xbuf(R, i->srcBuffer, kXr);
    seg_check(R, cb, 5, img_need(i->dstImage, R), "buffer to image2");
})
M_CMD(CmdCopyImageToBuffer, (VkCommandBuffer cb, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy* r), (cb, s, l, d, n, r), {
    if (buf_is_hv(d)) {
        R.hvdst = true;
        ++R.hv_n;  // round 14
    } else {
        R.bufw = true;
        op(R, h_xfer(8, hk(d), n, hk(s)));
    }
    xbuf(R, d, kXw);
    seg_check(R, cb, 6, buf_is_hv(d) ? 1 : 2, "image to buffer");
})
M_CMD(CmdCopyImageToBuffer2, (VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i), (cb, i), {
    if (buf_is_hv(i->dstBuffer)) {
        R.hvdst = true;
        ++R.hv_n;  // round 14
    } else {
        R.bufw = true;
        op(R, h_xfer(8, hk(i->dstBuffer), i->regionCount, hk(i->srcImage)));
    }
    xbuf(R, i->dstBuffer, kXw);
    seg_check(R, cb, 6, buf_is_hv(i->dstBuffer) ? 1 : 2, "image to buffer2");
})
M_CMD(CmdBlitImage, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r, VkFilter f),
      (cb, s, sl, d, dl, n, r, f), {
          if (img_twin(d, R)) op(R, h_xfer(9, hk(d), n, hk(s)));
    seg_check(R, cb, 5, img_need(d, R), "blit");
      })
M_CMD(CmdBlitImage2, (VkCommandBuffer cb, const VkBlitImageInfo2* i), (cb, i), {
    if (img_twin(i->dstImage, R)) op(R, h_xfer(9, hk(i->dstImage), i->regionCount, hk(i->srcImage)));
    seg_check(R, cb, 5, img_need(i->dstImage, R), "blit2");
})
M_CMD(CmdResolveImage, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve* r),
      (cb, s, sl, d, dl, n, r), {
          if (img_twin(d, R)) op(R, h_xfer(10, hk(d), n, hk(s)));
    seg_check(R, cb, 5, img_need(d, R), "resolve");
      })
M_CMD(CmdResolveImage2, (VkCommandBuffer cb, const VkResolveImageInfo2* i), (cb, i), {
    if (img_twin(i->dstImage, R)) op(R, h_xfer(10, hk(i->dstImage), i->regionCount, hk(i->srcImage)));
    seg_check(R, cb, 5, img_need(i->dstImage, R), "resolve2");
})
M_CMD(CmdClearColorImage, (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t n, const VkImageSubresourceRange* r),
      (cb, i, l, v, n, r), {
          if (img_twin(i, R)) op(R, h_xfer(11, hk(i), n, v ? v->uint32[0] : 0));
    seg_check(R, cb, 5, img_need(i, R), "clear color");
      })
M_CMD(CmdClearDepthStencilImage,
      (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* v, uint32_t n, const VkImageSubresourceRange* r),
      (cb, i, l, v, n, r), {
          if (img_twin(i, R)) op(R, h_xfer(12, hk(i), n));
    seg_check(R, cb, 5, img_need(i, R), "clear depth");
      })
// round 7: clears inside a render scope (image-only: either class is safe; checked so that a class the layer gives it is consumed here)
M_CMD(CmdClearAttachments, (VkCommandBuffer cb, uint32_t na, const VkClearAttachment* a, uint32_t nr, const VkClearRect* rc), (cb, na, a, nr, rc), {
    R.imgw = true;  // SN2 P2
    seg_check(R, cb, 14, 0, "clear attachments");
})
M_CMD(CmdBeginTransformFeedbackEXT, (VkCommandBuffer cb, uint32_t f, uint32_t n, const VkBuffer* b, const VkDeviceSize* o), (cb, f, n, b, o), {
    R.bufw = true;
    R.xfb = true;
})
// ruling 89d: the mock's own dispatch / draw count
M_CMD(CmdDispatch, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z), { ++R.ndisp; seg_work(R, cb, 2, 1, "dispatch"); })
M_CMD(CmdDispatchBase, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, c, x, y, z), {
    ++R.ndisp;
    seg_work(R, cb, 2, 1, "dispatch base");
})
M_CMD(CmdDispatchIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (cb, b, o), { ++R.ndisp; seg_work(R, cb, 2, 1, "dispatch indirect"); })
M_CMD(CmdDraw, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d), (cb, a, b, c, d), { ++R.ndraw; seg_work(R, cb, 1, 0, "draw"); })
M_CMD(CmdDrawIndexed, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e), (cb, a, b, c, d, e), {
    ++R.ndraw;
    seg_work(R, cb, 1, 0, "draw indexed");
})
M_CMD(CmdDrawIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st), (cb, b, o, n, st), { ++R.ndraw; seg_work(R, cb, 1, 0, "draw indirect"); })
M_CMD(CmdDrawIndexedIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st), (cb, b, o, n, st), {
    ++R.ndraw;
    seg_work(R, cb, 1, 0, "draw indexed indirect");
})
// stage 0: traces (the bound ray-tracing pipeline)
M_CMD(CmdTraceRaysKHR,
      (VkCommandBuffer cb, const VkStridedDeviceAddressRegionKHR* rg, const VkStridedDeviceAddressRegionKHR* ms, const VkStridedDeviceAddressRegionKHR* ht,
       const VkStridedDeviceAddressRegionKHR* cl, uint32_t w, uint32_t h, uint32_t dp),
      (cb, rg, ms, ht, cl, w, h, dp), { seg_work(R, cb, 3, 2, "trace rays"); })
M_CMD(CmdTraceRaysIndirectKHR,
      (VkCommandBuffer cb, const VkStridedDeviceAddressRegionKHR* rg, const VkStridedDeviceAddressRegionKHR* ms, const VkStridedDeviceAddressRegionKHR* ht,
       const VkStridedDeviceAddressRegionKHR* cl, VkDeviceAddress a),
      (cb, rg, ms, ht, cl, a), { seg_work(R, cb, 3, 2, "trace rays indirect"); })
// round 5: acceleration structures (the mock's own model: a list that builds, updates or copies one must run on both cards)
// round 6: which structures each command reads and writes (as_stale), and whether it writes into host-visible memory (accel_shared)
bool as_hv(uint64_t as) {
    auto it = M.as_buf.find(as);
    return it != M.as_buf.end() && buf_is_hv(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(it->second)));
}
bool addr_hv(VkDeviceAddress a) {
    auto it = M.addrs.upper_bound(a);
    if (!a || it == M.addrs.begin()) return false;
    --it;
    return a < it->second.first && buf_is_hv(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(it->second.second)));
}
void as_builds(CbRec& R, VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* g) {
    R.accel = true;
    {  // stage 0
        std::vector<uint64_t> w, r;
        for (uint32_t i = 0; g && i < n; ++i) {
            w.push_back(hk(g[i].dstAccelerationStructure));
            if (g[i].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR && g[i].srcAccelerationStructure) r.push_back(hk(g[i].srcAccelerationStructure));
        }
        seg_accel(R, cb, 11, std::move(w), std::move(r), "structure build");
    }
    for (uint32_t i = 0; g && i < n; ++i) {
        if (g[i].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR && g[i].srcAccelerationStructure)
            R.as_ops.push_back({hk(g[i].srcAccelerationStructure), false});
        R.as_ops.push_back({hk(g[i].dstAccelerationStructure), true});
        if (as_hv(hk(g[i].dstAccelerationStructure)) || addr_hv(g[i].scratchData.deviceAddress)) R.accel_hv = true;
    }
}
M_CMD(CmdBuildAccelerationStructuresKHR,
      (VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* g, const VkAccelerationStructureBuildRangeInfoKHR* const* r),
      (cb, n, g, r), { as_builds(R, cb, n, g); })
M_CMD(CmdBuildAccelerationStructuresIndirectKHR,
      (VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* g, const VkDeviceAddress* a, const uint32_t* st,
       const uint32_t* const* mx),
      (cb, n, g, a, st, mx), { as_builds(R, cb, n, g); })
M_CMD(CmdCopyAccelerationStructureKHR, (VkCommandBuffer cb, const VkCopyAccelerationStructureInfoKHR* i), (cb, i), {
    R.accel = true;
    if (i) {
        R.as_ops.push_back({hk(i->src), false});
        R.as_ops.push_back({hk(i->dst), true});
        if (as_hv(hk(i->dst))) R.accel_hv = true;
    }
    seg_accel(R, cb, 12, i ? std::vector<uint64_t>{hk(i->dst)} : std::vector<uint64_t>{}, i ? std::vector<uint64_t>{hk(i->src)} : std::vector<uint64_t>{},
              "structure copy");
})
M_CMD(CmdCopyAccelerationStructureToMemoryKHR, (VkCommandBuffer cb, const VkCopyAccelerationStructureToMemoryInfoKHR* i), (cb, i), {
    R.accel = true;
    if (i) {
        R.as_ops.push_back({hk(i->src), false});
        if (addr_hv(i->dst.deviceAddress)) R.accel_hv = true;
    }
    seg_accel(R, cb, 12, {}, i ? std::vector<uint64_t>{hk(i->src)} : std::vector<uint64_t>{}, "structure to memory");
})
M_CMD(CmdCopyMemoryToAccelerationStructureKHR, (VkCommandBuffer cb, const VkCopyMemoryToAccelerationStructureInfoKHR* i), (cb, i), {
    R.accel = true;
    if (i) {
        R.as_ops.push_back({hk(i->dst), true});
        if (as_hv(hk(i->dst))) R.accel_hv = true;
    }
    seg_accel(R, cb, 12, i ? std::vector<uint64_t>{hk(i->dst)} : std::vector<uint64_t>{}, {}, "memory to structure");
})
M_CMD(CmdWriteAccelerationStructuresPropertiesKHR,
      (VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureKHR* as, VkQueryType t, VkQueryPool q, uint32_t f), (cb, n, as, t, q, f), {
          R.side = true;
          xacc(R, hk(q), kXw);
          for (uint32_t i = 0; as && i < n; ++i) R.as_ops.push_back({hk(as[i]), false});
          R.asq.push_back({hk(q), f, n});
          qp_note(R.qps_both, hk(q));
          seg_check(R, cb, 13, 1, "structure properties");
      })

#undef M_CMD

// The checks of one submit that need the whole list of batches (twins, placement, duplicates, the ordering model). Under mu; takes
// rec_mu.
struct SemOp {
    VkSemaphore s = VK_NULL_HANDLE;
    uint64_t v = 0;
};
struct BatchView {
    Head h;
    const VkCommandBuffer* cbs = nullptr;
    uint32_t n = 0;
    const VkCommandBufferSubmitInfo* cbis = nullptr;
    std::vector<SemOp> waits, sigs;
    VkCommandBuffer cb(uint32_t i) const { return cbs ? cbs[i] : cbis[i].commandBuffer; }
    bool sink = false;  // every command buffer recorded nothing (the layer's own sink)
    uint32_t mask() const { return h.tag ? h.tag->targetMask : 0; }
    bool this_card() const { return h.tag && h.tag->signalScope == VK_PAIR_SIGNAL_SCOPE_THIS_CARD_WDB; }
    // spec 4 (ignored by a spec-3 driver, as the real one does)
    bool d7() const {
        const uint32_t m = mask();
        return K.spec >= 4 && h.bi && (h.bi->flags & VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB) && !n && (m == 1 || m == 2);
    }
    bool one_card() const { return (n || d7()) && (mask() == 1 || mask() == 2); }  // runs on (acts on) one card's lane
    uint32_t batch_scope() const { return h.tag ? h.tag->signalScope : 0u; }
    uint32_t scope(size_t k) const {
        if (K.spec >= 4 && h.bi && h.bi->pSignalScopes && k < h.bi->signalScopeCount) return h.bi->pSignalScopes[k];
        return batch_scope();
    }
    // the signal k means "every card this queue has used" (merged, or this-card on a batch acting on both cards)
    bool merged(size_t k) const {
        const uint32_t sc = scope(k);
        return sc == VK_PAIR_SIGNAL_SCOPE_MERGED_WDB || sc > 3 || (sc == VK_PAIR_SIGNAL_SCOPE_THIS_CARD_WDB && !one_card());
    }
};
bool rec_empty(const CbRec* r) { return r && r->ops.empty() && !r->render && !r->bufw && !r->side && !r->ts && !r->accel && r->as_ops.empty(); }
void concat_ops(const BatchView& b, std::vector<uint64_t>& out, bool* has_render) {
    for (uint32_t i = 0; i < b.n; ++i) {
        const CbRec* r = rec(b.cb(i));
        if (!r) continue;
        out.insert(out.end(), r->ops.begin(), r->ops.end());
        if (has_render && (r->render || r->bufw || r->side || r->ts)) *has_render = true;
    }
}
const char* fr(const Head& h) {
    static thread_local char b[32];
    if (!h.frame) return "-";
    std::snprintf(b, sizeof b, "%" PRIu64, h.frame->frame);
    return b;
}

// The ordering model (stage 3) of one call.
// round 18: `sem` is one of the program batch's own signals (VkPairTestFrameWDB), not a layer semaphore
bool is_prog_sig(const VkPairTestFrameWDB* f, VkSemaphore sem) {
    for (uint32_t k = 0; f && k < f->signalCount; ++k)
        if (f->pSignals[k] == sem) return true;
    return false;
}
bool covers_card(const Clock& have, const Clock& need, int card) {
    for (size_t i = static_cast<size_t>(card); i < need.size(); i += 2)
        if (at(have, i) < need[i]) return false;
    return true;
}
// Round 14 (M14-GPUWAIT.md): query writes per pool, per card (lane, value), always; the GPU-side WAIT model (see the header)
struct GwState {
    std::unordered_map<uint64_t, std::array<std::vector<std::pair<size_t, uint64_t>>, 2>> w;
    uint64_t waits = 0, block_ab = 0, implicit_ba = 0, moved_ok = 0, stall_us = 0;
} GW;
// A list WDB_PAIR_GPUWAIT_B may move: a WAIT query copy into a readback buffer, every host-visible write such a copy, nothing else one-card
bool gw_movable(const CbRec& r) {
    return r.gpuwait && r.gw_rb_n > 0 && r.hv_n == r.gw_rb_n && !r.render && !r.bufw && !r.side && !r.ts && !r.event && !r.accel &&
           !r.hvset && !r.addr;
}
// returns the number of blocked card-A waits (the caller stalls the submit when WDBPAIR_GW_STALL_US is set)
uint32_t gw_model(const BatchView& b, const std::vector<int>& lanes) {
    std::vector<std::pair<uint64_t, uint8_t>> acc;
    for (uint32_t k = 0; k < b.n; ++k)
        if (const CbRec* r = rec(b.cb(k))) acc.insert(acc.end(), r->gq.begin(), r->gq.end());
    if (acc.empty()) return 0;
    uint32_t blocked = 0;
    for (int l : lanes) {
        const int c = l & 1, o = 1 - c;
        Clock& have = Y.lane[static_cast<size_t>(l)];
        for (const auto& [key, bits] : acc) {
            if (!(bits & kXgw)) continue;
            ++GW.waits;
            auto it = GW.w.find(key);
            if (it == GW.w.end()) continue;
            bool seen = true;
            for (const auto& [ln, v] : it->second[o])
                if (at(have, ln) < v) seen = false;
            if (seen) continue;
            if (c == 0) {  // card A waits on the GPU for card B's write: card A's queue blocks until it lands
                ++GW.block_ab;
                ++blocked;
                for (const auto& [ln, v] : it->second[o]) {
                    if (have.size() <= ln) have.resize(ln + 1, 0);
                    have[ln] = std::max(have[ln], v);
                }
            } else {
                ++GW.implicit_ba;  // card B: the driver's implicit B-after-A order (or, under WDBPAIR_XSYNC, x_check)
            }
        }
    }
    for (int l : lanes) {
        const int c = l & 1;
        const uint64_t val = at(Y.lane[static_cast<size_t>(l)], static_cast<size_t>(l));
        for (const auto& [key, bits] : acc)
            if (bits & kXw) x_put(GW.w[key][c], static_cast<size_t>(l), val);
    }
    return blocked;
}
// Round 8 (WDBPAIR_XSYNC): the shared-memory accesses of one batch on its card(s), each against the other card's latest conflicting access.
void x_check(const BatchView& b, const std::vector<int>& lanes, size_t bi) {
    std::vector<std::pair<uint64_t, uint8_t>> acc;
    for (uint32_t k = 0; k < b.n; ++k) {
        const CbRec* r = rec(b.cb(k));
        if (!r) continue;
        acc.insert(acc.end(), r->xacc.begin(), r->xacc.end());
        if ((r->hvset && r->bufw_bind) || (r->addr && !M.mem_bda.empty())) acc.push_back({kXAnyBuf, static_cast<uint8_t>(kXw | kXbuf)});
    }
    if (acc.empty()) return;
    auto ordered = [](const Clock& have, const std::vector<std::pair<size_t, uint64_t>>& need) {
        for (const auto& [l, v] : need)
            if (at(have, l) < v) return false;
        return true;
    };
    for (int l : lanes) {
        const int c = l & 1, o = 1 - c;
        const Clock& have = Y.lane[static_cast<size_t>(l)];
        for (const auto& [key, bits] : acc) {
            ++X.checks;
            bool ok = true, war_buf = false;
            auto other = [&](uint64_t k2, bool reads, bool buf) {
                auto it = X.acc.find(k2);
                if (it == X.acc.end()) return;
                if (!ordered(have, it->second.w[o])) ok = false;
                if (reads && !ordered(have, it->second.r[o])) {
                    if (buf) war_buf = true;
                    else ok = false;
                }
            };
            const bool wr = (bits & kXw) != 0;
            other(key, wr, (bits & kXbuf) != 0);
            if (bits & kXbuf) other(kXAnyBuf, false, true);
            if (key == kXAnyBuf) other(kXAnyBuf + 1, true, true);  // a store anywhere: against every buffer access of the other card
            // a write after the other card's READ of a host-visible buffer: counted, not a failure (the layer orders writes after reads only for
            // query pools and events, objects only the GPU writes; M8-XWAIT.md 4)
            if (war_buf && c == 1) ++X.war_buf;
            if (ok) continue;
            if (c == 1) {
                ++X.ba;
                if (bits & kXgw) ++X.gw_ba;
                fail("xorder", "submit=%" PRIu64 " batch=%zu tag=%s frame=%s object=0x%" PRIx64 " %s%s: card B has not observed card A's latest "
                     "conflicting access to this shared object (no implicit B-after-A order under RADV_PAIR_XSYNC)",
                     D.submits, bi, cname(b.mask()), fr(b.h), key, wr ? "write" : "read", (bits & kXgw) ? " (a GPU-side wait)" : "");
            } else {
                ++X.ab;
                if (bits & kXgw) ++X.gw_ab;
            }
        }
    }
    for (int l : lanes) {
        const int c = l & 1;
        const uint64_t val = at(Y.lane[static_cast<size_t>(l)], static_cast<size_t>(l));
        for (const auto& [key, bits] : acc) {
            XState::Acc& a = X.acc[key];
            if (bits & kXw) x_put(a.w[c], static_cast<size_t>(l), val);
            if (bits & kXr) x_put(a.r[c], static_cast<size_t>(l), val);
            if (bits & kXbuf) {  // any buffer access (for a store anywhere)
                XState::Acc& any = X.acc[kXAnyBuf + 1];
                if (bits & kXw) x_put(any.w[c], static_cast<size_t>(l), val);
                if (bits & kXr) x_put(any.r[c], static_cast<size_t>(l), val);
            }
        }
    }
}
// Round 12b (REVIEW-L11 L11-1 / L11-2; spec 6): one class per query pool ACROSS lists, by ORDER. A both-card batch's query commands run on
// both cards (whole), except the OWNER-class ones of a list the mock splits (owner on the batch), which run on the owner only. The hazard of
// INTERFACE.md 2.9 rule (1) is the other card's whole-run reset of a slot landing AFTER the owner's split write: so every split use of a
// pool must come, on the owner's lane, after every earlier whole touch of it on the other card (a semaphore, an empty batch's wait, or
// waitOtherCard carried it into the owner's clock), or the host saw it done before this submit (a fence, a semaphore read or wait, an
// idle: X.seen). split_qmix fails when it does not (counted qp_unordered); Loading's batches count
// as whole touches too (round 11 never checked them: the stated residual). Under DRY every batch is one card's: nothing to check.
void qp_order(const BatchView& b, int q, size_t i) {
    for (uint32_t k = 0; k < b.n; ++k) {
        const CbRec* r = rec(b.cb(k));
        if (!r || (r->qps.empty() && r->qps_both.empty() && r->qps_bc.empty())) continue;
        const bool split = b.h.owner && b.h.frame->frame != 0 && split_reason(*r) == VK_PAIR_NOT_SPLIT_NONE_WDB;
        auto whole = [&](uint64_t pool) {
            auto& wt = M.qp_wt[pool];
            for (int c = 0; c < 2; ++c) {
                const size_t l = static_cast<size_t>(2 * q + c);
                x_put(wt[static_cast<size_t>(c)], l, at(Y.lane[l], l));
            }
        };
        if (!split) {
            for (uint64_t pool : r->qps) whole(pool);
            for (uint64_t pool : r->qps_both) whole(pool);
            for (uint64_t pool : r->qps_bc) whole(pool);
            continue;
        }
        const int o = b.h.owner->ownerCard == VK_PAIR_TARGET_B_BIT_WDB ? 1 : 0, n = 1 - o;
        const Clock& ol = Y.lane[static_cast<size_t>(2 * q + o)];
        for (uint64_t pool : r->qps) {
            auto it = M.qp_wt.find(pool);
            if (it == M.qp_wt.end()) continue;
            for (const auto& e : it->second[static_cast<size_t>(n)])
                if (at(ol, e.first) < e.second && at(X.seen, e.first) < e.second) {  // (the host saw it done before this submit: ordered)
                    ++D.split_qmix;
                    ++D.qp_unordered;
                    fail("split_qmix", "submit=%" PRIu64 " batch=%zu cb=%p frame=%" PRIu64 ": query pool 0x%" PRIx64 " used by a split list (owner %c) "
                         "NOT ordered after a whole touch of it on card %c (lane %zu: %" PRIu64 " seen, %" PRIu64 " needed): the late reset can erase "
                         "the owner's result, a WAIT copy then spins (INTERFACE.md 2.9 rule (1); REVIEW-L11 L11-1 / L11-2)",
                         D.submits, i, static_cast<void*>(b.cb(k)), b.h.frame->frame, pool, o ? 'B' : 'A', n ? 'B' : 'A', e.first, at(ol, e.first), e.second);
                    break;
                }
        }
        for (uint64_t pool : r->qps_both) whole(pool);  // BOTH-class (a structure property write): both cards
        for (uint64_t pool : r->qps_bc) whole(pool);    // round 13: BOTH-class query commands: both cards, as a whole list
    }
}
void check_sync(VkQueue queue, std::vector<BatchView>& v, VkFence fence) {
    const int q = Y.queue(queue);
    SyncModel::Qc& qc = Y.qc[static_cast<size_t>(q)];
    // what this call signals, by batch (early_wait)
    std::vector<std::vector<SemOp>> later(v.size());
    // the program's batches: their waits resolved at their first driver batch (before its own waits), and where their batches are
    struct Group {
        std::vector<Clock> need;
        std::vector<size_t> batches;
        const VkPairTestFrameWDB* f = nullptr;
        bool lost_logged = false;
    };
    std::map<uint64_t, Group> groups;
    for (size_t i = 0; i < v.size(); ++i) {
        BatchView& b = v[i];
        const uint32_t m = b.mask();
        ++qc.batches;
        if (!b.n) ++qc.empty;
        else if (b.sink) ++qc.sinks;
        else if (m == 1) ++qc.a;
        else if (m == 2) ++qc.b;
        else ++qc.both;
        const bool one = b.one_card();  // spec 4: a tagged empty batch (D7) acts on its card's lane only
        std::vector<int> lanes;
        if (one) lanes = {2 * q + (m == 2 ? 1 : 0)};
        else lanes = {2 * q, 2 * q + 1};
        const VkPairTestFrameWDB* f = b.h.frame;
        Group* g = nullptr;
        if (f && f->batch) {
            auto [it, fresh] = groups.try_emplace(f->batch);
            g = &it->second;
            if (fresh) {
                g->f = f;
                ++D.groups;
                for (uint32_t j = 0; j < f->waitCount; ++j) {
                    const uint64_t s = hk(f->pWaits[j]);
                    ++D.group_waits;
                    const SigRec* r = nullptr;
                    if (Y.timeline.count(s)) {
                        auto t = Y.tl.find(s);
                        const uint64_t val = f->pWaitValues ? f->pWaitValues[j] : 0;
                        if (t != Y.tl.end()) {
                            auto x = t->second.lower_bound(val);
                            if (x != t->second.end()) r = &x->second;
                        }
                    } else {
                        auto x = Y.bin.find(s);
                        if (x != Y.bin.end()) r = &x->second;
                    }
                    if (r) {
                        // round 18: a narrowed (owner-scoped) signal obliges the waiter to what the merged one covered (both cards' shares)
                        const Clock& need = r->narrowed ? r->full : r->clk;
                        g->need.push_back(need);
                        join(Y.inherited[static_cast<size_t>(q)], need);  // G3: every later batch of this queue must have observed it
                        ++D.waits_known;
                    } else {
                        ++D.waits_unknown;  // a host signal or the presentation engine's: nothing to check
                    }
                }
            }
            g->batches.push_back(i);
        }
        if (K.xsync)  // round 8: what the host observed done before this submit is done before this batch (on every card)
            for (int l : lanes) join(Y.lane[static_cast<size_t>(l)], X.host);
        std::vector<Clock> narrowed_full;  // round 18: owner-scoped binaries this batch consumes (checked after all of its waits)
        for (const SemOp& w : b.waits) {
            const uint64_t s = hk(w.s);
            const bool tl = Y.timeline.count(s) != 0;
            const SigRec* r = nullptr;
            if (tl) {
                auto t = Y.tl.find(s);
                if (t != Y.tl.end()) {
                    auto x = t->second.lower_bound(w.v);
                    if (x != t->second.end()) r = &x->second;
                }
            } else {
                auto x = Y.bin.find(s);
                if (x != Y.bin.end()) r = &x->second;
            }
            if (!r) {
                for (size_t k = i + 1; k < v.size(); ++k)
                    for (const SemOp& sg : v[k].sigs)
                        if (sg.s == w.s && (!tl || sg.v >= w.v)) {
                            ++D.early_wait;
                            fail("early_wait", "submit=%" PRIu64 " batch=%zu waits for a value batch %zu of the same call signals (the driver would wait 5 s, then lose the device)",
                                 D.submits, i, k);
                        }
                continue;
            }
            if (one) {
                const int x = m == 2 ? 1 : 0, y = 1 - x;
                const size_t ylane = static_cast<size_t>(2 * r->q + y);
                const bool covered_y = (r->cards >> y) & 1u;
                // round 8: under WDB_PAIR_XWAIT card B waits on purpose on a signal scoped to card A alone (the layer's shadow L[q][A],
                // row 2): counted, not a cross-card wait the shadow rule should have removed (an application signal is always merged)
                // round 22: a binary consumed on card B (W2): counted, and counted again when its signal covered card A's work beyond what
                // card B had observed (the cross-card wait WDB_PAIR_CHAIN_SCOPE=card removes for a queue's chain semaphore)
                if (!tl && m == 2) {
                    ++D.bin_b;
                    if (covered_y && at(r->clk, ylane) > at(Y.lane[static_cast<size_t>(lanes[0])], ylane)) ++D.bin_cross_b;
                }
                if (covered_y && K.xwait && y == 0 && r->cards == 1u) {
                    ++D.xwait_lane;
                } else if (covered_y && at(r->clk, ylane) > at(Y.lane[static_cast<size_t>(lanes[0])], ylane) && !(!tl && m == 2)) {
                    ++D.cross_wait;
                    if (K.cross_fail) fail("cross_wait", "submit=%" PRIu64 " batch=%zu tag=%s frame=%s waits on a signal that covered card %s's work on queue %d (the shadow rule should have removed it)",
                         D.submits, i, cname(m), fr(b.h), y ? "b" : "a", r->q);
                }
            }
            const Clock wc = r->clk;
            for (int l : lanes) join(Y.lane[static_cast<size_t>(l)], wc);
            if (!tl && r->narrowed) {
                narrowed_full.push_back(r->full);
                ++D.ps_consumed;
            }
            if (!tl) Y.bin.erase(s);
        }
        // round 18 (ps_consumer): a GPU wait on an owner-scoped binary: every card this batch acts on must have observed its own share of
        // what the merged signal would have covered (W1), through the binary itself or the layer's compensating lane waits
        for (const Clock& full : narrowed_full)
            for (int l : lanes)
                if (!covers_card(Y.lane[static_cast<size_t>(l)], full, l & 1)) {
                    ++D.ps_consumer;
                    fail("ps_consumer", "submit=%" PRIu64 " batch=%zu tag=%s frame=%s: a GPU wait on an owner-scoped present semaphore: card %s has not "
                         "observed its share of what the merged signal covered (round 18: the compensating lane wait is missing)",
                         D.submits, i, cname(m), fr(b.h), (l & 1) ? "b" : "a");
                    break;
                }
        // waitOtherCard (INTERFACE.md 2.2): before running on card X, X waits for everything submitted to this queue on the other card
        // (a both-card batch: each card for the other's earlier work)
        if (b.n && b.h.tag && b.h.tag->waitOtherCard) {
            const Clock la = Y.lane[static_cast<size_t>(2 * q)], lb = Y.lane[static_cast<size_t>(2 * q + 1)];
            for (int l : lanes) join(Y.lane[static_cast<size_t>(l)], (l & 1) ? la : lb);
        }
        if (b.n)
            for (int l : lanes) {
                Clock& c = Y.lane[static_cast<size_t>(l)];
                if (c.size() < Y.lane.size()) c.resize(Y.lane.size(), 0);
                ++c[static_cast<size_t>(l)];
            }
        if (K.spec >= 6 && b.n && !b.sink && m == VK_PAIR_TARGET_BOTH_WDB && b.h.frame) qp_order(b, q, i);  // round 12b
        if (K.xsync && b.n && !b.sink) x_check(b, lanes, i);
        if (b.n && !b.sink) {  // round 14: the GPU-side WAIT of query-result copies (always)
            const uint32_t blk = gw_model(b, lanes);
            if (blk && K.gw_stall_us) {
                GW.stall_us += static_cast<uint64_t>(blk) * K.gw_stall_us;
                std::this_thread::sleep_for(std::chrono::microseconds(static_cast<uint64_t>(blk) * K.gw_stall_us));
            }
        }
        // G3: the inherited-wait clock: every batch with work on card X has observed card X's share of every wait stated earlier on this
        // queue (and of this program batch's own, already joined above)
        if (b.n && !b.sink)
            for (int l : lanes) {
                const int card = l & 1;
                ++D.inherited_checks;
                if (!covers_card(Y.lane[static_cast<size_t>(l)], Y.inherited[static_cast<size_t>(q)], card)) {
                    ++D.lost_inherited;
                    fail("lost_inherited", "submit=%" PRIu64 " batch=%zu tag=%s frame=%s q=%d: card %s's work has not observed its share of a wait stated earlier on its queue (G2)",
                         D.submits, i, cname(m), fr(b.h), q, card ? "b" : "a");
                }
            }
        if (g && b.n && !b.sink)
            for (int l : lanes) {
                const int card = l & 1;
                for (const Clock& need : g->need) {
                    ++D.wait_card_checks;
                    if (!covers_card(Y.lane[static_cast<size_t>(l)], need, card) && !g->lost_logged) {
                        g->lost_logged = true;
                        ++D.lost_wait;
                        fail("lost_wait", "submit=%" PRIu64 " batch=%zu tag=%s frame=%s program_batch=%" PRIu64 ": card %s's work has not observed its share of a wait the program made",
                             D.submits, i, cname(m), fr(b.h), g->f->batch, card ? "b" : "a");
                    }
                }
            }
        for (size_t k = 0; k < b.sigs.size(); ++k) {
            const SemOp& sg = b.sigs[k];
            SigRec r;
            r.q = q;
            const uint32_t sc = b.scope(k);
            if (sc != VK_PAIR_SIGNAL_SCOPE_MERGED_WDB && !b.merged(k)) ++D.scoped_sigs;
            if (sc == VK_PAIR_SIGNAL_SCOPE_THIS_CARD_WDB && one) {
                r.clk = Y.lane[static_cast<size_t>(lanes[0])];
                r.cards = m == 2 ? 2u : 1u;
            } else if (sc == VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB || sc == VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB) {  // spec 4: that card's work on q
                const int c = sc == VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB ? 1 : 0;
                r.clk = Y.lane[static_cast<size_t>(2 * q + c)];
                r.cards = c ? 2u : 1u;
                // round 18: a program binary with one card's scope (the layer's shadows are timelines): keep the merged clock beside it
                if (!Y.timeline.count(hk(sg.s)) && f && is_prog_sig(f, sg.s)) {
                    r.narrowed = true;
                    r.full = Y.lane[static_cast<size_t>(2 * q)];
                    join(r.full, Y.lane[static_cast<size_t>(2 * q + 1)]);
                }
            } else {
                r.clk = Y.lane[static_cast<size_t>(2 * q)];
                join(r.clk, Y.lane[static_cast<size_t>(2 * q + 1)]);
                r.cards = 3;
            }
            const uint64_t s = hk(sg.s);
            if (Y.timeline.count(s)) Y.tl[s][sg.v] = r;
            else Y.bin[s] = r;
        }
    }
    // signal placement (PMR-18)
    for (auto& [id, g] : groups) {
        const VkPairTestFrameWDB* f = g.f;
        if (!f->signalCount || g.batches.empty()) continue;
        const size_t last = g.batches.back();
        const BatchView& lb = v[last];
        auto has = [](const BatchView& b, VkSemaphore s) {
            for (const SemOp& x : b.sigs)
                if (x.s == s) return true;
            return false;
        };
        // spec 4: each program signal's own scope must be merged (the batch may also carry the layer's card-scoped shadow signals)
        auto merged_in = [](const BatchView& b, VkSemaphore s) {
            for (size_t x = 0; x < b.sigs.size(); ++x)
                if (b.sigs[x].s == s) return b.merged(x);
            return false;
        };
        // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): a BINARY program signal may carry the scope of its frame's owner card alone (never in
        // Loading, never the other card's: then signal_place fails as before)
        auto owner_in = [&](const BatchView& b, VkSemaphore s) {
            if (Y.timeline.count(hk(s)) || !f->frame) return false;
            if (K.chain) {  // round 22: card B's scope, whatever the frame's owner (card A's: signal_place fails, the control)
                for (size_t x = 0; x < b.sigs.size(); ++x)
                    if (b.sigs[x].s == s) return b.scope(x) == VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB;
                return false;
            }
            for (size_t x = 0; x < b.sigs.size(); ++x)
                if (b.sigs[x].s == s) return b.scope(x) == (owner_of(f->frame) == VK_PAIR_TARGET_B_BIT_WDB ? VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB : VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB);
            return false;
        };
        bool ok = true;
        for (uint32_t k = 0; k < f->signalCount && ok; ++k) {
            const bool own = owner_in(lb, f->pSignals[k]);
            (K.chain ? D.cs_sigs : D.ps_sigs) += own ? 1 : 0;
            if (!has(lb, f->pSignals[k]) || (!merged_in(lb, f->pSignals[k]) && !own)) ok = false;
            for (size_t e = 0; e + 1 < g.batches.size() && ok; ++e)
                if (has(v[g.batches[e]], f->pSignals[k])) ok = false;
        }
        if (!ok) {
            ++D.signal_place;
            fail("signal_place", "submit=%" PRIu64 " program_batch=%" PRIu64 ": its signals are not (all, only) on its last driver batch %zu, merged", D.submits, id, last);
        }
    }
    if (fence) {  // round 8: the fence covers the queue's work on both cards (merged; fence_scope checks it is); round 12b: always
        Clock m = Y.lane[static_cast<size_t>(2 * q)];
        join(m, Y.lane[static_cast<size_t>(2 * q + 1)]);
        X.fence[hk(fence)] = m;
    }
    // the fence uses the batch scope of the call's last batch (spec 4: card A / card B there would cover one card too)
    if (fence && !v.empty() && v.back().batch_scope() != VK_PAIR_SIGNAL_SCOPE_MERGED_WDB && (v.back().one_card() || v.back().batch_scope() > 1)) {
        ++D.fence_scope;
        fail("fence_scope", "submit=%" PRIu64 ": the fence is on a this-card batch", D.submits);
    }
}

// P4-DIAG G. What the mock saw a command buffer record, as one number that does not depend on handles (the same list in two runs of one scene gives the same number)
uint64_t cb_sig(const CbRec& r) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t x) {
        h ^= x;
        h *= 1099511628211ull;
    };
    mix(r.ops.size());  // (the operations' own hashes name handles, which differ from one process to the next)
    mix((r.render ? 1u : 0u) | (r.bufw ? 2u : 0u) | (r.side ? 4u : 0u) | (r.ts ? 8u : 0u) | (r.event ? 16u : 0u) | (r.accel ? 32u : 0u) |
        (r.hvdst ? 64u : 0u) | (r.imgw ? 128u : 0u) | (r.swapw ? 256u : 0u));
    mix(r.ndisp);
    mix(r.ndraw);
    return h;
}
// a command buffer that holds nothing but timestamp writes and resets of timestamp pools (the layer's ghost-mode replay stub looks like this)
bool ts_only(const CbRec& r) {
    return r.ts && !r.render && !r.bufw && !r.side && !r.event && !r.accel && !r.hvdst && !r.imgw && !r.swapw && !r.ndisp && !r.ndraw;
}
// P4-DIAG G (WDBPAIR_GHOST / WDBPAIR_STREAM), under rec_mu, in submit order: the wait checker (a WAIT query-result copy or an event wait names
// something no earlier command buffer, nor itself, wrote or set: ghost_wait) and the stream lines
void ghost_check(VkQueue queue, const std::vector<BatchView>& v) {
    static std::unordered_map<VkQueue, int> qord;
    const int qo = qord.emplace(queue, static_cast<int>(qord.size())).first->second;
    for (size_t i = 0; i < v.size(); ++i) {
        const BatchView& b = v[i];
        if (!b.n || b.sink) continue;
        for (uint32_t k = 0; k < b.n; ++k) {
            const CbRec* r = rec(b.cb(k));
            if (!r || rec_empty(r)) continue;
            if (K.stream)
                std::fprintf(stderr, "WDBPAIR_STREAM q=%d frame=%s tag=%s sig=%016" PRIx64 " ts_only=%d\n", qo, fr(b.h), cname(b.mask()), cb_sig(*r),
                             ts_only(*r) ? 1 : 0);
            if (!K.ghost) continue;
            ++D.ghost_cbs;
            for (const auto& w : r->qw) {
                if (w[2]) {  // a reset: the slots are unwritten again (a slot written once does not count for ever)
                    for (uint32_t s = 0; s < static_cast<uint32_t>(w[2]); ++s) M.g_qwritten.erase({w[0], static_cast<uint32_t>(w[1]) + s});
                    continue;
                }
                M.g_qwritten.insert({w[0], static_cast<uint32_t>(w[1])});
                ++D.ghost_qwrites;
            }
            for (uint64_t e : r->evset) M.g_evset.insert(e);
            for (const auto& w : r->qwait)
                for (uint32_t s = 0; s < static_cast<uint32_t>(w[2]); ++s) {
                    ++D.ghost_qwaits;
                    if (!M.g_qwritten.count({w[0], static_cast<uint32_t>(w[1]) + s})) {
                        ++D.ghost_wait_fail;
                        fail("ghost_wait", "submit=%" PRIu64 " batch=%zu cb=%p frame=%s: a query-result copy waits for slot %u of pool 0x%" PRIx64
                             ", which no submitted command buffer wrote (its writer was dropped)", D.submits, i, static_cast<void*>(b.cb(k)), fr(b.h),
                             static_cast<uint32_t>(w[1]) + s, w[0]);
                    }
                }
            for (uint64_t e : r->evwait) {
                ++D.ghost_ewaits;
                if (!M.g_evset.count(e)) {
                    ++D.ghost_wait_fail;
                    fail("ghost_wait", "submit=%" PRIu64 " batch=%zu cb=%p frame=%s: waits for event 0x%" PRIx64 ", which no submitted command buffer set "
                         "(its setter was dropped)", D.submits, i, static_cast<void*>(b.cb(k)), fr(b.h), e);
                }
            }
        }
    }
}

void check_submit(VkQueue queue, std::vector<BatchView>& v, VkFence fence) {
    std::lock_guard<std::mutex> lk(rec_mu);
    for (BatchView& b : v) {
        b.sink = b.n > 0;
        for (uint32_t k = 0; k < b.n && b.sink; ++k) b.sink = rec_empty(rec(b.cb(k)));
        if (b.sink) ++D.sinks;
    }
    // one application command buffer in two batches (the layer's sink command buffer may be)
    {
        std::unordered_set<VkCommandBuffer> seen;
        for (const BatchView& b : v)
            for (uint32_t k = 0; k < b.n; ++k) {
                const VkCommandBuffer c = b.cb(k);
                if (!c || rec_empty(rec(c))) continue;
                if (!seen.insert(c).second) {
                    ++D.dup;
                    fail("dup_cb", "submit=%" PRIu64 " cb=%p appears in two batches", D.submits, static_cast<void*>(c));
                }
            }
    }
    for (size_t i = 0; i < v.size(); ++i) {  // spec 4: the per-signal scopes
        const BatchView& b = v[i];
        if (!b.h.bi || !b.h.bi->signalScopeCount) continue;
        if (b.h.bi->signalScopeCount > VK_PAIR_MAX_SIGNAL_SCOPES_WDB || b.h.bi->signalScopeCount > b.sigs.size() || !b.h.bi->pSignalScopes)
            fail("scope_count", "submit=%" PRIu64 " batch=%zu scopes=%u signals=%zu", D.submits, i, b.h.bi->signalScopeCount, b.sigs.size());
        else
            for (uint32_t k = 0; k < b.h.bi->signalScopeCount; ++k)
                if (b.h.bi->pSignalScopes[k] > 3) fail("bad_scope", "submit=%" PRIu64 " batch=%zu signal=%u scope=%u", D.submits, i, k, b.h.bi->pSignalScopes[k]);
    }
    if (K.ghost || K.stream) ghost_check(queue, v);
    if (K.sync) check_sync(queue, v, fence);
    // round 6: the structures, per card, in submission order (every batch: also after the layer turned pair mode off, F1)
    for (size_t i = 0; i < v.size(); ++i) {
        const BatchView& b = v[i];
        if (!b.h.tag || !b.n || b.sink) continue;
        const uint32_t m = b.h.tag->targetMask;
        for (uint32_t k = 0; k < b.n; ++k) {
            const CbRec* r = rec(b.cb(k));
            if (!r) continue;
            if (r->accel_hv && m == VK_PAIR_TARGET_BOTH_WDB) {
                ++D.accel_shared;
                fail("accel_shared", "submit=%" PRIu64 " batch=%zu cb=%p frame=%s: a list that writes a structure, its scratch or a serialization into "
                     "host-visible memory on both cards (both build into one object)", D.submits, i, static_cast<void*>(b.cb(k)), fr(b.h));
            }
            if (m == VK_PAIR_TARGET_B_BIT_WDB)
                for (const CbRec::Asq& a : r->asq)
                    for (uint32_t j = 0; j < a.n; ++j) M.skew.insert({a.pool, a.first + j});
            for (const auto& op : r->as_ops) {
                const uint64_t as = op.first;
                if (!op.second) {
                    auto lt = M.as_latest.find(as);
                    if (lt == M.as_latest.end()) continue;  // never built here: nothing to compare
                    ++D.as_reads;
                    for (int c = 0; c < 2; ++c) {
                        if (!(m & (1u << c))) continue;
                        auto cv = M.as_ver[c].find(as);
                        if (cv == M.as_ver[c].end() || cv->second != lt->second) {
                            ++D.as_stale;
                            fail("as_stale", "submit=%" PRIu64 " batch=%zu cb=%p tag=%s frame=%s: card %c reads structure 0x%" PRIx64 " whose latest content (version %" PRIu64
                                 ") it did not build (its own: %s)", D.submits, i, static_cast<void*>(b.cb(k)), cname(m), fr(b.h), c ? 'B' : 'A', as, lt->second,
                                 cv == M.as_ver[c].end() ? "never" : std::to_string(cv->second).c_str());
                        }
                    }
                } else {
                    ++D.as_writes;
                    const uint64_t nv = ++M.as_latest[as];
                    for (int c = 0; c < 2; ++c)
                        if (m & (1u << c)) M.as_ver[c][as] = nv;
                }
            }
        }
    }
    // round 10 (spec 6): VkPairOwnerInfoWDB on the batches (split_owner, split_loading, split_unsplit, split_vouch; counts)
    if (K.spec >= 6)
        for (size_t i = 0; i < v.size(); ++i) {
            const BatchView& b = v[i];
            if (!b.h.tag || !b.n || b.sink) continue;
            const uint32_t m = b.h.tag->targetMask;
            const uint64_t f = b.h.frame ? b.h.frame->frame : ~0ull;
            if (!b.h.owner) {  // a both-card frame batch whose command buffers the mock would all split and the layer could vouch for
                if (m != VK_PAIR_TARGET_BOTH_WDB || !b.h.frame || f == 0) continue;
                bool all = true;
                for (uint32_t k = 0; k < b.n && all; ++k) {
                    const CbRec* r = rec(b.cb(k));
                    all = r && split_reason(*r) == VK_PAIR_NOT_SPLIT_NONE_WDB && !r->event && !r->gpuwait && ((!r->accel && !r->trace) || K.split_rt);
                }
                if (all) ++D.split_missed;
                continue;
            }
            const uint32_t o = b.h.owner->ownerCard;
            if (m != VK_PAIR_TARGET_BOTH_WDB) {
                ++D.split_onecard;  // the driver ignores it on a one-card batch (everything runs)
                continue;
            }
            ++D.split_batches;
            D.split_cbs += b.n;
            if (b.h.frame && f == 0) {
                ++D.split_loading;
                fail("split_loading", "submit=%" PRIu64 " batch=%zu: an owner on a Loading batch (frame 0 runs everything on both cards)", D.submits, i);
            } else if (b.h.frame && o != owner_of(f)) {
                ++D.split_owner;
                fail("split_owner", "submit=%" PRIu64 " batch=%zu frame=%" PRIu64 ": owner %s, the frame's owner is %s", D.submits, i, f, cname(o), cname(owner_of(f)));
            }
            for (uint32_t k = 0; k < b.n; ++k) {
                const CbRec* r = rec(b.cb(k));
                if (!r) continue;
                const uint32_t why = split_reason(*r);
                // (reason 6, nothing OWNER-class in it, is harmless under an owner: the layer's own GPUTIME stamp command buffers sit
                // between the application's in a batch)
                if (why != VK_PAIR_NOT_SPLIT_NONE_WDB && why != VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB) {
                    ++D.split_unsplit;
                    fail("split_unsplit", "submit=%" PRIu64 " batch=%zu cb=%p: an owner on a command buffer the driver did not split (reason %u)", D.submits, i,
                         static_cast<void*>(b.cb(k)), why);
                }
                if (r->event || r->gpuwait || ((r->accel || r->trace) && !K.split_rt)) {
                    ++D.split_vouch;
                    fail("split_vouch", "submit=%" PRIu64 " batch=%zu cb=%p: an owner on a list with %s", D.submits, i, static_cast<void*>(b.cb(k)),
                         r->event ? "events" : r->gpuwait ? "a GPU-side wait" : "structure work or traces (WDB_PAIR_SPLIT_RT=0)");
                }
            }
        }
    // round 11 (R11-F1): one class per query pool across lists, in frames (split_qmix)
    if (K.spec >= 6)
        for (size_t i = 0; i < v.size(); ++i) {
            const BatchView& b = v[i];
            if (!b.h.tag || !b.n || b.sink || !b.h.frame || b.h.frame->frame == 0) continue;
            if (b.h.tag->targetMask != VK_PAIR_TARGET_BOTH_WDB) continue;  // one card: one writer
            for (uint32_t k = 0; k < b.n; ++k) {
                const CbRec* r = rec(b.cb(k));
                if (!r || (r->qps.empty() && r->qps_both.empty() && r->qps_bc.empty())) continue;
                const uint32_t why = split_reason(*r);
                const bool split = b.h.owner && why == VK_PAIR_NOT_SPLIT_NONE_WDB;
                const bool never = why != VK_PAIR_NOT_SPLIT_NONE_WDB || r->event || r->gpuwait || ((r->accel || r->trace) && !K.split_rt);
                auto touch = [&](uint64_t pool, uint8_t c) {
                    uint8_t& st = M.qp_cls[pool];
                    if (!(st & c)) ++(c == 1 ? D.qp_split : D.qp_whole);
                    st |= c;
                    if ((st & 3) == 3) {
                        ++D.split_qmix;
                        fail("split_qmix", "submit=%" PRIu64 " batch=%zu cb=%p frame=%" PRIu64 ": query pool 0x%" PRIx64 " touched by a split list's OWNER-only "
                             "commands and by a list run whole on both cards (%s now): a lagging card's reset can erase the owner's result, a WAIT copy "
                             "then spins (INTERFACE.md 2.9 rule (1))", D.submits, i, static_cast<void*>(b.cb(k)), b.h.frame->frame, pool,
                             c == 1 ? "the split one" : "the whole one");
                        st = static_cast<uint8_t>((st & 4) | c);  // one failure per change of side
                    }
                };
                if (split) {
                    for (uint64_t pool : r->qps) touch(pool, 1);
                    for (uint64_t pool : r->qps_both) touch(pool, 2);
                    for (uint64_t pool : r->qps_bc) touch(pool, 2);  // round 13: BOTH-class: both cards, a whole touch
                    if (!r->qps_bc.empty()) ++D.qp_bc;
                    if (r->occ_both_owner) {
                        ++D.split_qocc;
                        fail("split_qocc", "submit=%" PRIu64 " batch=%zu cb=%p frame=%" PRIu64 ": a query that is not a timestamp (occlusion, ...) "
                             "BOTH-class around OWNER-class work in a split list: the card that is not the owner skips the work and counts "
                             "nothing; its result may be the last written (M9-SPLIT.md 13)",
                             D.submits, i, static_cast<void*>(b.cb(k)), b.h.frame->frame);
                    }
                } else if (never) {
                    for (uint64_t pool : r->qps) touch(pool, 2);
                    for (uint64_t pool : r->qps_both) touch(pool, 2);
                    for (uint64_t pool : r->qps_bc) touch(pool, 2);
                } else {  // round 12b (L11-1): a whole list the layer held back (it could have been split): never AFTER a split use
                    auto could = [&](uint64_t pool) {
                        uint8_t& st = M.qp_cls[pool];
                        if (!(st & 4)) ++D.qp_could;
                        st |= 4;
                        if (st & 1) {
                            ++D.split_qmix;
                            fail("split_qmix", "submit=%" PRIu64 " batch=%zu cb=%p frame=%" PRIu64 ": query pool 0x%" PRIx64 " touched on both cards by a "
                                 "whole list (held back by the layer) AFTER a split list's OWNER-only use of it (INTERFACE.md 2.9 rule (1); REVIEW-L11 L11-1)",
                                 D.submits, i, static_cast<void*>(b.cb(k)), b.h.frame->frame, pool);
                        }
                    };
                    for (uint64_t pool : r->qps) could(pool);
                    for (uint64_t pool : r->qps_both) could(pool);
                    for (uint64_t pool : r->qps_bc) could(pool);
                }
            }
        }
    // stage 0 (WDBPAIR_SEG): the split world simulated per card: the program frame's owner runs every classed command, the other card the
    // BOTH-class ones (Loading: both cards everything); a structure read on a card that does not hold its latest version: seg_trace_unbuilt.
    // Round 10 (WDBPAIR_SPLIT=1): the REAL split world instead: each command on the cards its batch's tag names, except that the card that
    // is not the batch's owner skips the OWNER-class commands of a command buffer the mock split (a batch without an owner, or for one card:
    // every command on every card it names)
    if (K.seg || K.split)
        for (size_t i = 0; i < v.size(); ++i) {
            const BatchView& b = v[i];
            if (!b.h.tag || !b.n || b.sink || !b.h.frame) continue;
            const uint64_t f = b.h.frame->frame;
            const uint32_t own = owner_of(f);
            const uint32_t tagm = b.h.tag->targetMask;
            for (uint32_t k = 0; k < b.n; ++k) {
                const CbRec* r = rec(b.cb(k));
                if (!r) continue;
                const bool skip = K.split && b.h.owner && tagm == VK_PAIR_TARGET_BOTH_WDB && split_reason(*r) == VK_PAIR_NOT_SPLIT_NONE_WDB;
                const uint32_t bo = b.h.owner ? b.h.owner->ownerCard : own;
                if (skip) {  // round 19: the work commands the other card skips (all OWNER-class ones; of them the named pipelines')
                    D.skip_work += r->owner_cmds;
                    D.po_skips += r->po_owner;
                }
                for (const CbRec::SegOp& op : r->seg_ops) {
                    uint32_t cards = f == 0 ? 3u : (op.cls == 2 ? 3u : own);
                    if (K.split) {
                        cards = tagm;
                        if (skip && op.cls != 2) {
                            cards = bo;
                            ++D.split_skips;
                        }
                    }
                    for (uint64_t as : op.r) {
                        auto lt = M.seg_latest.find(as);
                        if (lt == M.seg_latest.end()) continue;  // not built through the simulation (never here)
                        ++D.seg_as_reads;
                        for (int c = 0; c < 2; ++c) {
                            if (!(cards & (1u << c))) continue;
                            auto cv = M.seg_ver[c].find(as);
                            if (cv == M.seg_ver[c].end() || cv->second != lt->second) {
                                ++D.seg_trace_unbuilt;
                                fail("seg_trace_unbuilt", "submit=%" PRIu64 " batch=%zu cb=%p frame=%" PRIu64 ": in the split world card %c reads structure 0x%" PRIx64
                                     " (a %s-class command) whose latest version it did not build", D.submits, i, static_cast<void*>(b.cb(k)), f, c ? 'B' : 'A', as,
                                     op.cls == 2 ? "BOTH" : "OWNER");
                            }
                        }
                    }
                    for (uint64_t as : op.w) {
                        ++D.seg_as_writes;
                        const uint64_t nv = ++M.seg_latest[as];
                        for (int c = 0; c < 2; ++c)
                            if (cards & (1u << c)) M.seg_ver[c][as] = nv;
                    }
                }
            }
        }
    // round 18d: the B2 controls (WDBPAIR_TEST_TWIN_FULL / _OWNER_OTHER, see the knobs): change the checks' view of a treated list's
    // owner batch and its twin; everything below this point judges the changed view
    std::vector<VkPairSubmitInfoWDB> flipped;
    flipped.reserve(v.size());  // stable addresses for the flipped tags
    if ((K.test_twin_full || K.test_owner_other) && K.twins && !K.all_a)
        for (size_t i = 0; i < v.size(); ++i) {
            const uint32_t m = v[i].mask();
            if (!v[i].n || v[i].sink || !v[i].h.frame || v[i].h.frame->frame == 0 || (m != VK_PAIR_TARGET_A_BIT_WDB && m != VK_PAIR_TARGET_B_BIT_WDB)) continue;
            bool treated = false;
            for (uint32_t k = 0; k < v[i].n && !treated; ++k) {
                const CbRec* r = rec(v[i].cb(k));
                treated = r && r->bufw && r->any_side() && !r->event && r->big();
            }
            if (!treated) continue;
            const uint32_t other = m == VK_PAIR_TARGET_A_BIT_WDB ? VK_PAIR_TARGET_B_BIT_WDB : VK_PAIR_TARGET_A_BIT_WDB;
            auto is_twin = [&](size_t t) { return t < v.size() && v[t].mask() == other && v[t].n && !v[t].sink; };
            size_t t = is_twin(i + 1) ? i + 1 : (i > 0 && is_twin(i - 1)) ? i - 1 : v.size();
            if (t == v.size()) continue;  // no twin next to it (twin_missing reports that by itself)
            ++test_injected;
            if (K.test_twin_full) {
                if (t < i) {  // keep the owner batch first, so the twin check pairs them as before
                    std::swap(v[t], v[i]);
                    std::swap(t, i);
                }
                v[t].cbs = v[i].cbs;
                v[t].cbis = v[i].cbis;
                v[t].n = v[i].n;
            } else {
                flipped.push_back(*v[i].h.tag);
                flipped.back().targetMask = other;
                v[i].h.tag = &flipped.back();
            }
            i = std::max(i, t);  // past the pair
        }
    std::vector<bool> twin(v.size(), false), pre_twin(v.size(), false);
    for (size_t i = 0; i < v.size(); ++i) {
        const BatchView& b = v[i];
        if (!b.h.tag || !b.n || twin[i] || b.sink) continue;
        if (K.layer_diag && !b.h.frame) continue;  // round 6: the layer's own diagnostic batches (WDB_PAIR_DIAG_ASCMP): the tag only
        // after the layer turned pair mode off (WDBPAIR_ALL_A_FROM) or the injected fallback, everything is on A by design
        if (D.injected || subm_all_a() || (b.h.frame && K.all_a_from >= 0 && b.h.frame->frame >= static_cast<uint64_t>(K.all_a_from))) continue;
        const uint32_t m = b.h.tag->targetMask;
        // ruling 81b: before the first present (program frame 0) EVERY command buffer runs on both cards
        const bool loading = b.h.frame && b.h.frame->frame == 0;
        if (loading) {
            if (m == VK_PAIR_TARGET_BOTH_WDB) ++D.loading_both;
            else if (!K.all_a) {
                ++D.loading_single;
                fail("loading_single", "submit=%" PRIu64 " batch=%zu tag=%s cbs=%u: work before the first present on one card (ruling 81b: both)", D.submits, i,
                     cname(m), b.n);
            }
        }
        // placement of each command buffer (ruling 60 / PMR-1 / 73.6 / 81c / M1R-11), from the mock's own model
        for (uint32_t k = 0; k < b.n; ++k) {
            const CbRec* r = rec(b.cb(k));
            if (!r) continue;
            // round 5: an acceleration-structure list runs on both cards in every conflict setting (Loading: both anyway); under solo the
            // owner alone (the other card executes nothing after Loading, so it never traces either)
            if (r->accel) {
                if (loading) ++D.accel_loading;
                else if (K.solo) ++D.accel_solo;
                else if (m == VK_PAIR_TARGET_BOTH_WDB) ++D.accel_both;
                else if (!K.all_a) {
                    ++D.accel_single;
                    fail("accel_single", "submit=%" PRIu64 " batch=%zu cb=%p tag=%s: a list that builds / updates / copies an acceleration structure on one "
                         "card (the other card could trace against a structure it never built)", D.submits, i, static_cast<void*>(b.cb(k)), cname(m));
                }
                if (!loading && !K.solo) continue;  // its other classes do not decide where it runs
            }
            // round 6 (F2): ray tracing shown, no solo: a buffer writer never on one card after Loading
            if (K.rt && !K.solo && !loading && r->bufw && !K.all_a) {
                if (m == VK_PAIR_TARGET_BOTH_WDB) ++D.rt_bufw_both;
                else {
                    ++D.rt_bufw_single;
                    fail("rt_bufw_single", "submit=%" PRIu64 " batch=%zu cb=%p tag=%s: with ray tracing shown a buffer-writing command buffer on one card (the "
                         "other card's structure build could read what it did not write)", D.submits, i, static_cast<void*>(b.cb(k)), cname(m));
                }
            }
            if (K.solo && !loading) {  // round 5: WDB_PAIR_ONECARD=solo: the owner alone (wrong_card below checks the card)
                if (m == VK_PAIR_TARGET_BOTH_WDB) {
                    ++D.solo_both;
                    fail("solo_both", "submit=%" PRIu64 " batch=%zu cb=%p: a both-card batch in a one-card pattern under WDB_PAIR_ONECARD=solo", D.submits, i,
                         static_cast<void*>(b.cb(k)));
                } else {
                    ++D.solo_owner;
                }
                continue;
            }
            const bool hvstore = r->hvstore();
            // where a conflict (buffer writes and a non-timestamp side effect) runs: under both (ruling 81c) one whose only side effect is
            // a readback into host-visible memory runs on both cards; under all (G1) every one without events
            const bool conflict = r->bufw && r->any_side();
            // ruling 89d: owner_big puts a big event-free conflict on the owner, owner_small a small one; the rest as `all`
            const bool sized_owner = conflict && !r->event && ((K.conflict == 3 && r->big()) || (K.conflict == 4 && !r->big()));
            const bool cf_both = conflict && !sized_owner && ((K.conflict >= 2 && !r->event) || (K.conflict >= 1 && r->hvdst && !r->other_side()));
            if (conflict && !r->event && K.conflict >= 3 && !loading) ++(m == VK_PAIR_TARGET_BOTH_WDB ? D.cf_sized_both : D.cf_sized_owner);
            if (r->any_side()) ++D.side_cbs;
            if (hvstore) ++D.hvstore_cbs;
            if (K.img_both && !loading && !K.all_a && !r->bufw && !r->any_side() && !r->event && !r->accel) {  // SN2 P2: WDB_PAIR_IMG_BOTH=all
                if (r->swapw) {
                    ++D.swap_lists;
                    if (m == VK_PAIR_TARGET_BOTH_WDB) {
                        ++D.swap_both;
                        fail("img_swap_both", "submit=%" PRIu64 " batch=%zu cb=%p: a list that writes a swapchain image on both cards (it keeps today's placement)",
                             D.submits, i, static_cast<void*>(b.cb(k)));
                    }
                } else if (r->imgw) {
                    ++D.img_lists;
                    if (m == VK_PAIR_TARGET_BOTH_WDB) {
                        ++D.img_lists_both;
                        if (r->ts) ++D.img_ts_both;
                    } else if (K.twins && !K.img_dem) {
                        fail("img_single", "submit=%" PRIu64 " batch=%zu cb=%p tag=%s: an image-writing command buffer%s on one card under WDB_PAIR_IMG_BOTH=all",
                             D.submits, i, static_cast<void*>(b.cb(k)), cname(m), r->ts ? " (with timestamps)" : "");
                    }
                }
            }
            if (loading) {
                if (r->any_side() && m == VK_PAIR_TARGET_BOTH_WDB) ++D.loading_side_both;
                continue;
            }
            if (m == VK_PAIR_TARGET_BOTH_WDB && conflict && r->event) {
                ++D.event_both;
                fail("event_both", "submit=%" PRIu64 " batch=%zu cb=%p: a conflict with events on both cards (an event is one shared word: a reset on one card can "
                     "strand the other card's wait)", D.submits, i, static_cast<void*>(b.cb(k)));
            } else if (m == VK_PAIR_TARGET_BOTH_WDB && r->any_side() && !cf_both)
                fail("side_both", "submit=%" PRIu64 " batch=%zu cb=%p: a non-timestamp side effect in a both-card batch%s", D.submits, i, static_cast<void*>(b.cb(k)),
                     hvstore ? " (a shader store into host-visible storage, M1R-11)" : "");
            if (r->bufw && (!r->any_side() || cf_both)) {
                if (m == VK_PAIR_TARGET_BOTH_WDB) {
                    ++D.bufw_both;
                    if (r->ts) ++D.ts_both;
                    if (cf_both) ++D.cf_both;
                    if (cf_both && r->other_side()) ++D.cf_all_both;
                } else if (K.twins && !K.all_a) {
                    fail(cf_both ? "cf_single" : "bufw_single", "submit=%" PRIu64 " batch=%zu cb=%p tag=%s: a buffer-writing command buffer (%s) on one card",
                         D.submits, i, static_cast<void*>(b.cb(k)), cname(m),
                         !cf_both ? "no side effect" : r->other_side() ? "a conflict under WDB_PAIR_CONFLICT=all: G1" : "its only side effect a readback: ruling 81c");
                }
            }
            if (r->bufw && r->any_side() && !cf_both && m != VK_PAIR_TARGET_BOTH_WDB) ++D.bufw_conflict;
        }
        if (!K.twins || K.all_a || (m != VK_PAIR_TARGET_A_BIT_WDB && m != VK_PAIR_TARGET_B_BIT_WDB)) continue;
        if (K.solo && !loading) continue;  // round 5: no twin in a one-card pattern under solo (an other-card batch is wrong_card below)
        std::vector<uint64_t> want;
        bool content = false;
        concat_ops(b, want, &content);
        const uint32_t other = m == VK_PAIR_TARGET_A_BIT_WDB ? VK_PAIR_TARGET_B_BIT_WDB : VK_PAIR_TARGET_A_BIT_WDB;
        auto other_at = [&](size_t k) { return k < v.size() && v[k].h.tag && v[k].h.tag->targetMask == other && v[k].n && !v[k].sink && !twin[k]; };
        // the lean plan puts card A's batch first in a split with a binary wait (ruling 81f): a twin may come right BEFORE its owner batch.
        // A batch on the card that does not own the program's frame, directly before a batch on the owner, is that batch's twin and is
        // checked from there (without frame ids: one with transfer-class work only, before one with render work).
        if (other_at(i + 1) && !content) {
            bool before = false;
            if (b.h.frame && v[i + 1].h.frame) before = m != owner_of(b.h.frame->frame) && other == owner_of(v[i + 1].h.frame->frame);
            else {
                std::vector<uint64_t> nx;
                bool nc = false;
                concat_ops(v[i + 1], nx, &nc);
                before = nc;
            }
            if (before) {
                pre_twin[i] = true;
                continue;
            }
        }
        size_t ti = i + 1;
        if (i > 0 && pre_twin[i - 1] && v[i - 1].h.tag && v[i - 1].h.tag->targetMask == other) ti = i - 1;
        const bool next_is_twin = ti == i - 1 || other_at(i + 1);
        if (!next_is_twin) {
            if (!want.empty()) {
                ++D.twin_missing;
                fail("twin_missing", "submit=%" PRIu64 " batch=%zu tag=%s cbs=%u ops=%zu frame=%s: no batch for the other card follows", D.submits, i, cname(m), b.n,
                     want.size(), fr(b.h));
            }
            continue;
        }
        twin[ti] = true;
        if (ti < i) ++D.twin_before;
        ++D.twin_batches;
        std::vector<uint64_t> got;
        bool bad_content = false;
        concat_ops(v[ti], got, &bad_content);
        D.twin_ops += got.size();
        if (bad_content)
            fail("twin_render", "submit=%" PRIu64 " batch=%zu: a command buffer of the twin batch recorded render work, a pipeline, a side effect or a timestamp",
                 D.submits, ti);
        if (got != want) {
            ++D.twin_mismatch;
            size_t a = 0;
            while (a < got.size() && a < want.size() && got[a] == want[a]) ++a;
            fail("twin_mismatch", "submit=%" PRIu64 " batch=%zu tag=%s: the twin batch holds %zu operations, the owner batch's command buffers %zu (first difference at %zu)",
                 D.submits, ti, cname(other), got.size(), want.size(), a);
        } else {
            ++D.twin_ok;
        }
    }
    // a batch for the card that does not own the program's frame that is not a twin batch (nor a sink)
    for (size_t i = 0; K.twins && !K.all_a && i < v.size(); ++i) {
        const BatchView& b = v[i];
        if (twin[i] || b.sink || !b.h.tag || !b.n || !b.h.frame) continue;
        const uint32_t m = b.h.tag->targetMask;
        if (K.gw_b && m == VK_PAIR_TARGET_B_BIT_WDB && owner_of(b.h.frame->frame) == VK_PAIR_TARGET_A_BIT_WDB) {  // round 14
            bool all = true;
            for (uint32_t k = 0; k < b.n; ++k) {
                const CbRec* r = rec(b.cb(k));
                if (!r || !gw_movable(*r)) all = false;
            }
            if (all) {
                ++GW.moved_ok;
                continue;
            }
        }
        if ((m == VK_PAIR_TARGET_A_BIT_WDB || m == VK_PAIR_TARGET_B_BIT_WDB) && m != owner_of(b.h.frame->frame) &&
            !(K.all_a_from >= 0 && b.h.frame->frame >= static_cast<uint64_t>(K.all_a_from)) && !subm_all_a())
            fail("wrong_card", "submit=%" PRIu64 " batch=%zu cbs=%u frame=%" PRIu64 " owner=%s tag=%s (not a twin batch)", D.submits, i, b.n, b.h.frame->frame,
                 cname(owner_of(b.h.frame->frame)), cname(m));
    }
}

// The timeline values of a vkQueueSubmit batch (after the mock's structs).
const VkTimelineSemaphoreSubmitInfo* tl_of(const void* chain) {
    for (auto* p = static_cast<const VkBaseInStructure*>(chain); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) return reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(p);
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL m_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    std::vector<VkSubmitInfo> out(s, s + n);
    bool refuse = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        ++D.submits;
        std::vector<BatchView> views(n);
        for (uint32_t i = 0; i < n; ++i) {
            const Head h = strip(s[i].pNext);
            out[i].pNext = h.rest;
            refuse = check_batch(i, h, s[i].commandBufferCount) || refuse;
            BatchView& b = views[i];
            b.h = h;
            b.cbs = s[i].pCommandBuffers;
            b.n = s[i].commandBufferCount;
            const VkTimelineSemaphoreSubmitInfo* tl = tl_of(h.rest);
            for (uint32_t j = 0; j < s[i].waitSemaphoreCount; ++j)
                b.waits.push_back({s[i].pWaitSemaphores[j], tl && j < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[j] : 0});
            for (uint32_t j = 0; j < s[i].signalSemaphoreCount; ++j)
                b.sigs.push_back({s[i].pSignalSemaphores[j], tl && j < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[j] : 0});
        }
        check_submit(q, views, f);
        if (D.lost) refuse = true;
    }
    VkResult r;
    if (shared_q(q)) {
        std::lock_guard<std::mutex> ql(qmu);
        r = D.submit(real_q(q), n, out.data(), f);
    } else {
        r = D.submit(q, n, out.data(), f);
    }
    return refuse ? VK_ERROR_DEVICE_LOST : r;
}

VkResult submit2(PFN_vkQueueSubmit2 fn, VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    std::vector<VkSubmitInfo2> out(s, s + n);
    bool refuse = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        ++D.submits;
        std::vector<BatchView> views(n);
        for (uint32_t i = 0; i < n; ++i) {
            const Head h = strip(s[i].pNext);
            out[i].pNext = h.rest;
            refuse = check_batch(i, h, s[i].commandBufferInfoCount) || refuse;
            BatchView& b = views[i];
            b.h = h;
            b.cbis = s[i].pCommandBufferInfos;
            b.n = s[i].commandBufferInfoCount;
            for (uint32_t j = 0; j < s[i].waitSemaphoreInfoCount; ++j) b.waits.push_back({s[i].pWaitSemaphoreInfos[j].semaphore, s[i].pWaitSemaphoreInfos[j].value});
            for (uint32_t j = 0; j < s[i].signalSemaphoreInfoCount; ++j) b.sigs.push_back({s[i].pSignalSemaphoreInfos[j].semaphore, s[i].pSignalSemaphoreInfos[j].value});
        }
        check_submit(q, views, f);
        if (D.lost) refuse = true;
    }
    VkResult r;
    if (shared_q(q)) {
        std::lock_guard<std::mutex> ql(qmu);
        r = fn(real_q(q), n, out.data(), f);
    } else {
        r = fn(q, n, out.data(), f);
    }
    return refuse ? VK_ERROR_DEVICE_LOST : r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) { return submit2(D.submit2, q, n, s, f); }
VKAPI_ATTR VkResult VKAPI_CALL m_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    return submit2(D.submit2khr ? D.submit2khr : D.submit2, q, n, s, f);
}

VKAPI_ATTR VkResult VKAPI_CALL m_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR* pi) {
    VkPresentInfoKHR x = *pi;
    {
        std::lock_guard<std::mutex> lk(mu);
        ++D.presents;
        const Head h = strip(pi->pNext);
        x.pNext = h.rest;
        const uint32_t m = h.tag ? h.tag->targetMask : 0;
        if (m == 1) ++D.present_a;
        if (m == 2) ++D.present_b;
        if (!h.tag) fail("untagged", "present=%" PRIu64, D.presents);
        // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): the present copies its tag card's image; a wait on an owner-scoped signal must cover that
        // card's share of what the merged signal would have (present_early); counted when it does not cover the other card's (released
        // before the other card's share was done: the point of the knob)
        for (uint32_t i = 0; i < pi->waitSemaphoreCount && h.tag && K.sync; ++i) {
            auto it = Y.bin.find(hk(pi->pWaitSemaphores[i]));
            if (it == Y.bin.end()) continue;
            if (!it->second.narrowed) {
                ++D.ps_present_merged;
                continue;
            }
            ++D.ps_present_owner;
            const int c = m == VK_PAIR_TARGET_B_BIT_WDB ? 1 : 0;
            if (!covers_card(it->second.clk, it->second.full, c)) {
                ++D.ps_present_early;
                fail("present_early", "present=%" PRIu64 " tag=%s: it waits on an owner-scoped signal that does not cover card %s's work (round 18)",
                     D.presents, cname(m), c ? "b" : "a");
            }
            if (!covers_card(it->second.clk, it->second.full, 1 - c)) ++D.ps_present_released;
        }
        for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) Y.bin.erase(hk(pi->pWaitSemaphores[i]));  // the present consumes them
        if (K.all_a && h.tag && m != VK_PAIR_TARGET_A_BIT_WDB) fail("not_a_dry", "present=%" PRIu64 " tag=%s", D.presents, cname(m));
        if (!h.frame) {
            ++D.noframe;
        } else {
            const uint64_t f = h.frame->frame;
            if ((K.all_a_from >= 0 && f >= static_cast<uint64_t>(K.all_a_from)) || subm_all_a()) {
                if (m != VK_PAIR_TARGET_A_BIT_WDB) fail("not_a", "present=%" PRIu64 " frame=%" PRIu64 " tag=%s", D.presents, f, cname(m));
            } else if (h.tag && !K.all_a && m != owner_of(f)) {
                fail("wrong_present", "present=%" PRIu64 " frame=%" PRIu64 " owner=%s tag=%s", D.presents, f, cname(owner_of(f)), cname(m));
            }
            if (K.fallback_at >= 0 && !D.injected && f >= static_cast<uint64_t>(K.fallback_at)) {
                D.injected = true;
                D.fallback = 1;
                std::fprintf(stderr, "WDBPAIR_INJECT fallback at the present of frame %" PRIu64 " (fallbackSubmits=1%s)\n", f,
                             K.hide_fallback ? ", hidden from vkGetPairInfoWDB" : "");
            }
        }
        if (K.trace)
            std::fprintf(stderr, "WDBPAIR_PRESENT n=%" PRIu64 " frame=%s tag=%s\n", D.presents, h.frame ? std::to_string(h.frame->frame).c_str() : "-",
                         cname(m));
    }
    if (shared_q(q)) {
        std::lock_guard<std::mutex> ql(qmu);
        return D.present(real_q(q), &x);
    }
    return D.present(q, &x);
}

// ---- queues (WDBPAIR_QUEUES=2) --------------------------------------------------------------------------------------------------
VKAPI_ATTR void VKAPI_CALL m_GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue* q) {
    if (g_fake && family == g_fake_family && index == 1) {
        *q = reinterpret_cast<VkQueue>(g_fake);
        return;
    }
    L.GetDeviceQueue(d, family, index, q);
    if (g_fake && family == g_fake_family && index == 0) g_fake->real = *q;
}
VKAPI_ATTR void VKAPI_CALL m_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2* qi, VkQueue* q) {
    if (g_fake && qi && qi->queueFamilyIndex == g_fake_family && qi->queueIndex == 1) {
        *q = reinterpret_cast<VkQueue>(g_fake);
        return;
    }
    L.GetDeviceQueue2(d, qi, q);
    if (g_fake && qi && qi->queueFamilyIndex == g_fake_family && qi->queueIndex == 0) g_fake->real = *q;
}
// G3: an idle (of the queue, or of the device) completes everything earlier: the inherited-wait clock of that queue (every queue) is met
void idle_clear(VkQueue q) {
    std::lock_guard<std::mutex> lk(mu);
    for (auto& [h, i] : Y.qidx)
        if (!q || h == q) {
            Y.inherited[static_cast<size_t>(i)].clear();
            ++D.idle_clears;
            {  // round 8: the host saw the queue's work on both cards done (round 12b: always noted; applied to lanes under XSYNC)
                host_join(Y.lane[static_cast<size_t>(2 * i)]);
                host_join(Y.lane[static_cast<size_t>(2 * i + 1)]);
            }
        }
}
VKAPI_ATTR VkResult VKAPI_CALL m_QueueWaitIdle(VkQueue q) {
    VkResult r;
    if (shared_q(q)) {
        std::lock_guard<std::mutex> ql(qmu);
        r = L.QueueWaitIdle(real_q(q));
    } else {
        r = L.QueueWaitIdle(q);
    }
    if (r == VK_SUCCESS) idle_clear(q);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_DeviceWaitIdle(VkDevice d) {
    VkResult r;
    {
        std::lock_guard<std::mutex> ql(qmu);
        r = L.DeviceWaitIdle(d);
    }
    if (r == VK_SUCCESS) idle_clear(VK_NULL_HANDLE);
    return r;
}
// Round 8 (WDBPAIR_XSYNC): the host's waits and reads: what they prove done is done before every later submit
VKAPI_ATTR VkResult VKAPI_CALL m_WaitForFences(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t t) {
    const VkResult r = L.WaitForFences(d, n, f, all, t);
    if (r == VK_SUCCESS) {  // (round 12b: always noted, X.seen; the lanes take X.host only under XSYNC)
        std::lock_guard<std::mutex> lk(mu);
        for (uint32_t i = 0; i < n; ++i) {
            auto it = X.fence.find(hk(f[i]));
            if (it != X.fence.end() && (all || L.GetFenceStatus(d, f[i]) == VK_SUCCESS)) host_join(it->second);
        }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_GetFenceStatus(VkDevice d, VkFence f) {
    const VkResult r = L.GetFenceStatus(d, f);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = X.fence.find(hk(f));
        if (it != X.fence.end()) host_join(it->second);
    }
    return r;
}
void host_reached(uint64_t sem, uint64_t c) {  // under mu: every recorded signal of `sem` at or below counter value c is done
    auto t = Y.tl.find(sem);
    if (t == Y.tl.end()) return;
    for (auto it = t->second.begin(); it != t->second.end() && it->first <= c; ++it) host_join(it->second.clk);
}
VKAPI_ATTR VkResult VKAPI_CALL m_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t) {
    const VkResult r = L.WaitSemaphores(d, wi, t);
    if (r == VK_SUCCESS && wi) {
        for (uint32_t i = 0; i < wi->semaphoreCount; ++i) {
            uint64_t c = 0;
            if (L.GetSemaphoreCounterValue(d, wi->pSemaphores[i], &c) != VK_SUCCESS) continue;
            std::lock_guard<std::mutex> lk(mu);
            host_reached(hk(wi->pSemaphores[i]), c);
        }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_GetSemaphoreCounterValue(VkDevice d, VkSemaphore sem, uint64_t* v) {
    const VkResult r = L.GetSemaphoreCounterValue(d, sem, v);
    if (r == VK_SUCCESS && v) {
        std::lock_guard<std::mutex> lk(mu);
        host_reached(hk(sem), *v);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL m_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo* b, VkFence f) {
    if (shared_q(q)) {
        std::lock_guard<std::mutex> ql(qmu);
        return L.QueueBindSparse(real_q(q), n, b, f);
    }
    return L.QueueBindSparse(q, n, b, f);
}
// The graphics family shows two queues (lavapipe has one).
void raise_count(VkQueueFamilyProperties& p, uint32_t family) {
    if (K.queues >= 2 && (p.queueFlags & VK_QUEUE_GRAPHICS_BIT) && p.queueCount == 1 && (g_fake_family == ~0u || g_fake_family == family)) {
        p.queueCount = 2;
        g_fake_family = family;
    }
}
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties* p);
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties2* p);

VKAPI_ATTR VkResult VKAPI_CALL m_GetPairInfoWDB(VkDevice, VkPairDeviceInfoWDB* info) {
    if (!info || info->sType != VK_STRUCTURE_TYPE_PAIR_DEVICE_INFO_WDB) return VK_ERROR_INITIALIZATION_FAILED;
    std::lock_guard<std::mutex> lk(mu);
    void* next = info->pNext;
    std::memset(info, 0, sizeof *info);
    info->sType = VK_STRUCTURE_TYPE_PAIR_DEVICE_INFO_WDB;
    info->pNext = next;
    info->cardCount = K.cards;
    std::snprintf(info->pciAddress[0], sizeof info->pciAddress[0], "0000:03:00.0");
    if (K.cards >= 2) std::snprintf(info->pciAddress[1], sizeof info->pciAddress[1], "0000:07:00.0");
    info->cardLost[1] = K.card_lost ? VK_TRUE : VK_FALSE;
    info->deviceLost = D.lost ? VK_TRUE : VK_FALSE;
    info->fallbackSubmits = K.hide_fallback ? 0 : D.fallback;
    info->refusedSubmits = D.refused;
    // spec 3 (ruling 72b): divergence is sticky after a fallback; hidden with it in the negative control
    info->diverged = (!K.hide_fallback && D.fallback) ? VK_TRUE : VK_FALSE;
    info->untaggedTarget = VK_PAIR_TARGET_BOTH_WDB;
    info->aOnlyObjects = 0;
    // round 9 (spec 5, REVIEW10B R10B-L1): the driver's RADV_PAIR_XSYNC switch, reported as the real driver does (only at
    // WDBPAIR_SPEC >= 5; a spec-4 mock leaves the chained structure untouched): on in the WDBPAIR_XSYNC=1 mode
    if (K.spec >= 5)
        for (VkBaseOutStructure* x = static_cast<VkBaseOutStructure*>(next); x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_PAIR_DEVICE_SYNC_INFO_WDB)
                reinterpret_cast<VkPairDeviceSyncInfoWDB*>(x)->noImplicitCrossCardWait = K.xsync ? VK_TRUE : VK_FALSE;
    // round 10 (spec 6): the split support (graphics queue only, as the driver's stage 1)
    if (K.spec >= 6)
        for (VkBaseOutStructure* x = static_cast<VkBaseOutStructure*>(next); x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_PAIR_SPLIT_PROPERTIES_WDB) {
                auto* sp = reinterpret_cast<VkPairSplitPropertiesWDB*>(x);
                sp->splitSupported = split_supported() ? VK_TRUE : VK_FALSE;
                sp->graphicsQueue = sp->splitSupported;
                sp->computeQueue = VK_FALSE;
            }
    return VK_SUCCESS;
}

// Mesa answers instance-level names only for a real instance: the newest lavapipe instance (lavapipe dispatches through the object,
// so any of its instances' entry points serve every object).
std::atomic<VkInstance> g_inst{VK_NULL_HANDLE};
PFN_vkVoidFunction lvp_inst(VkInstance i, const char* n) { return lvp.gipa(i ? i : g_inst.load(), n); }

VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* p) {
    auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(lvp_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceMemoryProperties"));
    if (fn) fn(pd, p);
    split_props(p);
}
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* p) {
    auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(lvp_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceMemoryProperties2"));
    if (fn) fn(pd, p);
    if (p) split_props(&p->memoryProperties);
}

VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties* p) {
    auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(lvp_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (fn) fn(pd, n, p);
    if (p && n)
        for (uint32_t i = 0; i < *n; ++i) raise_count(p[i], i);
}
VKAPI_ATTR void VKAPI_CALL m_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice pd, uint32_t* n, VkQueueFamilyProperties2* p) {
    auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(lvp_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceQueueFamilyProperties2"));
    if (fn) fn(pd, n, p);
    if (p && n)
        for (uint32_t i = 0; i < *n; ++i) raise_count(p[i].queueFamilyProperties, i);
}

VKAPI_ATTR VkResult VKAPI_CALL m_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out) {
    auto fn = reinterpret_cast<PFN_vkCreateInstance>(lvp.gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = fn(ci, a, out);
    if (r == VK_SUCCESS) g_inst.store(*out);
    return r;
}
VKAPI_ATTR void VKAPI_CALL m_DestroyInstance(VkInstance i, const VkAllocationCallbacks* a) {
    auto fn = reinterpret_cast<PFN_vkDestroyInstance>(lvp.gipa(i, "vkDestroyInstance"));
    VkInstance cur = i;
    g_inst.compare_exchange_strong(cur, VK_NULL_HANDLE);
    if (fn) fn(i, a);
}

VKAPI_ATTR VkResult VKAPI_CALL m_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer, uint32_t* count,
                                                                    VkExtensionProperties* props) {
    auto fn = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(lvp_inst(VK_NULL_HANDLE, "vkEnumerateDeviceExtensionProperties"));
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    if (layer || K.no_ext) return fn(pd, layer, count, props);
    uint32_t n = 0;
    VkResult r = fn(pd, nullptr, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    std::vector<VkExtensionProperties> all(n + 1);
    r = fn(pd, nullptr, &n, all.data());
    if (r < 0) return r;
    all.resize(n);
    VkExtensionProperties e{};
    std::snprintf(e.extensionName, sizeof e.extensionName, "%s", VK_WDB_PAIR_EXTENSION_NAME);
    e.specVersion = K.spec;  // WDBPAIR_SPEC (3 default; 4 = round 7's VkPairBatchInfoWDB)
    all.push_back(e);
    if (!props) {
        *count = static_cast<uint32_t>(all.size());
        return VK_SUCCESS;
    }
    const uint32_t k = *count < all.size() ? *count : static_cast<uint32_t>(all.size());
    for (uint32_t j = 0; j < k; ++j) props[j] = all[j];
    *count = k;
    return k < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL m_GetDeviceProcAddr(VkDevice d, const char* n);

VKAPI_ATTR void VKAPI_CALL m_DestroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
    PFN_vkDestroyDevice fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (d == D.dev) {
            std::fprintf(stderr,
                         "WDBPAIR_SUMMARY submits=%" PRIu64 " batches=%" PRIu64 " cb_batches=%" PRIu64 " a=%" PRIu64 " b=%" PRIu64 " both=%" PRIu64
                         " empty=%" PRIu64 " untagged=%" PRIu64 " presents=%" PRIu64 " present_a=%" PRIu64 " present_b=%" PRIu64 " noframe=%" PRIu64
                         " other_card=%" PRIu64 " dup=%" PRIu64 " fails=%" PRIu64 " fallback=%" PRIu64 " refused=%" PRIu64 " lost=%d b_after_fallback=%" PRIu64
                         " injected=%d twin_batches=%" PRIu64 " twin_ok=%" PRIu64 " twin_missing=%" PRIu64 " twin_mismatch=%" PRIu64 " twin_ops=%" PRIu64
                         " bufw_both=%" PRIu64 " bufw_conflict=%" PRIu64 " ts_both=%" PRIu64 " side_cbs=%" PRIu64 " mem=%s cf_both=%" PRIu64
                         " hvstore_cbs=%" PRIu64 " loading_both=%" PRIu64 " loading_single=%" PRIu64 " loading_side_both=%" PRIu64 " conflict=%s wait_other=%" PRIu64 " twin_before=%" PRIu64
                         " cf_all_both=%" PRIu64 " event_both=%" PRIu64 " spec=%u binfo=%" PRIu64 " d7=%" PRIu64 " scoped_sigs=%" PRIu64
                         " cf_sized_owner=%" PRIu64 " cf_sized_both=%" PRIu64 " accel_both=%" PRIu64 " accel_single=%" PRIu64 " accel_loading=%" PRIu64
                         " accel_solo=%" PRIu64 " solo=%d solo_owner=%" PRIu64 " solo_both=%" PRIu64 " as_reads=%" PRIu64 " as_writes=%" PRIu64 " as_stale=%" PRIu64
                         " accel_shared=%" PRIu64 " rt=%d rt_bufw_single=%" PRIu64 " rt_bufw_both=%" PRIu64 " asq_skewed=%" PRIu64 "\n",
                         D.submits, D.batches, D.cb_batches, D.a, D.b, D.both, D.empty, D.untagged, D.presents, D.present_a, D.present_b, D.noframe,
                         D.other_card, D.dup, D.fails, D.fallback, D.refused, D.lost ? 1 : 0, D.b_after_fallback, D.injected ? 1 : 0, D.twin_batches, D.twin_ok, D.twin_missing,
                         D.twin_mismatch, D.twin_ops, D.bufw_both, D.bufw_conflict, D.ts_both, D.side_cbs, K.mem_split && lvp_one_type ? "split" : "lvp",
                         D.cf_both, D.hvstore_cbs, D.loading_both, D.loading_single, D.loading_side_both, cf_name(), D.wait_other, D.twin_before,
                         D.cf_all_both, D.event_both, K.spec, D.binfo, D.d7, D.scoped_sigs, D.cf_sized_owner, D.cf_sized_both, D.accel_both, D.accel_single,
                         D.accel_loading, D.accel_solo, K.solo ? 1 : 0, D.solo_owner, D.solo_both, D.as_reads, D.as_writes, D.as_stale, D.accel_shared,
                         K.rt ? 1 : 0, D.rt_bufw_single, D.rt_bufw_both, D.asq_skewed);
            if (K.ghost)
                std::fprintf(stderr, "WDBPAIR_GHOST_SUMMARY ghost=1 cbs=%" PRIu64 " qwrites=%" PRIu64 " qwaits=%" PRIu64 " ewaits=%" PRIu64 " hostreads=%" PRIu64 " wait_fail=%" PRIu64 "\n",
                             D.ghost_cbs, D.ghost_qwrites, D.ghost_qwaits, D.ghost_ewaits, D.ghost_hostreads, D.ghost_wait_fail);
            if (K.test_twin_full || K.test_owner_other)
                std::fprintf(stderr, "WDBPAIR_TEST_SUMMARY twin_full=%d owner_other=%d injected=%" PRIu64 "\n", K.test_twin_full ? 1 : 0,
                             K.test_owner_other ? 1 : 0, test_injected);
            if (K.spec >= 6)
                std::fprintf(stderr,
                             "WDBPAIR_SPLIT_SUMMARY spec=%u split=%d supported=%d cls_calls=%" PRIu64 " pipe_cls=%" PRIu64 " pipe_owner=%" PRIu64 " cbinfo=%" PRIu64
                             " split_batches=%" PRIu64 " split_cbs=%" PRIu64 " split_onecard=%" PRIu64 " split_missed=%" PRIu64 " split_skips=%" PRIu64
                             " split_owner=%" PRIu64 " split_loading=%" PRIu64 " split_unsplit=%" PRIu64 " split_vouch=%" PRIu64 " split_unsup=%" PRIu64
                             " seg_upload_owner=%" PRIu64 " split_qmix=%" PRIu64 " qp_split=%" PRIu64 " qp_whole=%" PRIu64 " refl_list=%" PRIu64
                             " refl_only=%" PRIu64 " refl_disagree=%" PRIu64 " qp_unordered=%" PRIu64 " qp_could=%" PRIu64
                             " split_qocc=%" PRIu64 " qp_bc=%" PRIu64 "\n",
                             K.spec, K.split ? 1 : 0, split_supported() ? 1 : 0, D.cls_calls, D.pipe_cls, D.pipe_owner, D.cbinfo, D.split_batches, D.split_cbs,
                             D.split_onecard, D.split_missed, D.split_skips, D.split_owner, D.split_loading, D.split_unsplit, D.split_vouch, D.split_unsup,
                             D.seg_upload_owner, D.split_qmix, D.qp_split, D.qp_whole, D.refl_list, D.refl_only, D.refl_disagree, D.qp_unordered, D.qp_could,
                             D.split_qocc, D.qp_bc);
            if (K.spec >= 6 && K.split)  // round 19 (M19-PIPE-OWNER.md): skip_work = OWNER-class work commands of split lists in owner batches
                std::fprintf(stderr,
                             "WDBPAIR_PIPEOWN_SUMMARY po=%d named=%zu keep=%zu skip_work=%" PRIu64 " po_skips=%" PRIu64 " po_owner_cmds=%" PRIu64
                             " po_both_cmds=%" PRIu64 " pipes_hashed=%zu\n",
                             K.po_on ? 1 : 0, K.po_named.size(), K.po_keep.size(), D.skip_work, D.po_skips, D.po_owner_cmds, D.po_both_cmds,
                             M.pipe_hash.size());
            if (K.seg || K.split)
                std::fprintf(stderr,
                             "WDBPAIR_SEG_SUMMARY seg=1 cmds=%" PRIu64 " owner=%" PRIu64 " both=%" PRIu64 " seg_bufw_owner=%" PRIu64 " seg_side_both=%" PRIu64
                             " seg_accel_owner=%" PRIu64 " seg_trace_unbuilt=%" PRIu64 " seg_unclassed=%" PRIu64 " seg_layer_cmds=%" PRIu64 " seg_both_extra=%" PRIu64
                             " as_reads=%" PRIu64 " as_writes=%" PRIu64 " rt_pipes=%" PRIu64 " rt_pipes_write=%" PRIu64 "\n",
                             D.seg_cmds, D.seg_owner, D.seg_both, D.seg_bufw_owner, D.seg_side_both, D.seg_accel_owner, D.seg_trace_unbuilt, D.seg_unclassed,
                             D.seg_layer_cmds, D.seg_both_extra, D.seg_as_reads, D.seg_as_writes, D.rt_pipes, D.rt_pipes_write);
            std::fprintf(stderr,
                         "WDBPAIR_SYNC_SUMMARY sync=%d cross_wait=%" PRIu64 " lost_wait=%" PRIu64 " signal_place=%" PRIu64 " fence_scope=%" PRIu64
                         " early_wait=%" PRIu64 " sinks=%" PRIu64 " groups=%" PRIu64 " group_waits=%" PRIu64 " waits_known=%" PRIu64 " waits_unknown=%" PRIu64
                         " wait_card_checks=%" PRIu64 " queues=%zu lost_inherited=%" PRIu64 " inherited_checks=%" PRIu64 " idle_clears=%" PRIu64 "\n",
                         K.sync ? 1 : 0, D.cross_wait, D.lost_wait, D.signal_place, D.fence_scope, D.early_wait, D.sinks, D.groups, D.group_waits,
                         D.waits_known, D.waits_unknown, D.wait_card_checks, Y.qc.size(), D.lost_inherited, D.inherited_checks, D.idle_clears);
            std::fprintf(stderr,
                         "WDBPAIR_PSCOPE_SUMMARY ps_sigs=%" PRIu64 " ps_consumed=%" PRIu64 " present_owner=%" PRIu64 " present_merged=%" PRIu64
                         " present_released=%" PRIu64 " present_early=%" PRIu64 " ps_consumer=%" PRIu64 "\n",
                         D.ps_sigs, D.ps_consumed, D.ps_present_owner, D.ps_present_merged, D.ps_present_released, D.ps_present_early, D.ps_consumer);
            std::fprintf(stderr,
                         "WDBPAIR_CSCOPE_SUMMARY chain=%d cs_sigs=%" PRIu64 " consumed=%" PRIu64 " bin_b=%" PRIu64 " bin_cross_b=%" PRIu64
                         " present_early=%" PRIu64 " consumer=%" PRIu64 "\n",
                         K.chain ? 1 : 0, D.cs_sigs, D.ps_consumed, D.bin_b, D.bin_cross_b, D.ps_present_early, D.ps_consumer);
            for (size_t i = 0; i < Y.qc.size(); ++i)
                std::fprintf(stderr, "WDBPAIR_XQ q=%zu batches=%" PRIu64 " a=%" PRIu64 " b=%" PRIu64 " both=%" PRIu64 " empty=%" PRIu64 " sinks=%" PRIu64 "\n", i,
                             Y.qc[i].batches, Y.qc[i].a, Y.qc[i].b, Y.qc[i].both, Y.qc[i].empty, Y.qc[i].sinks);
            {
                std::lock_guard<std::mutex> rl(rec_mu);
                if (M.db_desc || M.db_binds || M.db_offsets)  // round 12
                    std::fprintf(stderr,
                                 "WDBPAIR_DB_SUMMARY desc=%" PRIu64 " desc_hv=%" PRIu64 " binds=%" PRIu64 " offsets=%" PRIu64 " hv_cbs=%" PRIu64 "\n",
                                 M.db_desc, M.db_desc_hv, M.db_binds, M.db_offsets, M.db_hv_cbs);
            }
            if (K.img_both)  // SN2 P2
                std::fprintf(stderr, "WDBPAIR_IMG_SUMMARY img_both=1 img_lists=%" PRIu64 " img_lists_both=%" PRIu64 " img_ts_both=%" PRIu64 " swap_lists=%" PRIu64
                                     " swap_both=%" PRIu64 "\n",
                             D.img_lists, D.img_lists_both, D.img_ts_both, D.swap_lists, D.swap_both);
            std::fprintf(stderr, "WDBPAIR_GW_SUMMARY gw_b=%d gw_waits=%" PRIu64 " gw_block_ab=%" PRIu64 " gw_implicit_ba=%" PRIu64 " gw_moved_ok=%" PRIu64
                                 " stall_us=%" PRIu64 "\n",
                         K.gw_b ? 1 : 0, GW.waits, GW.block_ab, GW.implicit_ba, GW.moved_ok, GW.stall_us);  // round 14
            if (K.xsync)
                std::fprintf(stderr,
                             "WDBPAIR_XSYNC_SUMMARY xsync=1 checks=%" PRIu64 " xorder_ba=%" PRIu64 " xorder_ab=%" PRIu64 " gpuwait_ba=%" PRIu64
                             " gpuwait_ab=%" PRIu64 " host_joins=%" PRIu64 " objects=%zu hv_bda=%zu war_buf=%" PRIu64 " xwait_lane=%" PRIu64 "\n",
                             X.checks, X.ba, X.ab, X.gw_ba, X.gw_ab, X.host_joins, X.acc.size(), M.mem_bda.size(), X.war_buf, D.xwait_lane);
            fn = D.destroy;
            D = Dev{};
            Y = SyncModel{};
            X = XState{};
        }
    }
    if (!fn) fn = reinterpret_cast<PFN_vkDestroyDevice>(lvp_inst(VK_NULL_HANDLE, "vkDestroyDevice"));
    if (fn) fn(d, a);
}

VKAPI_ATTR VkResult VKAPI_CALL m_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* out) {
    auto fn = reinterpret_cast<PFN_vkCreateDevice>(lvp_inst(VK_NULL_HANDLE, "vkCreateDevice"));
    if (!fn || !ci) return VK_ERROR_INITIALIZATION_FAILED;
    VkDeviceCreateInfo c = *ci;
    std::vector<const char*> names;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        if (std::strcmp(ci->ppEnabledExtensionNames[i], VK_WDB_PAIR_EXTENSION_NAME) != 0) names.push_back(ci->ppEnabledExtensionNames[i]);
    c.enabledExtensionCount = static_cast<uint32_t>(names.size());
    c.ppEnabledExtensionNames = names.empty() ? nullptr : names.data();
    std::vector<VkDeviceQueueCreateInfo> qcis(ci->pQueueCreateInfos, ci->pQueueCreateInfos + ci->queueCreateInfoCount);
    bool fake = false;
    for (VkDeviceQueueCreateInfo& q : qcis)
        if (q.queueFamilyIndex == g_fake_family && q.queueCount == 2) {
            q.queueCount = 1;
            fake = true;
        }
    c.pQueueCreateInfos = qcis.data();
    const VkResult r = fn(pd, &c, a, out);
    if (r != VK_SUCCESS) return r;
    delete g_fake;
    g_fake = nullptr;
    if (fake) {
        g_fake = new FakeQueue;
        set_loader_magic_value(g_fake);
        std::fprintf(stderr, "WDBPAIR_QUEUES family=%u: queue 1 is the mock's own handle over lavapipe's queue 0\n", g_fake_family);
    }
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(lvp_inst(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
    std::lock_guard<std::mutex> lk(mu);
    if (D.dev) std::fprintf(stderr, "WDBPAIR_WARN a second device while one is alive: only the newest is checked\n");
    D = Dev{};
    D.dev = *out;
    D.gdpa = gdpa;
    D.destroy = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*out, "vkDestroyDevice"));
    D.submit = reinterpret_cast<PFN_vkQueueSubmit>(gdpa(*out, "vkQueueSubmit"));
    D.submit2 = reinterpret_cast<PFN_vkQueueSubmit2>(gdpa(*out, "vkQueueSubmit2"));
    D.submit2khr = reinterpret_cast<PFN_vkQueueSubmit2>(gdpa(*out, "vkQueueSubmit2KHR"));
    D.present = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(*out, "vkQueuePresentKHR"));
#define LV(n) L.n = reinterpret_cast<PFN_vk##n>(gdpa(*out, "vk" #n));
    LV(AllocateCommandBuffers) LV(FreeCommandBuffers) LV(BeginCommandBuffer) LV(EndCommandBuffer) LV(ResetCommandBuffer) LV(ResetCommandPool)
    LV(AllocateMemory) LV(FreeMemory) LV(BindBufferMemory) LV(BindBufferMemory2) LV(BindImageMemory) LV(BindImageMemory2)
    LV(GetBufferMemoryRequirements) LV(GetBufferMemoryRequirements2) LV(GetImageMemoryRequirements) LV(GetImageMemoryRequirements2)
    LV(GetDeviceBufferMemoryRequirements) LV(GetDeviceImageMemoryRequirements) LV(DestroyBuffer) LV(DestroyImage) LV(CreateImageView) LV(DestroyImageView) LV(CreateFramebuffer) LV(DestroyFramebuffer)
    LV(GetSwapchainImagesKHR) LV(CreateShaderModule) LV(CreateGraphicsPipelines) LV(CreateComputePipelines) LV(CreateQueryPool)
    LV(CreateSemaphore) LV(DestroySemaphore) LV(GetDeviceQueue) LV(GetDeviceQueue2) LV(QueueWaitIdle) LV(DeviceWaitIdle) LV(QueueBindSparse)
    LV(CmdExecuteCommands) LV(CmdBindPipeline) LV(CmdBeginRendering) LV(CmdEndRendering) LV(CmdBeginRenderPass) LV(CmdBeginRenderPass2)
    LV(CmdNextSubpass) LV(CmdNextSubpass2) LV(CmdEndRenderPass) LV(CmdEndRenderPass2) LV(CmdBeginQuery) LV(CmdEndQuery)
    LV(CmdResetQueryPool) LV(CmdWriteTimestamp) LV(CmdWriteTimestamp2) LV(CmdCopyQueryPoolResults) LV(CmdSetEvent) LV(CmdSetEvent2)
    LV(CmdResetEvent) LV(CmdResetEvent2) LV(CmdWaitEvents) LV(CmdWaitEvents2) LV(CmdPipelineBarrier) LV(CmdPipelineBarrier2)
    LV(CmdCopyBuffer) LV(CmdCopyBuffer2) LV(CmdCopyImage) LV(CmdCopyImage2) LV(CmdCopyBufferToImage) LV(CmdCopyBufferToImage2)
    LV(CmdCopyImageToBuffer) LV(CmdCopyImageToBuffer2) LV(CmdBlitImage) LV(CmdBlitImage2) LV(CmdResolveImage) LV(CmdResolveImage2)
    LV(CmdClearColorImage) LV(CmdClearDepthStencilImage) LV(CmdClearAttachments) LV(CmdFillBuffer) LV(CmdUpdateBuffer) LV(CmdBeginTransformFeedbackEXT)
    LV(AllocateDescriptorSets) LV(UpdateDescriptorSets) LV(CreateBufferView) LV(CmdBindDescriptorSets)
    LV(CmdDispatch) LV(CmdDispatchBase) LV(CmdDispatchIndirect) LV(CmdDraw) LV(CmdDrawIndexed) LV(CmdDrawIndirect) LV(CmdDrawIndexedIndirect)
    LV(CmdBuildAccelerationStructuresKHR) LV(CmdBuildAccelerationStructuresIndirectKHR) LV(CmdCopyAccelerationStructureKHR)
    LV(CmdCopyAccelerationStructureToMemoryKHR) LV(CmdCopyMemoryToAccelerationStructureKHR) LV(CmdWriteAccelerationStructuresPropertiesKHR)
    LV(CreateBuffer) LV(GetBufferDeviceAddress) LV(CreateAccelerationStructureKHR) LV(GetQueryPoolResults)
    LV(CreateRayTracingPipelinesKHR) LV(CmdTraceRaysKHR) LV(CmdTraceRaysIndirectKHR)
    LV(WaitForFences) LV(GetFenceStatus) LV(WaitSemaphores) LV(GetSemaphoreCounterValue)
    LV(GetDescriptorEXT) LV(CmdBindDescriptorBuffersEXT) LV(CmdSetDescriptorBufferOffsetsEXT)
#undef LV
    if (g_fake && L.GetDeviceQueue) L.GetDeviceQueue(*out, g_fake_family, 0, &g_fake->real);
    {
        std::lock_guard<std::mutex> rl(rec_mu);
        M = Model{};
        Y = SyncModel{};
    }
    return r;
}

PFN_vkVoidFunction device_intercept(const char* n) {
    if (!std::strcmp(n, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(m_GetDeviceProcAddr);
    if (!std::strcmp(n, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(m_DestroyDevice);
    if (!std::strcmp(n, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(m_QueueSubmit);
    if (!std::strcmp(n, "vkQueueSubmit2")) return reinterpret_cast<PFN_vkVoidFunction>(m_QueueSubmit2);
    if (!std::strcmp(n, "vkQueueSubmit2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(m_QueueSubmit2KHR);
    if (!std::strcmp(n, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(m_QueuePresentKHR);
    if (!std::strcmp(n, "vkGetPairInfoWDB") && !K.no_entry) return reinterpret_cast<PFN_vkVoidFunction>(m_GetPairInfoWDB);
    // round 10: the spec-6 entry points (a spec-5 driver has none)
    if (K.spec >= 6 && !K.no_entry) {
        if (!std::strcmp(n, "vkSetPipelinePairClassWDB")) return reinterpret_cast<PFN_vkVoidFunction>(m_SetPipelinePairClassWDB);
        if (!std::strcmp(n, "vkCmdSetPairClassWDB")) return reinterpret_cast<PFN_vkVoidFunction>(m_CmdSetPairClassWDB);
        if (!std::strcmp(n, "vkGetCommandBufferPairInfoWDB")) return reinterpret_cast<PFN_vkVoidFunction>(m_GetCommandBufferPairInfoWDB);
    }
    struct NF {
        const char* name;
        PFN_vkVoidFunction fn;
    };
#define F(name, fn) {name, reinterpret_cast<PFN_vkVoidFunction>(fn)}
    static const NF rec_fns[] = {
        F("vkAllocateMemory", m_AllocateMemory), F("vkFreeMemory", m_FreeMemory), F("vkBindBufferMemory", m_BindBufferMemory),
        F("vkBindBufferMemory2", m_BindBufferMemory2), F("vkBindBufferMemory2KHR", m_BindBufferMemory2), F("vkBindImageMemory", m_BindImageMemory),
        F("vkBindImageMemory2", m_BindImageMemory2), F("vkBindImageMemory2KHR", m_BindImageMemory2), F("vkDestroyBuffer", m_DestroyBuffer),
        F("vkDestroyImage", m_DestroyImage), F("vkCreateImageView", m_CreateImageView), F("vkDestroyImageView", m_DestroyImageView),
        F("vkCreateFramebuffer", m_CreateFramebuffer), F("vkDestroyFramebuffer", m_DestroyFramebuffer), F("vkGetBufferMemoryRequirements", m_GetBufferMemoryRequirements),
        F("vkGetImageMemoryRequirements", m_GetImageMemoryRequirements), F("vkGetBufferMemoryRequirements2", m_GetBufferMemoryRequirements2),
        F("vkGetBufferMemoryRequirements2KHR", m_GetBufferMemoryRequirements2), F("vkGetImageMemoryRequirements2", m_GetImageMemoryRequirements2),
        F("vkGetImageMemoryRequirements2KHR", m_GetImageMemoryRequirements2), F("vkGetDeviceBufferMemoryRequirements", m_GetDeviceBufferMemoryRequirements),
        F("vkGetDeviceBufferMemoryRequirementsKHR", m_GetDeviceBufferMemoryRequirements),
        F("vkGetDeviceImageMemoryRequirements", m_GetDeviceImageMemoryRequirements),
        F("vkGetDeviceImageMemoryRequirementsKHR", m_GetDeviceImageMemoryRequirements), F("vkGetSwapchainImagesKHR", m_GetSwapchainImagesKHR),
        F("vkCreateShaderModule", m_CreateShaderModule), F("vkCreateGraphicsPipelines", m_CreateGraphicsPipelines),
        F("vkCreateComputePipelines", m_CreateComputePipelines), F("vkCreateQueryPool", m_CreateQueryPool),
        F("vkCreateSemaphore", m_CreateSemaphore), F("vkDestroySemaphore", m_DestroySemaphore),
        F("vkGetDeviceQueue", m_GetDeviceQueue), F("vkGetDeviceQueue2", m_GetDeviceQueue2), F("vkQueueWaitIdle", m_QueueWaitIdle), F("vkDeviceWaitIdle", m_DeviceWaitIdle),
        F("vkQueueBindSparse", m_QueueBindSparse),
        F("vkAllocateCommandBuffers", m_AllocateCommandBuffers), F("vkFreeCommandBuffers", m_FreeCommandBuffers),
        F("vkBeginCommandBuffer", m_BeginCommandBuffer), F("vkEndCommandBuffer", m_EndCommandBuffer), F("vkResetCommandBuffer", m_ResetCommandBuffer), F("vkResetCommandPool", m_ResetCommandPool),
        F("vkCmdExecuteCommands", m_CmdExecuteCommands), F("vkCmdBindPipeline", m_CmdBindPipeline), F("vkCmdBeginRendering", m_CmdBeginRendering),
        F("vkCmdBeginRenderingKHR", m_CmdBeginRendering), F("vkCmdEndRendering", m_CmdEndRendering), F("vkCmdEndRenderingKHR", m_CmdEndRendering),
        F("vkCmdBeginRenderPass", m_CmdBeginRenderPass), F("vkCmdBeginRenderPass2", m_CmdBeginRenderPass2),
        F("vkCmdBeginRenderPass2KHR", m_CmdBeginRenderPass2), F("vkCmdNextSubpass", m_CmdNextSubpass), F("vkCmdNextSubpass2", m_CmdNextSubpass2),
        F("vkCmdNextSubpass2KHR", m_CmdNextSubpass2), F("vkCmdEndRenderPass", m_CmdEndRenderPass), F("vkCmdEndRenderPass2", m_CmdEndRenderPass2),
        F("vkCmdEndRenderPass2KHR", m_CmdEndRenderPass2), F("vkCmdBeginQuery", m_CmdBeginQuery), F("vkCmdEndQuery", m_CmdEndQuery),
        F("vkCmdResetQueryPool", m_CmdResetQueryPool), F("vkCmdWriteTimestamp", m_CmdWriteTimestamp), F("vkCmdWriteTimestamp2", m_CmdWriteTimestamp2),
        F("vkCmdWriteTimestamp2KHR", m_CmdWriteTimestamp2), F("vkCmdCopyQueryPoolResults", m_CmdCopyQueryPoolResults),
        F("vkCmdSetEvent", m_CmdSetEvent), F("vkCmdSetEvent2", m_CmdSetEvent2), F("vkCmdSetEvent2KHR", m_CmdSetEvent2),
        F("vkCmdResetEvent", m_CmdResetEvent), F("vkCmdResetEvent2", m_CmdResetEvent2), F("vkCmdResetEvent2KHR", m_CmdResetEvent2),
        F("vkCmdWaitEvents", m_CmdWaitEvents), F("vkCmdWaitEvents2", m_CmdWaitEvents2), F("vkCmdWaitEvents2KHR", m_CmdWaitEvents2),
        F("vkCmdPipelineBarrier", m_CmdPipelineBarrier), F("vkCmdPipelineBarrier2", m_CmdPipelineBarrier2),
        F("vkCmdPipelineBarrier2KHR", m_CmdPipelineBarrier2), F("vkCmdCopyBuffer", m_CmdCopyBuffer), F("vkCmdCopyBuffer2", m_CmdCopyBuffer2),
        F("vkCmdCopyBuffer2KHR", m_CmdCopyBuffer2), F("vkCmdCopyImage", m_CmdCopyImage), F("vkCmdCopyImage2", m_CmdCopyImage2),
        F("vkCmdCopyImage2KHR", m_CmdCopyImage2), F("vkCmdCopyBufferToImage", m_CmdCopyBufferToImage),
        F("vkCmdCopyBufferToImage2", m_CmdCopyBufferToImage2), F("vkCmdCopyBufferToImage2KHR", m_CmdCopyBufferToImage2),
        F("vkCmdCopyImageToBuffer", m_CmdCopyImageToBuffer), F("vkCmdCopyImageToBuffer2", m_CmdCopyImageToBuffer2),
        F("vkCmdCopyImageToBuffer2KHR", m_CmdCopyImageToBuffer2), F("vkCmdBlitImage", m_CmdBlitImage), F("vkCmdBlitImage2", m_CmdBlitImage2),
        F("vkCmdBlitImage2KHR", m_CmdBlitImage2), F("vkCmdResolveImage", m_CmdResolveImage), F("vkCmdResolveImage2", m_CmdResolveImage2),
        F("vkCmdResolveImage2KHR", m_CmdResolveImage2), F("vkCmdClearColorImage", m_CmdClearColorImage), F("vkCmdClearAttachments", m_CmdClearAttachments),
        F("vkCmdClearDepthStencilImage", m_CmdClearDepthStencilImage), F("vkCmdFillBuffer", m_CmdFillBuffer), F("vkCmdUpdateBuffer", m_CmdUpdateBuffer),
        F("vkCmdBeginTransformFeedbackEXT", m_CmdBeginTransformFeedbackEXT),
        F("vkAllocateDescriptorSets", m_AllocateDescriptorSets), F("vkUpdateDescriptorSets", m_UpdateDescriptorSets),
        F("vkCreateBufferView", m_CreateBufferView), F("vkCmdBindDescriptorSets", m_CmdBindDescriptorSets),
        F("vkCmdDispatch", m_CmdDispatch), F("vkCmdDispatchBase", m_CmdDispatchBase), F("vkCmdDispatchBaseKHR", m_CmdDispatchBase),
        F("vkCmdDispatchIndirect", m_CmdDispatchIndirect), F("vkCmdDraw", m_CmdDraw), F("vkCmdDrawIndexed", m_CmdDrawIndexed),
        F("vkCmdDrawIndirect", m_CmdDrawIndirect), F("vkCmdDrawIndexedIndirect", m_CmdDrawIndexedIndirect),
        F("vkCmdBuildAccelerationStructuresKHR", m_CmdBuildAccelerationStructuresKHR),
        F("vkCmdBuildAccelerationStructuresIndirectKHR", m_CmdBuildAccelerationStructuresIndirectKHR),
        F("vkCmdCopyAccelerationStructureKHR", m_CmdCopyAccelerationStructureKHR),
        F("vkCmdCopyAccelerationStructureToMemoryKHR", m_CmdCopyAccelerationStructureToMemoryKHR),
        F("vkCmdCopyMemoryToAccelerationStructureKHR", m_CmdCopyMemoryToAccelerationStructureKHR),
        F("vkCmdWriteAccelerationStructuresPropertiesKHR", m_CmdWriteAccelerationStructuresPropertiesKHR),
        F("vkCreateBuffer", m_CreateBuffer), F("vkGetBufferDeviceAddress", m_GetBufferDeviceAddress),
        F("vkGetBufferDeviceAddressKHR", m_GetBufferDeviceAddress), F("vkCreateAccelerationStructureKHR", m_CreateAccelerationStructureKHR),
        F("vkGetQueryPoolResults", m_GetQueryPoolResults),
        F("vkCreateRayTracingPipelinesKHR", m_CreateRayTracingPipelinesKHR), F("vkCmdTraceRaysKHR", m_CmdTraceRaysKHR),
        F("vkCmdTraceRaysIndirectKHR", m_CmdTraceRaysIndirectKHR),
        F("vkWaitForFences", m_WaitForFences), F("vkGetFenceStatus", m_GetFenceStatus), F("vkWaitSemaphores", m_WaitSemaphores),
        F("vkWaitSemaphoresKHR", m_WaitSemaphores), F("vkGetSemaphoreCounterValue", m_GetSemaphoreCounterValue),
        F("vkGetSemaphoreCounterValueKHR", m_GetSemaphoreCounterValue),
        F("vkGetDescriptorEXT", m_GetDescriptorEXT), F("vkCmdBindDescriptorBuffersEXT", m_CmdBindDescriptorBuffersEXT),  // round 12
        F("vkCmdSetDescriptorBufferOffsetsEXT", m_CmdSetDescriptorBufferOffsetsEXT),
    };
#undef F
    for (const NF& f : rec_fns)
        if (!std::strcmp(f.name, n)) return f.fn;
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL m_GetDeviceProcAddr(VkDevice d, const char* n) {
    if (!std::strcmp(n, "vkCmdPairTestClassWDB")) {  // stage 0: the test entry, only with WDBPAIR_SEG=1 (a real driver never offers it)
        init();
        return K.seg ? reinterpret_cast<PFN_vkVoidFunction>(m_CmdPairTestClassWDB) : nullptr;
    }
    if (PFN_vkVoidFunction f = device_intercept(n)) {
        // only what lavapipe has (vkQueueSubmit2KHR etc. follow its extensions); our own entry point always
        if (!std::strcmp(n, "vkGetPairInfoWDB") || !std::strcmp(n, "vkGetDeviceProcAddr") || !std::strcmp(n, "vkDestroyDevice") ||
            !std::strcmp(n, "vkSetPipelinePairClassWDB") || !std::strcmp(n, "vkCmdSetPairClassWDB") || !std::strcmp(n, "vkGetCommandBufferPairInfoWDB"))
            return f;
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(lvp_inst(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
        return gdpa && gdpa(d, n) ? f : nullptr;
    }
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(lvp_inst(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
    return gdpa ? gdpa(d, n) : nullptr;
}

PFN_vkVoidFunction instance_intercept(const char* n) {
    if (!std::strcmp(n, "vkEnumerateDeviceExtensionProperties")) return reinterpret_cast<PFN_vkVoidFunction>(m_EnumerateDeviceExtensionProperties);
    if (!std::strcmp(n, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(m_CreateDevice);
    if (!std::strcmp(n, "vkGetPhysicalDeviceMemoryProperties")) return reinterpret_cast<PFN_vkVoidFunction>(m_GetPhysicalDeviceMemoryProperties);
    if (!std::strcmp(n, "vkGetPhysicalDeviceMemoryProperties2") || !std::strcmp(n, "vkGetPhysicalDeviceMemoryProperties2KHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(m_GetPhysicalDeviceMemoryProperties2);
    if (!std::strcmp(n, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(m_CreateInstance);
    if (!std::strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties")) return reinterpret_cast<PFN_vkVoidFunction>(m_GetPhysicalDeviceQueueFamilyProperties);
    if (!std::strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties2") || !std::strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties2KHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(m_GetPhysicalDeviceQueueFamilyProperties2);
    if (!std::strcmp(n, "vkDestroyInstance")) return reinterpret_cast<PFN_vkVoidFunction>(m_DestroyInstance);
    return nullptr;
}

}  // namespace

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char* n);

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance i, const char* n) {
    if (!init()) return nullptr;
    if (!std::strcmp(n, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetInstanceProcAddr);
    if (!std::strcmp(n, "vk_icdGetPhysicalDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetPhysicalDeviceProcAddr);
    if (PFN_vkVoidFunction f = instance_intercept(n)) return f;
    if (PFN_vkVoidFunction f = device_intercept(n)) return f;
    return lvp.gipa(i, n);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char* n) {
    if (!init()) return nullptr;
    if (PFN_vkVoidFunction f = instance_intercept(n)) return f;
    return lvp.gpdpa ? lvp.gpdpa(i, n) : nullptr;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* v) {
    if (!init()) return VK_ERROR_INCOMPATIBLE_DRIVER;
    return lvp.neg(v);
}
