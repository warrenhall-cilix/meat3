# Critique of P3-xfer-variant.md

Verdict: buildable after corrections. Each correction below is binding on the builder unless the builder shows, with the code, that it is wrong (and says so in the report).

## 1. [major] Under an owner route, a B-side xfer variant that is bad because a command was dropped is almost always lost silently. Every B drop path that calls xfer_drop (b_gate failure, unwrap error, missing on B, no entry point) also sets kCbBIncomplete; see b_gate, b_dropped_missing and the generated drop branches. So in cb_variant the clause 'xs == kXBad -> Full if b_ok && !(f & kCbBIncomplete)' can never pick Full on B for a drop. The result is None, which only increments cbs_xfer_lost. Nothing in the spec reacts to that counter, so X2 (layout and query equivalence) stays broken for the rest of the run.

**Scenario.** A vkd3d-proton command list in an A-owned frame contains one command that B drops, for example a barrier whose nofilter array references an object missing on B. B's variant is kXBad and the command buffer is kCbBIncomplete, so B gets None. B never runs that list's other barriers, uploads or render-pass transitions. In B's next owned frame every barrier names an oldLayout that B's image is not in, which gives wrong pixels on RADV. Only cbs_xfer_lost moves, and AFR keeps running. The 2a BIncomplete stop only counts B-owned frames, so it does not catch this either.

**Correction.** Add a state kXPartial for 'a command was dropped on this device but the command buffer recorded and ended fine'. xfer_drop sets kXPartial, not kXBad. kXBad stays for allocation, loader_data, begin, end and secondary failures. cb_variant returns Xfer for kXPartial, which is the same thing Route::Mirror already does: it submits B's incomplete full recordings whenever b_ok (cb_runs_on ignores kCbBIncomplete under Mirror). The dropped command referenced an object B does not have, so leaving it out does not break B's layout state. Count these in a new statistic cbs_xfer_partial. Whenever cbs_xfer_lost would increment (the variant is truly unusable and the device cannot run the full recording), call afr::turn_off(md, a new OffReason XferLost) so the divergence never reaches a rendered frame. Update X2, X5, 6.2, 11.1 and 11.2 test 6 to match.

## 2. [major] The one-card RX 9070 XT run is presented as 'the only B-side layout evidence before D9', based on the claim that on RADV T is DCC-compressed, so a wrong layout shows up as wrong colours. That claim does not hold. RADV does not enable fast-clear or DCC metadata on single-sample images of 512x512 or smaller (radv_image_use_fast_clear_for_image_early), and T is 16x16 or 1x1. On GFX12 (RDNA4, RX 9070 XT) DCC is handled transparently and does not depend on layout transitions. B is created straight from the ICD, so the validation layer never sees B.

**Scenario.** With WDB_AFR_XFER=off, afr_layout and afr_layout_rp on the 9070 XT still show correct colours on B frames, so step 11.6.1 'passes' while proving nothing. A real B-side layout divergence (a lost or partial variant, or a proxy transition bug) goes unnoticed until two cards are installed.

**Correction.** Remove the DCC claim from 11.4, 11.6 and the risks section. State plainly that B-side layout correctness rests on the generated code being the same for A and B, plus the A-side VVL runs. Strengthen those runs: add VVL runs with pattern `b`, where A is the non-owner in every frame and so executes only xfer variants, and with pattern `a` (A always owner) to 5.8. Keep 11.6.1 as a crash and pixel check only. Optionally add a test-only per-device layout shadow (expected oldLayout per image subresource, checked at submit, behind a WDB_TEST knob) if B-side evidence is wanted before D9.

## 3. [major] Bench step 5.8 depends on a VVL baseline that does not exist, and its negative control cannot fail for the right reason. scripts/test-afr-lavapipe.sh has no validation-layer run today, so nobody knows whether Stage 2a's owner path (handover copy-in, proxies, wait-only work) is VVL-clean. 'errors > 0 with WDB_AFR_XFER=off' is satisfied by any error at all. The step also says 'all eight afr scenarios', but there are seven (afr_clear, afr_draw, afr_inflight plus the four new ones). The assertion format 'VALIDATION ... vvl_loaded=1 errors=0' does not match what wdb_smoke prints ('DIAG vvl_loaded=1', 'val_errors='), and assert_vvl_loaded exists only in test-mirror-lavapipe.sh.

**Scenario.** A pre-existing VVL error in the 2a handover (for example a syncval hazard on the copy-in) makes the positive half of 5.8 red for reasons outside P3. Alternatively, an unrelated error makes the negative control pass even though the layout oracle never fired.

**Correction.** Add a 2a baseline VVL step first, in build commit 2: owner `ab`, WDB_AFR_XFER=off, afr_clear/afr_draw/afr_inflight, val_errors=0. Fix whatever it finds, or whitelist it explicitly by VUID. In the negative control, require a specific image-layout message that names T (the layout-mismatch VUIDs for barrier oldLayout / render-pass initialLayout) and require that none of the errors concern swapchain images. Port assert_vvl_loaded into the afr script and use the real field names. Say seven scenarios.

## 4. [minor] The build order breaks the rule that every commit keeps both benches green. Commit 6 adds the four scenarios 'to the scenario list and to afr_scenarios-like lists'. Steps 5.1-5.5 iterate $afr_scenarios under exec=owner, and under Stage 2a afr_mixed fails there, which is exactly what 5.7 proves. Commit 5 says 5.8 proves the recorded variants valid, but 5.8 is only wired in commit 7. Step 11.6.4 needs D6's record timer, which P3 does not build and section 12 does not list as a dependency.

**Scenario.** An engineer appends afr_mixed to afr_scenarios in commit 6, and bench 5.1 goes red until commit 7. Alternatively, they reorder the commits to fix it.

**Correction.** Introduce a separate list, afr_xfer_scenarios. In commit 6 use it only in steps 2.x, 3.x and 4.x (no layer, mirror, exec=both). In commit 7 add it to the owner steps. Move the VVL claim from commit 5 to commit 7, or add a VVL run with recorded-but-unsubmitted variants in commit 5. Name D6's timer as a prerequisite of 11.6.4, or let P3 add a minimal record-time counter if D6 is late.

## 5. [minor] The on_cb_routed hook is badly placed for its consumers. It is called from cb_for while the batch is being built: before the real QueueSubmit, before it is known whether B's half is built at all (d=1 is skipped when b_usable turns false under bq_mutex), and never under Route::Mirror (d==0 returns early). D8 audit frames are routed Mirror by design.

**Scenario.** D5 records 'device 0 ran query pool Q' for a submit that A's driver then rejects (r<0, returned to the application). Or it records B as the executor and B's half then breaks out because B degraded. Either way, D5 later reads results from a device that never executed the work. After an audit frame, D5's last-executor table is stale.

**Correction.** Collect (cb, d, variant) in the arena during build. Call afr::on_cb_routed only after that device's QueueSubmit returns >= 0. Define the Mirror case explicitly: either call it with Variant::Full for both devices that executed, or document that Mirror means 'both executed, any device is current' and give D5 and D8 a route parameter.

## 6. [minor] The 2a counters in cb_for are specified as '... the 2a cbs_both / cbs_b_incomplete counting, unchanged ...'. That code reads the local variable `runs`, which no longer exists in cb_for. The obvious substitute, v == Full, is wrong: under OwnerB, A now runs Full when its own xfer variant is bad. That is not a B-incomplete case, but it would bump cbs_b_incomplete and AfrDev::incomplete_run, and after 8 frames AFR turns off with reason BIncomplete.

**Scenario.** A's lazy allocation of xcb[0] fails (out of memory) on a command buffer that is re-submitted every frame. Every B-owned frame then counts as incomplete, AFR stops with reason=b_incomplete, and the log points at B.

**Correction.** In cb_for, write `const bool runs = afr::cb_runs_on(route, d, f, b_ok);` and say that cbs_both, cbs_b_incomplete and note_b_incomplete keep using `runs`, never `v`. Add a unit or bench case: an A-side bad variant under OwnerB leaves cbs_b_incomplete unchanged.

## 7. [minor] The B-side calls on xfer command buffers outside the generated loop are under-specified with respect to invariant 22. vkEndCommandBuffer, vkResetCommandBuffer, vkFreeCommandBuffers and free_xfer on xcb[1] are described with b_usable gates but without `const BSanctioned`. dtab() counts a B call whenever the process-wide g_b_degraded is set and the thread holds no sanction, which is how every existing B call site is written. The xfer_live accounting is also undefined when free_xfer nulls xcb[1] without freeing it because B is out of use.

**Scenario.** Two devices exist and B of device 1 degrades. Device 2's application ends a command buffer, and the layer's End of xcb[1] on device 2's healthy B goes through dtab without a sanction, so b_calls_after_degrade is counted (bench 6.2 asserts 0). In a separate case, after a degrade, free_xfer nulls xcb[1] and xfer_live either never returns to its true value or goes negative at pool destroy.

**Correction.** Every xcb[1] call (allocate, begin, end, reset, free, execute) runs after `md->b_usable()` and inside `const BSanctioned bs;`, exactly like the existing cmdbuf.cpp code. xfer_live is decremented when a handle is dropped from CbEntry, whether it was freed or abandoned to B's pool, and never again at pool destroy for nulled handles.

## 8. [minor] X1 and section 3.3 disagree on the shared-host drop. X1 says commands dropped on a device make the variant kXBad. Section 3.3 deliberately does not call xfer_drop on the shared_host break, so B's variant stays kXReady without the write. 3.3 also leaves out the WDB_VERIFY redirect path (b_verify_redirect), where B records into a twin buffer, and the unwrapped arguments the xfer call reuses then point at the twin.

**Scenario.** An engineer implements X1 literally and adds xfer_drop to the shared_host branch. B's variant is then bad for every command buffer that copies into host-shared memory, and by problem 1 it is lost on A-owned frames.

**Correction.** Amend X1: 'minus commands into kFlagHostRead buffers, minus shared-host writes on B (invariant 12: A's write is visible to B through the shared bytes), minus commands dropped on d (kXPartial / kXBad)'. State that under WDB_VERIFY the xfer variant on B writes the twin, like B's full recording.

## 9. [minor] The exhaustiveness check does not force an xfer decision, despite 3.2's stated purpose. 'At least one afr class' is satisfied by render or both alone. The 2.2 table lists vkCmdResetEvent* and vkCmdWaitEvents* as 'both + none', but 2.3 puts them only under `both`. Draws, dispatches, BeginRendering and ClearAttachments carry only `render`. A command added later with only `render` or `both` passes the check unexamined.

**Scenario.** Acceleration-structure builds are later allowed with `afr both` only. The check passes, and nobody decides whether the build belongs in the xfer variant, which section 2.2 says the check would force.

**Correction.** Change rule 2 to: every generated vkCmd* carries exactly one of xfer, xfer_always or none (rule 7 already forbids two). Add the missing `none` lines: vkCmdDraw*, vkCmdDrawMesh*, vkCmdDispatch*, vkCmdBeginRendering{,KHR}, vkCmdClearAttachments, vkCmdResetEvent*, vkCmdWaitEvents*. Extend the 11.3 fixtures with a command that carries only `render`.

## 10. [minor] xfer_cb returns null for kXReady and kXOff without marking the variant bad, although the comment says 'treat as bad'. In addition, unit test 11.2 case 6 ('b_active false' makes xs[1] kXBad) cannot fail: xstate_at_begin already gives kXBad when B is not recording, before any command runs.

**Scenario.** A bug or an unexpected path leaves xrec=1 with xs[d]=kXOff or kXReady while recording. Commands are then silently left out of a variant that is still selected at submit (kXReady), and nothing is logged.

**Correction.** In xfer_cb, for kXReady and for kXOff with xrec set, set xs[d]=kXBad and log AFR_XFER_FAIL step=state. In 11.2 case 6, start from xs[1]=kXRec with b_active true, then make b_gate fail through b_live, a missing handle and a null entry point, and assert the transition.

## 11. [minor] The spec deviates from ARCH (D4 and F14) without listing the deviations in section 14. WDB_TEST_AFR_XFER_RECORD records variants with AFR off and under exec=both, while D4 says variants are recorded only under AFR with exec=owner. The F2 amendment (the non-owner runs Full when its variant is bad) contradicts D4's 'the other device gets the xfer variant'. Under exec=both, AFR_INIT prints xfer=on although nothing is recorded, and AFR_STATS gains fields, which differs from F14's 'statistics are those of Stage 2a'.

**Scenario.** A reviewer checks F14 by diffing exec=both logs against Stage 2a and finds the new fields. An operator reads xfer=on in an exec=both run and believes variants are active.

**Correction.** Print xfer=inactive (or off) whenever exec=both or AFR is off at init. Add the test knob, the F2 fallback and the appended-zero-fields question to the Objections section, with the reason for each, so the integrator can rule on F14.

## 12. [minor] Two claims about the interaction with D2 are wrong as written. Section 13.2 says the copy-in is ordered after A's xfer variant 'by the application's present semaphores'. Under D2 those semaphores are consumed at once by a wait-only submit, and the copy-in is submitted later by the present thread, so the ordering now depends on that wait-only submit (its dstStageMask and its queue). P3 also changes what A does to its swapchain image in B-owned frames: the xfer variant now writes it (blits, transfer clears, and the clear/store of an empty legacy render pass). The spec's D2 interface says 'nothing'.

**Scenario.** D2 puts the wait-only submit on a different queue from the copy-in, or uses a narrow stage mask. A's xfer-variant blit or render-pass store into swapchain image i can then race with the copy-in's write and the presented image is corrupted, which syncval on A would report.

**Correction.** In 13.2 under D2, require that the wait-only submit and the copy-in go to the same A queue, with the wait's dstStageMask = ALL_COMMANDS so that the semaphore wait covers the later copy-in in submission order (or that the copy-in itself waits on a layer semaphore the wait-only submit signals). Also record that A's swapchain image is written by the xfer variant in B-owned frames, and that this makes D2's 'present the image as it is' fallback valid usage: the image ends in PRESENT_SRC.

