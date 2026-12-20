#!/usr/bin/env bash
# AFR test bench on lavapipe (docs/AFR.md section 9): builds the layer + tools in the same arm64 Debian trixie container as
# scripts/test-mirror-lavapipe.sh (same image, same build directory) and runs the AFR smoke scenarios through the steps below.
#   scripts/test-afr-lavapipe.sh [--steps 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,40] [--only 5.1,6.1] [--rebuild-image] [--twin]
#
#   Step 1  build, unit tests (ctest), codegen/gen.py --check
#   Step 2  afr_clear / afr_draw / afr_inflight WITHOUT the layer, windowed (xvfb): they must pass, and their own readback
#           self-check proves the expected bytes (UNORM and, with --surface-format srgb, SRGB)
#   Step 3  the same under WDB_MODE=mirror (WDB_TEST_SAME_DEVICE=1, b_exec=full)
#   Step 4  WDB_MODE=afr WDB_AFR_EXEC=both: 4.1 the full mirror smoke list (+ windowed bda/present) must equal mirror (every
#           scenario passes, mirror engaged, AFR_INIT state=on, no MIRROR_LEAK); 4.2 the afr scenarios with WDB_AFR_VERIFY=1
#           (frames_b > 0, handovers > 0, verify_ok > 0, verify_mismatch=0, every handed-over frame equals AFR_EXPECT)
#   Step 5  WDB_AFR_EXEC=owner (AFR proper): 5.1 pattern ab, 5.2 pattern b (frames_a=0), 5.3 pattern a (frames_b=0,
#           handovers=0), 5.4 pattern ab with an SRGB swapchain, 5.5 pattern aab
#           Stage 2b P3 (the xfer variant; docs/stage2b/P3-xfer-variant.md 11.5): 5.1-5.5 also check the xfer counters (afr_draw's
#           barriers reach the non-owner, no bad / lost / full-fallback variant); 5.6 owner ab on the xfer scenarios (afr_mixed,
#           afr_layout, afr_layout_rp, afr_secondary: uploads and layouts recorded in one device's frames reach the other); 5.7 the
#           negative control (WDB_AFR_XFER=off: afr_mixed must fail); 5.8 the validation layer on A (a 2a baseline with
#           WDB_AFR_XFER=off, every afr scenario with patterns ab / b / a, then the layout oracle: WDB_AFR_XFER=off must give a layout
#           error naming T); 5.9 patterns b and aab; 5.10 vkcube under owner ab; 5.11 WDB_TEST_AFR_XFER_RECORD with a record-only B
#   Step 6  6.1 WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade during AFR: AFR turns off (AFR_OFF), B degrades, the scenario still
#           passes on A, b_calls_after_degrade=0, within 30 s; 6.2 the same on afr_mixed, 10 times; 6.3 (the stall lane, STALL.md)
#           afr_gpuload --token --poll-counter (B's frames heavy, A's light) under owner ab with WDB_B_LAG_MS=200: a B that trails A at every counter poll but reaches
#           every value is not degraded (no MIRROR_B_DEGRADED, AFR on to the end, most polls below the value just signalled); 6.4 its
#           negative control, WDB_TEST_B_LAG_PER_OBJECT=1 (9dde745's timer): B degrades with the game's line and the dump shows B moving
#   Step 7  Stage 2b, the deferred present (docs/stage2b/P1-present-thread.md 14.3): 7.1 depth 2, patterns ab / b (present
#           thread started and stopped records_left=0, no stale / overflow / watchdog trip, AFR_SWAPCHAIN depth and
#           min_images, deferred AFR_PRESENT lines in order); 7.2 WDB_TEST_AFR_PT_DELAY_MS=40 (present_blocked, two records
#           queued, acquire polling with afr_deep / afr_acquire); 7.3 exec=both + verify at depth 2; 7.4
#           WDB_TEST_AFR_MAX_IMAGES caps the depth to 1, then 0 (Stage 2a, no thread); 7.5 afr_recreate / afr_idle /
#           afr_acquire drain queued records at every drain point; 7.6 afr_late (late SUBOPTIMAL / OUT_OF_DATE); 7.7 vkcube +
#           HUD; 8.4 WDB_RECON=1 on top. Step 4.3: exec=both at the defaults is Stage 2a (no thread, depth 0)
#   Step 8  device B fails under the deferred present: 8.1 WDB_TEST_B_STALL=handover (stale records, AFR off), 8.2
#           WDB_TEST_B_STALL=after_present:4 with pattern a (only the B-submit watchdog can free the blocked submit:
#           b_submit_blocked, one trip), 8.3 8.1 under WDB_B_FAIL=lost
#   Step 9  9.1 window size: the afr scenarios ask for a 640x360 window under a bare Xvfb and the swapchain must be that size
#           (SMOKE_EXTENT match=1); 9.2 afr_fullsize (the handover measurement scenario, small size here: 320x180) with no layer,
#           9.3 under owner pattern b (every frame handed over), 9.4 under pattern ab: AFR_FULLSIZE line, extent and bytes per frame
#   Step 10 the Stage 2b transport (docs/stage2b/P2-transport.md 10.3 and P2-transport.port.md 6; the handover runs over it):
#           10.0 xfer_probe (opaque_fd and hostptr carry the bytes both ways, dmabuf cannot export on lavapipe, 0 validation
#           messages); 10.1 default: hostptr chosen by its self-test (both directions, both slots) and the handover on hostptr
#           (AFR_SWAPCHAIN transport=hostptr, xfer_channels / xfer_bytes counted, pixels equal AFR_EXPECT, exec=both verify);
#           10.2 WDB_AFR_TRANSPORT=memcpy, the Stage 2a byte-for-byte oracle; 10.3 the dmabuf rung's code with OPAQUE_FD handles
#           carrying the handover; 10.4 WDB_AFR_TRANSPORT=dmabuf is a ceiling (hostptr chosen); 10.5 WDB_TEST_XFER_FAIL demotes to
#           the next self-tested rung (the bench's channel, then the handover's own: memcpy, frames still right); 10.6 B stall
#           with the transport selected; 10.7 vkcube (API 1.0: memcpy, no_extensions); 10.8 mirror mode unchanged (no AFR_XFER,
#           internal_added as Stage 2a); 10.9 WDB_TEST_XFER_BENCH: every rung that passed plus memcpy, both formats, both
#           directions, a checked pattern
#   Step 12 the pacer on the present thread (P7 A6 7.1-7.4): 12.1 owner ab with WDB_TEST_PACE_FORCE=1 on every afr scenario
#           (releases == frames, frames in order, holds within the interval, some frame metered), 12.2 WDB_AFR_PACE=off (no
#           hold), 12.3 the B stall (no metered frame after AFR_OFF, final mode=off), 12.4 pattern aab (alternating=0, no metering)
#           12.5 WDB_AFR_TRUE_DONE=1 (docs/AFR.md 19.4: AFR_TDONE_INIT state=on, AFR_PACE td=1 with stamps of both devices; 12.2's
#           default run td=0 and no AFR_TDONE line), 12.6 WDB_AFR_SCREEN=1 on lavapipe (ruling 59, AFR.md 19.5: no present_wait, so
#           AFR_SCREEN_OFF ... fallback=release and AFR_SCREEN src=release with anim_n and both devices' latency counted;
#           WDB_AFR_PHASE_MODE=space reaches AFR_PACE_INIT)
#   Step 14 Stage 2b P5, the dependency recon (WDB_AFR_REPORT; docs/AFR.md "Dependency recon", docs/stage2b/P5-recon.md 8.3):
#           14.1 the full mirror smoke list with WDB_AFR_REPORT=1 and without: every scenario passes in both, AFR_DEP_INIT state=on
#           in the first only, no MIRROR_LEAK, and the final MIRROR_STATS a_submits b_submits b_submits_sync_only drops_total
#           shadow_gpu_writes b_calls_after_degrade equal (summed over the processes: F15); 14.2 dep_history under mirror: every
#           DEP_EXPECT key equals the layer's AFR_DEP of the same frame (tools/dep_expect_check.py), the AFR_DEP_TOP why=destroy
#           classes; 14.3 the same with a record-only B; 14.4 under afr exec=owner pattern ab (and the sum of cb_both equals
#           AFR_STATS cbs_both) and exec=both; 14.5 WDB_AFR_REPORT=2 (AFR_DEP_RES lines); 14.6 WDB_MODE=recon (one AFR_DEP_INIT
#           state=off reason=mode, nothing else); 14.7 WDB_AFR_REPORT=yes (one WARN, no AFR_DEP line); 14.8 log2summary on 14.2's log;
#           14.9 mt_record / secondary / mt_submit pass with the recon on (unresolved=0 dropped_ev=0); 14.10 afr_dep_accum,
#           afr_dep_pingpong, afr_dep_accum_rp: their inter-frame image is read every frame (e_read_img = its bytes) and ranks
#           class=persistent; afr_dep_mixed (no dependency) reports no observed image bytes and no persistent row
#   Step 15 Stage 2b P4, results from the device that did the work (docs/stage2b/P4-results.md 11.3, adapted to the afr_dep_*
#           scenarios; no WDB_TEST_MEM, so lavapipe's only memory type is readback class and every allocation is paired):
#           15.1 afr_dep_readback owner ab (the host reads every byte of the B frames' copies: pairs>0, rb_recs>0, every record
#           delivered or lost and none lost, rb_undelivered=0 at destroy, rb_flush_wait>0, no both_rb_*, render work split);
#           15.2 pattern ba with WDB_TEST_AFR_RB_LATE=1 (only mandatory points: rb_flush_present=0 rb_flush_poll=0); 15.3
#           WDB_TEST_MEM=noncoherent (invalidate / flush paths); 15.4 WDB_AFR_RESULTS=off (Stage 2a: no AFR_RESULTS, cbs_both>0);
#           15.5 exec=both + verify (no AFR_RESULTS, reason=exec_both); 15.6 afr_dep_occlusion owner ab (queries answered by B:
#           q_get_b>0 q_lost=0, probation only: cbs_both == both_query_probation <= 2 per pool); 15.7 afr_dep_occlusion_copy
#           (vkCmdCopyQueryPoolResults(WAIT) into readback memory on B, delivered); 15.8 afr_dep_timestamps (timestamps stay on both
#           devices, no covered pool); 15.9 WDB_AFR_TS=raw (the pool is covered); 15.10 a record ring of 1 with RB_LATE; 15.11
#           WDB_TEST_B_STALL=handover under degrade (bounded, records lost not leaked, b_calls_after_degrade=0); 15.12 with
#           WDB_AFR_REPORT=1: the recon's cb_both equals AFR_STATS cbs_both and its both_* groups equal AFR_RESULTS both_*
#   Step 16 Stage 2b P10 (DECISIONS addendum 2, ruling 27): CPU-written cached memory reaches B, NO WDB_TEST_MEM (lavapipe's only
#           host-visible type is HOST_CACHED, so every CPU upload is readback class and reaches B only through P10's copy at
#           submit): afr_cached_upload (a new colour every frame through a HOST_CACHED staging ring, odd frames through
#           vkCmdCopyBuffer) 16.1 mirror (b_exec=full; the scenario passes, MIRROR_MEM_TOTAL cached_ranges >= frames); 16.2
#           exec=both + verify; 16.3 exec=owner ab; 16.4 pattern b; 16.5 WDB_TEST_MEM=noncoherent (B flushed); 16.6 the xfer
#           scenarios afr_mixed and afr_secondary (secondaries) owner ab without the token; 16.7 negative control WDB_CACHED_SRC=off
#           (B frames stale, cached_ranges=0). Every run: MIRROR_MEM_INIT cached_src=1, cached_lost=0, B frames equal AFR_EXPECT
#           12.1 under machine load: WDB_BENCH_LOAD=<n> busy loops; a run that could take no service sample is a WARN
#   Step 17 the present lane, wave 2: 17.1 ruling 28 (a failed handover / a frame A skipped is shown in PRESENT_SRC_KHR: no
#           VUID-...-01430 under the validation layer, depth 0 and 2, xfer on and off); 17.2 ruling 29 (validation + sync
#           validation at depth 2 with only the documented exceptions of scripts/sanitize/vvl-exceptions.tsv, judged by
#           scripts/sanitize/vvl_check.py on the run's VK_LAYER_WDB_sync_trace trace: the list and the judge the sanitizer
#           bench's step 3 uses; docs/SANITIZE.md 4.1); 17.3 AFR_LAT with polled fences; 17.4 the frame-start gate at its
#           present site (opt-in); 17.5 ruling 28 on the deferred path; 17.6 / 17.7 the token site; 17.8 negative controls;
#           17.9 the gated run to its end, ultra / low / depth 3, WDB_GATE_LOOPS (3) times each: every run passes, the final
#           AFR_STATS carries drains_destroy. Every validation run of steps 17 and 18 is judged so.
#   Step 18 P9, the layer's own present queue (DECISIONS 22, 23; docs/AFR.md 12.8): lavapipe has one family with one queue, so
#           WDB_TEST_AFR_OWN_SAME_FAMILY=1 stands in (the application's own queue, shared): 18.1 the default (auto = app, nothing
#           requested), 18.2 =own without a second family (one WARN, app), 18.3 the stand-in on every afr scenario, ab and b
#           (every record on the own queue, A's work complete at the release: AFR_LAT post_b 0), 18.4 with the pacer holding,
#           18.5 the drain points, 18.6 validation at depth 2 (ruling 29's exceptions only)
#   Step 19 Stage 2b P6, dependency synchronisation (first cut, docs/AFR.md "Dependency synchronisation"): exec=owner pattern ab,
#           WDB_SMOKE_SELFCHECK=0 (the layer's AFR_FRAME pixels are the check), a profile giving every colour attachment the
#           scenario creates policy=transfer. 19.1 afr_dep_accum, afr_dep_pingpong, afr_dep_accum_rp with the profile: every
#           handed-over B frame equals AFR_EXPECT (one count of tolerance per channel, as scripts/afr-dep-baseline.sh), the image is
#           tracked and synchronised once per present (AFR_DEP_SYNC_TOTAL syncs = frames - 1 or frames, fails=0, no AFR_OFF);
#           19.2 the negative control: the same three without the profile have bad B frames (no AFR_DEP lines at all, F14);
#           19.3 afr_dep_mixed (no dependency) with the profile: nothing tracked, nothing copied (tracked=0 bytes=0)
#           Second cut (WDB_AFR_DEPSYNC): 19.4 afr_dep_static (rendered once) with the profile and WDB_AFR_DEPSYNC=written: B frames
#           correct, exactly one transfer (syncs=1), the other owner changes skipped (skip_current>0); 19.5 WDB_AFR_DEPSYNC=auto
#           and NO profile: afr_dep_accum, afr_dep_pingpong, afr_dep_accum_rp promote their history images (AFR_DEP_AUTO
#           state=promoted, AFR_DEP_AUTO_PROFILE at destroy) and every B frame is correct (a rendered candidate is synchronised
#           during its learning window, before the recon's class decides); the negative control with auto off is 19.2;
#           19.6 auto on afr_dep_mixed (no dependency): nothing promoted, nothing copied; 19.7 auto on afr_dep_static: one
#           promotion, one transfer. 19.5-19.7 run under the conservative rule, the default since ruling 44 (19.5: selected on a
#           seen read, sel_conservative=0; 19.6: no learning window opens, nothing copied). Since ruling 56 the default is the
#           exact rule (19.16-19.20), which falls back to the conservative rule wherever its proof does not hold: 19.5-19.14 and
#           20.4 check the default's rule name against auto_rule (exact) and are otherwise unchanged.
#           The conservative rule (DECISIONS ruling 41; afr_dep_bindless, WDB_SMOKE_BINDLESS=1: a ping-pong history sampled through
#           an update-after-bind descriptor array, a G-buffer cleared every frame, a static image): 19.8 auto with the old rule
#           forced (WDB_TEST_DEPSYNC_RULE=reads), the negative control: the recon declares itself blind (blind=1) yet the history
#           is not promoted and B frames are wrong; 19.9 auto: rule=conservative (AFR_DEP_INIT; blind reported by AFR_DEP_AUTO
#           state=blind), both histories and the static image promoted (first=untouched), the image copied to the swapchain
#           image dropped (first=overwrite), every B frame correct; 19.10 the G-buffer is never promoted (dropped after
#           its learning window, first=overwrite); 19.11 the static image is transferred once (its AFR_DEP_AUTO_PROFILE syncs=1);
#           19.12 measure only: WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto (the owner's real-game line): AFR_DEP_INIT
#           reason=mirror measure=1, both histories and the static image state=would_promote rule=conservative, not the
#           G-buffer, AFR_DEP_WOULD_SYNC at every owner change after the first promotion, no usage edit (no transfers).
#           Rulings 43 / 44 (afr_dep_sampled: DXVK-style, the history sampled through a one-descriptor set and nothing else; three
#           rotating back buffers copied to the swapchain image): 19.13 WDB_TEST_DEPSYNC_RULE=reads: nothing promoted, B frames
#           wrong; 19.14 the default: both histories promoted first=untouched, the 3 back buffers state=presented (not promoted,
#           presented_bytes_saved > 0), every B frame correct; 19.15 WDB_AFR_DEPSYNC_PRESENTED=sync: 5 promotions, B frames right
#           Ruling 56, the exact rule (WDB_TEST_DEPSYNC_RULE=exact, docs/AFR.md 17.9): 19.16 afr_gamelike a / b / c (128x72) with
#           --gl-rt-layout attachment and the audit (WDB_AFR_AUDIT=4): promoted 0 / 2 / 5, images per owner change after the
#           learning windows 0 / 1 / 4, B frames right, audit clean, the AFR_DEP_AUTO_PROFILE lines equal the promotions; the
#           conservative rule there promotes 2 / 4 / 7; 19.17 the same with the targets resting sampled (the default): exact
#           promotes 2 / 4 / 7 (proof=readable_layout); 19.18 afr_dep_rtkeep (vkd3d-shaped render target): with generic masks the
#           conservative rule promotes it, exact proves it (state=proved, no promotion), B frames right; 19.19 the negative control
#           (WDB_SMOKE_PRESERVE_AT=15): frame 15, a B frame, is stale once, the image is promoted first=proof_break, later B frames
#           are right; with WDB_AFR_AUDIT=5 the audit reports frame 15 stale_propagated for it; 19.20 afr_dep_pingpong,
#           afr_dep_accum, afr_dep_accum_rp, afr_dep_static, afr_dep_sampled, afr_dep_bindless under exact: the needed images promoted
#   Step 20 Stage 2b P6, the dependency audit (docs/AFR.md section 18): exec=owner pattern ab, WDB_AFR_AUDIT=4 (frames 4, 8, ...
#           run on both devices; candidate images compared between A and B). 20.1 afr_dep_accum, afr_dep_pingpong,
#           afr_dep_accum_rp without a profile: mismatches, an AFR_AUDIT_RES WARN class=stale_propagated naming the history
#           image and an AFR_PROFILE_SUGGEST policy=transfer for it; 20.2 the same three with step 19's profile: every audit ok
#           (mismatch=0, images compared); 20.3 no dependency: afr_layout_rp (a render target of its own) and afr_dep_mixed
#           report clean; no AFR_AUDIT_FAIL, no AFR_OFF anywhere. Ruling 41: 20.4 afr_dep_bindless under WDB_AFR_DEPSYNC=auto
#           (conservative rule) audits clean; 20.5 the same with WDB_TEST_DEPSYNC_RULE=reads: mismatches, an AFR_AUDIT_RES
#           class=stale_propagated naming a history image (the swapchain-sized signature); 20.6 the one known blind case
#           (afr_dep_bindless WDB_SMOKE_INPLACE=1: the history sampled, then fully overwritten in the same frame): the default
#           does not promote it, the audit mismatches and prints AFR_PROFILE_SUGGEST ... ord=0 policy=transfer for it
#   Step 22 afr_gamelike (tools/wdb_smoke/sc_afr_gamelike.cpp, docs/GAMELIKE.md) at 128x72: 22.1 no layer (self-check, history
#           on and off), 22.2 mirror, 22.3 exec=both + verify, 22.4 exec=owner ab without dependency synchronisation (B frames
#           must be WRONG: the history term), 22.5 the same with a WDB_AFR_PROFILE (B frames right)
#   Step 23 WDB_VSYNC (ruling 55; docs/AFR.md section 20), afr_clear windowed under the Khronos validation layer: 23.1 mirror, the
#           program asks for fifo, WDB_VSYNC=off: MIRROR_VSYNC requested=fifo used=immediate why=forced (mailbox /
#           unsupported_fallback_mailbox or unsupported_kept_app + WARN when the surface's supported= list says so); 23.2 mirror,
#           asks for immediate, WDB_VSYNC=on: used=fifo why=forced; 23.3 / 23.4 the same two under afr exec=owner ab (AFR_INIT
#           state=on, no AFR_OFF); every run: validation loaded and silent, the scenario passes, MIRROR_STATS vsync=<knob>
#           vsync_present_rewrites=0 (swapchain_maintenance1 is hidden in these modes, so no per-present switch reaches the
#           layer); 23.5 WDB_VSYNC unset: why=app used=requested supported=- (nothing queried); 23.6 WDB_VSYNC=maybe: one WARN,
#           app; 23.7 WDB_MODE=recon WDB_VSYNC=off: one MIRROR_VSYNC why=not_applied_recon, the program's mode untouched.
#           23.3 / 23.4 run at WDB_AFR_DEPTH=0 (as 5.8): at depth 2 validation reports MissingAcquireWait for the deferred present
#           whatever the knob; 23.8 runs that control (WDB_VSYNC unset, depth 2, three runs) and notes the count without failing
#   Step 24 ruling 57, the overlapped history copy (WDB_AFR_DEPSYNC_WAIT=gpu, docs/AFR.md 17.10): steps 19-22 again with the knob
#           (ids 24:19.1 ... 24:22.5, logs under lavapipe-logs-afr/overlap; every pixel, audit and selection check of those steps);
#           24.1 every transferring device ran wait=gpu and every sync was overlapped; 24.2 the selections and audit results equal
#           the cpu runs of steps 19-22 of the same invocation; 24.3 a late copy (WDB_TEST_DSYNC_HOLD_MS=30: the next frame's
#           submits are made before the copy-in can start and wait on the GPU; B frames right); 24.4 vkQueueWaitIdle / vkDeviceWaitIdle after every present (WDB_SMOKE_IDLE_EVERY=1);
#           24.5 teardown with a 300 ms copy in flight; 24.6 WDB_TEST_DSYNC_FAIL (AFR_DEP_FAIL, AFR off); 24.7 B stalls at the handover with
#           copies in flight, cpu and gpu (AFR off, MIRROR_B_DEGRADED, no hang in both); 24.8 the validation layer with
#           synchronisation validation, cpu and gpu at depths 2 and 0 (pixels hard; a message outside the exceptions is a WARN); 24.9
#           vkDestroyDevice with no idle call and a 300 ms copy in flight (WDB_SMOKE_EXIT_NO_IDLE=1), cpu and gpu: drained, returns; 24.10
#           WDB_TEST_DSYNC_RING=2|3|4 with a 10 ms hold (B frames right, ring= in the totals, back-pressure no higher than 2);
#           24.11 (review F1) WDB_LIVE=off mid-run at depth 2 with a 20 ms copy hold: B is put to rest only once no copy is in flight (no
#           AFR_DEP_FAIL, MIRROR_B_DEGRADED reason=live_off, step 21's checks); 24.12 (review F6) WDB_TEST_DSYNC_FAIL=throw:5: the
#           helper throws inside a job, the job is resolved (AFR_DEP_FAIL step=helper_exception, AFR off), no hang. 24.6 also checks
#           (review F4) that the helper's failure turned AFR off at a frame boundary (AFR_OFF_PENDING first, presents_stale=0)
#   Step 25 ruling 58, packed transfers (WDB_AFR_XFER_PACK=auto, docs/AFR.md section 21): steps 5, 7, 19, 20 and 22 again with
#           the knob (ids 25:5.1 ... 25:22.5, logs under lavapipe-logs-afr/pack; every pixel, verify, audit and selection check of
#           those steps, the handover's and every dependency image's bytes through the packed path); 25.1 every device that brought
#           B up passed the pack self-test (the GPU coder against the reference coder and the image, both directions, RGBA8 and
#           RGBA16F, every content kind) and packed transfers were made, no pipeline or self-test failure; 25.2 the selections and
#           audit results equal the off runs of steps 19-22 of the same invocation; 25.3 drop (step 1 only) on the handover
#           scenarios, pixels right; 25.4 packing under the overlapped copy (WDB_AFR_DEPSYNC_WAIT=gpu): the dependency scenarios'
#           B frames right; 25.5 the validation layer (synchronisation validation) on A with packing, handover and dependency
#           scenarios at depths 2 and 0 (pixels hard; a message outside the exceptions is a WARN, as 24.8); under --twin
#           also once with WDB_AFR_DEPSYNC_WAIT=gpu (ruling 67a: auto is cpu on the twin), judged with VX4 / VX5
#           (scripts/sanitize/vvl-exceptions-gpu-wait.tsv, AFR.md 17.10), listed in the note as gpu_twin_excepted=; 25.6
#           WDB_TEST_XFER_BENCH with packing: AFR_XFER_PACK_BENCH lines with check=ok for every variant; 25.7 the knob off
#           changes nothing: no AFR_XFER_PACK line in any run of the other steps; 25.8 wdb_smoke --content noise / gradient / scene
#           on afr_draw: without the layer the readback self-check proves the GPU draws what the CPU twin expects; owner ab with
#           packing: every B frame right
#   Step 26 ruling 60, GPU buffer writes on both devices (WDB_AFR_BUFWRITE, docs/AFR.md 5.4; REALAPPS.md R1): wdb_smoke afr_bufstate
#           (a dispatch advances a 16-byte device-local state buffer every frame, a draw shows it; no WDB_TEST_MEM; under --twin
#           WDBTWIN_DEVLOCAL=1 so the buffer is DEVICE_LOCAL only) owner ab: 26.1 the default: every B frame equals AFR_EXPECT,
#           AFR_INIT bufwrite=both, AFR_BOTH_REASON reason=buf_storage cmd=vkCmdDispatch and AFR_BUFW bufw_both >= frames - 2 (both
#           configurations), bufw_only = bufw_both and AFR_RESULTS both_buf_storage > 0 (--twin); 26.2 (--twin) WDB_AFR_BUFWRITE=owner, the negative control: stale B frames, bufw_both=0;
#           26.3 WDB_SMOKE_BUFSTATE_SPLIT=1 (the dispatch in its own command buffer): B frames right, the draws' command buffers
#           stay on the owner (cbs_owner_only >= frames - 2); 26.4 (--twin) the split form with the knob owner: stale; 26.5 exec=both
#           + verify (bufwrite=inactive); 26.6 WDB_AFR_BUFWRITE=maybe: one WARN, the default; 26.7 (--twin) REALAPPS U3: wdb_smoke
#           gpu_upload_state (a dispatch writes HOST_VISIBLE|HOST_COHERENT memory, the CPU reads it after each fence wait and writes a
#           word of its own) with no layer, under mirror and under owner ab: passes, MIRROR_SHADOW_GPU_READBACK and merges > 0, no
#           MIRROR_ASSERT shadow_gpu_write, and with WDB_TEST_MEM=no_gpu_readback (the negative control) the scenario fails; 26.8
#           WDB_AFR_AUDIT=4: AFR_AUDIT_STATS buffers_compared >= 1 (--twin) buf_mismatch=0 mismatch=0; with the knob owner (--twin)
#           buf_mismatch >= 1, mismatch >= 1 and an AFR_AUDIT_BUF ... size=16 ... result=differ; with WDB_SMOKE_BUFSTATE_NOSRC=1 (--twin,
#           the state buffer without TRANSFER_SRC) buffers_compared=0 and buf_no_src >= 1; 26.9 (--twin) WDB_AFR_REPORT=1:
#           AFR_BUFW_BUF rank=1 ... size=16 how=storage_* memory=device_local, AFR_DEP_TOTAL both_bufw > 0. Without --twin the
#           --twin-only checks are rows with the result SKIP (nothing checked), not PASS
#   Step 27 ruling 61, sparse resources (docs/DESIGN.md "D8 reversed"): wdb_smoke sparse (a sparse residency texture with only the
#           sampled blocks bound, a mip-tail or last-page opaque bind, an unbind and a rebind to another page at frames / 2, a sparse
#           buffer bound, filled, read back and unbound) in a window: every run MIRROR_SPARSE_DEVICE shown=1, no B degrade, and in
#           the final MIRROR_STATS sparse_binds_b = sparse_binds_a > 0, sparse_unbinds_b > 0, no refusal or failure; AFR_FRAME
#           owner=b against AFR_EXPECT. 27.1 exec=both + WDB_AFR_VERIFY=1 (verify_ok > 0, mismatch 0); 27.2 owner ab with the
#           application's readback (AFR_SELFCHECK bad=0: B's frames read back from B); 27.3 owner ab without the readback (frames
#           are B's alone: a_cbs_skipped > 0); 27.4 owner ab with WDB_AFR_DEPSYNC=auto WDB_AFR_AUDIT=4: sparse_excluded_transfer > 0,
#           no AFR_AUDIT_FAIL; 27.5 exec=both with the validation layer below WDB: no validation error; 27.6 WDB_SPARSE=hide: the
#           scenario skips, reason=knob_hide; 27.7 the negative control, WDB_TEST_SPARSE_B_SKIP=1 (B gets each call's semaphores but no
#           binds, as if binds were owner-only): the check of 27.3 finds wrong B frames.
#   Step 28 review F3 (round o) and the wrapper's reserved bits: 28.1 (--twin) wdb_smoke upload_storage_ro (a 24 MiB upload-class
#           buffer bound as a storage buffer through a pipeline that only reads it, the descriptor written before the pipeline exists,
#           constants from a second thread, five completion points per frame) with no layer, mirror, afr both + verify and owner ab:
#           passes, no MIRROR_SHADOW_GPU_READBACK, every MIRROR_GPU_WRITTEN line submits=0 merges=0 merged_bytes=0 (also at 1 MiB);
#           frame times reported; 28.2 (--twin) upload_partial (a dispatch writes 16 bytes in the middle of the 24 MiB buffer, read
#           back every frame, constants elsewhere copied by the GPU and checked) in the same four configurations: passes, merges >=
#           frames and 16-32 merged bytes per frame; 28.3 (--twin) the same with WDB_TEST_MEM=no_gpu_readback fails on the GPU's
#           words only; 28.4 afr_dep_mixed owner ab without WDB_TEST_MEM: the self-check passes (before the fix an image's format and
#           kResPresent shared Wrapped::reserved: a swapchain image read back as one byte per texel on the twin ICD)
#   Step 29 ruling 63, the learning run (WDB_AFR_LEARN=1, docs/AFR.md 17.14): afr_gamelike c with --gl-load load (the lighting
#           target and the history being written are drawn over without a clear, as Direct3D 12 and OpenGL engines do), 128x72.
#           29.1 exec=both + verify + learn, render targets resting sampled and in an attachment layout, groups of 8 and one at a
#           time, --gl-hist-extra 3 (and 0 for the profiles of 29.2-29.4): the baseline is exact, the search finishes, exactly the two history images are needed (policy=transfer, ords 2
#           and 3 of R8G8B8A8_UNORM 128x72), every other candidate policy=discard, no AFR_VERIFY ERROR (A's picture is shown);
#           29.2 owner ab (--gl-hist-extra 0) with the learned profile and WDB_AFR_AUDIT=5: every B frame equals AFR_EXPECT, the
#           audit clean, profile_left >= 1; 29.3 fewer bytes per synchronisation than the default selection; 29.4 the negative control: the
#           profile with history ord 2 turned to policy=discard: wrong B frames, AFR_DEP_PROFILE_PROMOTED ... ord=2 ...
#           audit=stale_propagated, right B frames after the next history reset; 29.5 no AFR_LEARN line in any other run, and WDB_AFR_LEARN=1 under
#           exec=owner warns and stays off
#           29.6 ruling 64: a noisy pair (WDB_TEST_LEARN_NOISE=300:6: 30 per cent of equal frames count as differing in 1-6 texels by
#           1), retries of 30 frames: the baseline is noisy, the images first judged uncertain are tried again (AFR_LEARN_RETRY,
#           control and spoiled trials) and settle as not needed, the answer is still exactly the two histories, uncertain=0; the
#           repair reaches every image with the transport's usage (AFR_LEARN state=repair); 29.7 WDB_AFR_PROFILE_UNCERTAIN: the
#           learned profile with history ord=2 marked evidence=uncertain: transfer (default) keeps it (B frames right), discard
#           leaves it out (AFR_DEP_IMAGE state=left_out ... evidence=uncertain, wrong B frames until the audit promotes it);
#           29.8 ruling 65: --gl-mips on (two images of 4 levels, the next frame reads the base level of one and the last level of
#           the other): the learning run finds the two histories and the two mip images needed, need_mips=0 and need_mips=3 exactly,
#           each followed by a plain policy=transfer line, and measurement D's tiles_changed_pct=100.0/100.0/100.0 for the four
#           needed images (each redrawn in full); 29.9 owner ab with that profile and WDB_AFR_AUDIT=5: every B frame right,
#           audit clean, AFR_DEP_IMAGE mip_mask=0x1 and 0x8, fewer bytes per synchronisation than the same profile without the
#           need_mips lines (each mip image copied whole) and than the default selection
#   Step 30 ruling 66, each card keeps its own history (WDB_AFR_HISTORY=own), afr_gamelike --gl-history single --gl-static on
#           (one history image updated in place, a scratch target, an image rendered once in frame 0), owner ab, 128x72, 100 frames:
#           30.1 own: AFR_DEP_OWN for the history and the scratch (copied one last time), no AFR_DEP_SYNC after that frame,
#           own_saved_syncs > 0; B frames: equal AFR_EXPECT before it, between AFR_EXPECT_OWN and AFR_EXPECT until the next reset of
#           the history, equal AFR_EXPECT_OWN after it (a two-frame-old history and nothing else), most of them different from
#           AFR_EXPECT; the static image is not kept own and its colour is in every B frame; 30.2 the same with WDB_AFR_AUDIT=5:
#           own_history > 0, mismatch=0, nothing promoted; 30.3 the default (sync) on the same scenario: every B frame equals
#           AFR_EXPECT, own_images=0; 30.4 own on the ping-pong history (--gl-history on): its two halves are each written by one
#           device only, so they stay synchronised and every B frame is right; 30.5 a profile line policy=own with the switch at sync:
#           only that image is own; a line with a policy this layer does not know is read as transfer (AFR_PROFILE_ERROR
#           reason=unknown_policy, AFR_DEP_IMAGE state=tracked policy=transfer); 30.6 a malformed WDB_AFR_HISTORY warns and is sync
#   Step 31 ruling 68.10, own history for ping-pong pairs (WDB_AFR_HISTORY=own_pairs), afr_gamelike --gl-history pairs --gl-static on
#           (the ping-pong history restarted over two frames): 31.1 AFR_DEP_OWNPAIR state=pair, both halves AFR_DEP_IMAGE state=own_pair,
#           no AFR_DEP_SYNC after that frame, AFR_DEP_OWNPAIR_TOTAL own_pairs=1 with same-card copies; B frames: equal AFR_EXPECT before,
#           between AFR_EXPECT_OWN and AFR_EXPECT until the next restart, equal AFR_EXPECT_OWN after (two interleaved accumulations);
#           31.2 the application's self-check of every frame with --gl-expect own: bad=0 and own frames; the negative controls
#           WDB_TEST_OWN_PAIR_FAULT=skip (no same-card copy) and =cross (the pair still copied across) must fail it; 31.3 under
#           WDB_AFR_AUDIT=5: own_history > 0, mismatch=0, nothing promoted; 31.4 sync and own on the same scenario: no pair, every
#           B frame equals AFR_EXPECT; 31.5 a profile with policy=own_pair on both halves pairs them with the switch at sync
#           (why=profile), policy=own on one half refuses the pair (why=profile); 31.6 pattern aabb: nothing pairs, B frames right
#   Step 32 ruling 67 as reviewed, the copy-in at the first touch (WDB_AFR_DEPSYNC_WAIT=gpu WDB_AFR_DEPSYNC_AT=touch, docs/AFR.md
#           17.18), afr_gamelike owner ab 128x72 with the ping-pong history: 32.1 --gl-split late --gl-hist-rest attachment under
#           touch: every B frame equals AFR_EXPECT and the copy-in lands at submit 1 of 3 (land_avg near 1, touch_tracked); 32.2 the
#           same under start (land 0, every B frame right); 32.3 --gl-split early under touch: lands at submit 0 (as start), B frames
#           right; 32.4 unsplit (one submit) under touch: lands at submit 0 (as start), B frames right; 32.5 (review R1) split late
#           with --gl-hist-extra 1 --gl-drop-extra 40 under touch: the depth history's memory is freed and the image destroyed after
#           fence waits only: destroy_drains above 32.1's, flush_after_destroy=0, B frames right, AFR stays on; 32.6 (ruling 68
#           package L) the same split under WDB_AFR_REPORT=1 with an upload on a second queue: AFR_DEP_SKEL (3 submits, stable),
#           AFR_DEP_JOBPOS (flush_at=1 touch_tracked, the history first used in submit 1), AFR_DEP_XQ, AFR_DEP_GPUPOS (clock=cpu),
#           AFR_DEP_FIRSTW, AFR_DEP_PAIR state=pair; none of them in 32.1-32.3 (no WDB_AFR_REPORT)
#   Step 40 pair mode, milestone 1 stage 1 (WDB_AFR_BACKEND=pair; dist/reports-2616904/twocard/pairmode/M1-NOTES.md): the layer above
#           one VkDevice of the pair driver, run on the pair mock (tests/pair_icd: lavapipe made to list VK_WDB_pair and
#           vkGetPairInfoWDB with two cards; it checks every tag against the program's own frame ids, WDB_SMOKE_PAIR_FRAMES=1).
#           40.1 entry and refusal: PAIR_INIT state=on reason=ok on the mock; refused (state=off, every tag A, the scenario passes)
#           with RADV_PAIR_TARGET set, one card, a lost card, no vkGetPairInfoWDB; plain lavapipe under pair: reason=no_ext,
#           passed through, no device B brought up; auto on plain lavapipe: the two-device mode; a malformed value: one WARN;
#           vulkaninfo through the layer shows neither VK_WDB_pair nor VK_EXT_shader_object (both listed without the layer);
#           40.2 afr_gpuload (patterns ab, b, aab) and afr_gamelike (ab) through pair mode: every submit and present tagged, the
#           tag the frame's owner, no WDBPAIR_FAIL, the scenario's own self-check passes; afr_gamelike --gl-split late --gl-batch one
#           under exec=both: one application batch split into [waits, both][owner][twin][both][owner][twin + signals] every frame; 40.3 an injected driver fallback is
#           fatal (PAIR_FATAL reason=fallback at that present, VK_ERROR_DEVICE_LOST to the program, nothing more for card B);
#           its negative control (the fallback hidden from vkGetPairInfoWDB: the next card-B batch loses the device); and
#           WDB_TEST_PAIR_OFF_AT (every later tag A); 40.4 the switch leaves the two-device mode alone: 5.1 again with
#           WDB_AFR_BACKEND=devices, and no PAIR_ line anywhere
#           Stage 2 (lean contents, ruling 76c item 2): every pair run has the mock's twin checks on (WDBPAIR_TWINS=1: its own model
#           of each command buffer's transfer-class operations; a batch for one card with such operations must be followed by the
#           other card's batch holding exactly them; buffer-writing work in both-card batches, side effects never) and the mock shows
#           the pair driver's memory classes (device-local / shared upload / shared readback). 40.5 the twin scene (afr_gamelike
#           --gl-tex on --gl-upload-every 2: the streamed texture sampled into the checked texels, uploads in card A's frames only)
#           and its variants (--gl-static, --gl-mips, --gl-events (PMR-15), --gl-threads 3, afr_layout_rp's legacy render passes,
#           afr_secondary's secondaries): every twin equal to its command buffer's operations; 40.6 the negative control
#           WDB_TEST_PAIR_NO_TWIN=1: the mock reports twin_missing on every frame; 40.7 DRY mode (WDB_PAIR_DRY=1): no batch and no
#           present for card B at all, the plan still counted (batches_b, twins); 40.8 ruling 60 / PMR-1 placement: --gl-bufw own
#           (both cards), ts (both, ts_both), conflict (owner, counted by reason); 40.9 PAIR_STATS once a second with the timing
#           columns, and WDB_PAIR_TIMING=0
#           (stage 3 changed 40.2's split shape: the default shadow plan gives [owner + acquire wait][twin][both][owner +][twin +][empty:
#           signals]; 41.6 keeps the stage-2 shape under WDB_PAIR_SHADOW=0)
#   Step 41 pair mode, milestone 1 stage 3 (ruling 76c item 3: shadow timelines, frame attribution on other queues, empty batches):
#           the mock's ordering model (vector clocks per queue and card) checks every run for cross_wait, lost_wait (against the
#           waits the program states), signal_place (PMR-18), fence_scope and early_wait. 41.1 afr_vkd3d (vkd3d's submit structure:
#           6 vkQueueSubmit2 a frame with transition batches and the serialising binary, an async compute thread on queue 1 anchored by
#           GPU waits, counter reads and processor waits, unanchored submits, the 2-batch blit submit, the frame-complete empty
#           submit) under ab and aab: no failure, shadow waits made, every binary consumed once, PAIR_XQ by rule (queue 0 by the
#           presenting thread; queue 1 gpu / cpu / counter edges and unanchored work on both cards, ahead=0); 41.2 negative
#           controls (WDB_TEST_PAIR_KEEP_WAITS=1: cross_wait; WDB_TEST_PAIR_DROP_WAITS=1: lost_wait; WDB_PAIR_SHADOW=0: cross_wait,
#           no lost_wait); 41.3 afr_gamelike --gl-upload-queue second (the presenting thread's upload on queue 1: rule 1) and
#           afr_gpuload --token --poll-counter;
#           41.4 afr_idle (vkQueueWaitIdle / vkDeviceWaitIdle), afr_recreate and afr_late (swapchain recreation does not crash);
#           41.5 DRY mode on afr_vkd3d (card B gets nothing, attribution still made); 41.6 WDB_PAIR_SHADOW=0 with
#           WDB_PAIR_SPLIT_WAIT=batch (the split's wait-only batch); 41.7 the lean plan (shadow off, the default since round 1b:
#           driver batches = application + twins, waitOtherCard on card B's batch); 41.8 WDB_PAIR_DRY=2 (the shadow rewrite active,
#           every batch on card A). Round 1b (rulings 81b-81f) also changed step 40: 40.2 Loading on both cards; 40.3 the stop
#           (WDB_TEST_PAIR_OFF_AT) and the exception knob are fatal unless DRY, and the instance-creation throw; 40.7 DRY=1 sends the
#           application's batches; 40.8 --gl-bufw readback / hvstore under WDB_PAIR_CONFLICT=both|owner
#           Round 3 (pair1, ruling 89d / spec 4): 40.11 WDB_PAIR_CONFLICT=owner_big / owner_small (a conflict placed by its size: the
#           mock counts dispatches / draws itself and checks the placement each mode implies; the control: owner_big against a mock
#           expecting owner_small fails side_both); 41.10 the driver's spec-4 forms (WDBPAIR_SPEC=4: tagged empty batches instead of
#           sinks, per-signal scopes instead of empty signal batches) on afr_vkd3d, DRY=2, afr_xqread and the second-queue upload,
#           each against WDB_PAIR_FORMS=old on the same mock (fewer batches, no sink); the spec-3 mock keeps the old forms (forms=old_spec)
#           Round 6 (pair1, M5-REVIEW F1-F4, F8, F9): 40.14 the fallback route after a fatal stop (pattern b: card B keeps the work; the
#           mock's per-card structure model reports as_stale when card A reads a structure it did not build; control
#           WDB_TEST_PAIR_OFF_TO_A=1); 40.15 the ray-tracing rule (WDB_PAIR_RT=1: conflict=all whatever was asked, no buffer writer on
#           one card, an event conflict stops pair mode; control WDB_TEST_PAIR_NO_RT_RULE=1); 40.16 a structure, scratch or
#           serialization in host-visible memory stops pair mode (accel_shared; control WDB_TEST_PAIR_NO_ACCEL_HV_RULE=1); 40.17
#           WDB_PAIR_DIAG_ASCMP (each card's compacted size, compared; WDBPAIR_ASQ_SKEW=1 the mock's control); 41.12 the per-card
#           waits planned around structure lists on both queues (afr_vkd3d WDB_SMOKE_ACCEL=1; control WDB_TEST_PAIR_DROP_WAITS=1)
#           Round 7 (stage 0 of SUBLIST-DESIGN.md; its "40.14" is 40.18 here, 40.14 being round 6's): 40.18 the per-command class model
#           (WDB_PAIR_SEGMODEL=1) against the mock's own (WDBPAIR_SEG=1: seg_bufw_owner, seg_side_both, seg_accel_owner,
#           seg_trace_unbuilt, seg_unclassed) on afr_split (+ query, + structures / ray query / trace), afr_gamelike, afr_vkd3d (+ structures)
#           and afr_accel; class changes a frame as afr_split makes them; the control WDB_TEST_PAIR_SEG_WRONGCLASS=1 fails each check;
#           WDB_PAIR_DIAG_SEGTIME=1 refused outside DRY and in DRY its total against WDB_PAIR_DIAG_GPUTIME's in the same run (0.9-1.1, the
#           design's; a WARNING below 0.9, a failure outside 0.7-1.1: lavapipe gave 0.81); the model's cost
#           (us_hooks, a warning above 1 us per classed command); PM-2's WDB_PAIR_XWAIT=1 (the mock's ordering model clean)
#           Round 8 (M8-XWAIT.md): 41.13 the mock without the driver's implicit B-after-A order (WDBPAIR_XSYNC=1: the xorder check on shared
#           objects): afr_xwait's six cases (same, xq, query, loading, bda, event) FAIL with WDB_PAIR_XWAIT off and pass with it on; xq lean
#           passes either way (merged waits); afr_gamelike (+ events) and afr_vkd3d, lean and shadow, clean with the knob on; the knob's cost
#           in driver batches a frame (PAIR_STATS drv_* over frames, on against off)
#           Round 9 (REVIEW10B R10B-L1): 41.14 the interlock: the spec-5 mock reports WDBPAIR_XSYNC=1 as the driver's switch; the knob unset
#           is forced on (PAIR_XWAIT_FORCED; afr_xwait "same" clean); an explicit WDB_PAIR_XWAIT=0 stops pair mode (reason=xsync_no_xwait,
#           nothing on card B); under DRY=1 the explicit 0 is kept and the forced knob sends nothing; a spec-4 mock reports nothing (the layer
#           reads RADV_PAIR_XSYNC instead)
#           Round 11 (REVIEW11 R11-F1 / F9, REVIEW10B L3 / L4): 41.15 also (11)-(14): afr_split WDB_SMOKE_SPLIT_QMIX=1 (a whole list resets the
#           slots a split list writes: kept whole, the mock's split_qmix clean), its control WDB_TEST_PAIR_NO_QPOOL_RULE=1 (split_qmix fails),
#           =late (PAIR_FATAL reason=query_mix route=a), =late under DRY=1 (counted qp_mix, no stop); the mock's own write list for the
#           scenes' shaders (refl_list, refl_disagree=0); 41.13 reports PAIR_XWAIT's l3_* / l4_* fields
#           Round 12 (M11-EXTENSIONS.md): 41.16 descriptor buffers (wdb_smoke afr_descbuf hv / dev, lavapipe's VK_EXT_descriptor_buffer):
#           hidden without WDB_PAIR_SHOW (the scene skips); refused while card B may execute (PAIR_KNOB, show_refused=); under DRY=1 / 2
#           shown, the scene's self-check right, the mock clean, PAIR_EXT db_* counted; on two cards on the mock (test-only
#           WDB_TEST_PAIR_SHOW_TWOCARD=1) clean, WDB_PAIR_CONFLICT=owner refused (all); the control WDB_TEST_PAIR_NO_DB_RULE=1 under owner
#           fails side_both (and nothing else); with WDB_PAIR_SPLIT=1 (spec-6 mock) clean; vulkaninfo lists VK_EXT_descriptor_buffer and
#           descriptorBuffer = true only with the knob under DRY; the default-shown list lavapipe offers is listed
#           Round 18 (M18-PRESENT-SCOPE.md): 41.19 WDB_PAIR_PRESENT_SCOPE=owner on the spec-4 mock with the shadow plan: afr_gamelike's present
#           semaphore signalled with the owner card's scope (the mock: present_owner > 0, released before the other card's share > 0, never a
#           present that misses its own card's work: present_early); knob off: none; a GPU consumer of a present semaphore on the second queue
#           (WDB_SMOKE_PSEM_RELAY) demoted and compensated (ps_consumer clean), its control WDB_TEST_PAIR_PS_NOCOMP fails ps_consumer, the
#           wrong-card control fails; DRY / lean: not active (a no-op), pattern b; the existing scenes with the knob clean.
#           Round 22 (M22-CHAIN-SCOPE.md): 41.22 WDB_PAIR_CHAIN_SCOPE=card on the spec-4 mock with the shadow plan: afr_vkd3d's serialising
#           binary (a queue's chain, as vkd3d) learned and signalled with card B's scope (mock cs_sigs = layer t_card > 0, its card-B
#           consumers' cross-card waits bin_cross_b below the knob-off run's), the mock clean; knob off: none; the wrong-card control fails
#           signal_place and keeps the cross-card waits; the every-binary control fails present_early (PAIR_CSCOPE present_bad > 0); DRY /
#           lean / with WDB_PAIR_PRESENT_SCOPE=owner: not active; pattern b; the existing scenes with the knob clean.
#           Round 14 (M14-GPUWAIT.md): 41.18 WDB_PAIR_GPUWAIT_B on afr_xwait query (the mock's GPU-side WAIT model: card A blocks on card
#           B's query write with the knob off, never with it on; moved lists allowed on card B), the stall model, other scenes, DRY, pattern b.
#           Round 13 (M9-SPLIT.md 13): 41.17 PAIR_SPLITTIME under DRY with GPUTIME (split / whole by reason, counts match PAIR_SUBLIST);
#           WDB_PAIR_QP_TS=1 on the class-aware mock (a split list whose only pool is a timestamp pool splits beside a whole list on it,
#           clean; the mixed list with an occlusion pool stays whole); the controls WDB_TEST_PAIR_QP_TS=any / half / occ fail split_qmix /
#           split_qmix / split_qocc; PAIR_INIT qp_ts= qp_test= qp_tl= qp_noprune=
#           Round 10 (M9-SPLIT.md, sub-list stage 1): 41.15 WDB_PAIR_SPLIT=1 on the spec-6 mock (WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1: the stage-0
#           checks on the classes handed over, seg_upload_owner, the owner checks, the real split world): afr_split (+ query; + structures,
#           not split by default, split with WDB_PAIR_SPLIT_RT=1), afr_gamelike, afr_vkd3d, afr_accel clean, pictures' self-checks right;
#           the control WDB_TEST_PAIR_SPLIT_WRONGCLASS=1 fails seg_bufw_owner; no split support / spec 5 / the driver's "not split" / DRY=1
#           / the knob off each send no owner (and the last three no class call where they must not)
#   Step 11 (--twin only) driver faults on B through the twin ICD during AFR (afr_inflight): 11.1 WDBTWIN_LOSE_AFTER=20 (B returns
#           VK_ERROR_DEVICE_LOST), 11.2 WDBTWIN_HANG_AFTER=20 (B's submits never execute); WDB_B_FAIL=degrade: MIRROR_B_DEGRADED, no
#           MIRROR_B_LOST, AFR_OFF, the scenario passes on A, b_calls_after_degrade=0, within 60 s
#           11.3 chaos exec (docs/CHAOS_EXEC.md 5.3): twin 1 as a different card (WDBTWIN_HETERO=1, WDB_TEST_CHAOS=1), exec=both,
#           WDB_AFR_VERIFY=1, afr_clear + afr_draw (--no-bda): AFR on, handovers, verify_mismatch=0, every AFR_VERIFY tol=2 exact=1
#           11.4 BDA address replay under afr on the twin's separate address spaces (WDBTWIN_ADDR=1, tests/twin_icd): wdb_smoke bda windowed with
#           WDB_SMOKE_BDA_PUSH_ONLY=1, WDB_AFR_EXEC=both and owner ab: the scenario passes (every frame's result verified), AFR on with
#           frames on B, MIRROR_TOPOLOGY replay=yes, final MIRROR_STATS b_exec=full bda_replay_paired>0 bda_replay_refused=0, twin 1
#           resolved>0 unresolved=0 (B executed with A's addresses, each one B's own)
#   Step 13 device B abandoned at vkDestroyDevice on purpose (WDB_TEST_B_ABANDON; WDB_ABANDON_LOOPS runs, default 8), owner ab
#           at depth 2: hold (B stalls for good at vkDestroyDevice, before the present thread drains) on afr_clear, afr_inflight
#           and afr_mixed, and WDB_TEST_B_STALL=handover with WDB_TEST_B_ABANDON=1: no crash, the scenario passes on A,
#           MIRROR_B_ABANDONED with pin_failed=0 and MIRROR_B_INSTANCE_KEPT, no MIRROR_LEAK, b_calls_after_degrade=0
#
# --twin (or WDB_BENCH_TWIN=1): every run uses the two-device software ICD (tests/twin_icd, VK_ICD_FILENAMES=<build>/twin_icd/
# wdb_twin_icd.json) instead of one lavapipe device: WDB_TEST_SAME_DEVICE and WDB_TEST_B_EXEC=full are left out (B is chosen by
# the two-card rule and executes because the topology is TwoCard), and every layer log that brought B up must show
# MIRROR_ICD selected=0:1 b_bdf=0000:02:00.0 match=ok, MIRROR_TOPOLOGY topology=TwoCard same_physical=0 and MIRROR_BUDGET
# same_device=0. Logs then land in <build>/lavapipe-logs-afr-twin/. Default steps under --twin: 1-9, 11-22 (step 10
# is same-device by design: the OPAQUE_FD test handle needs A and B to be one physical device).
#
#   Step 21 the WDB_LIVE switch (docs/MEAT3.md): 21.1 / 21.2 afr_draw / afr_deep under owner ab depth 2 with the WDB_CONFIG file
#           rewritten to WDB_LIVE=off mid-run (AFR_OFF reason=live_off mid-run, every frame presented, presents_deferred_b =
#           frames_b, live=off); 21.3 off then on (one LIVE_ON_RESTART_NEEDED, live=off_restart_needed); 21.4 WDB_MODE=off
#           (WDB_OFF, nothing else). WDB_LIVE_FRAMES (3000) frames per run. In 21.1-21.3 and 21.5-21.8 B is then put to rest:
#           MIRROR_B_DEGRADED reason=live_off ... waited_presents= after the AFR_OFF line, final b_state=degraded,
#           b_calls_after_degrade=0, b_submits frozen in every MIRROR_STATS line after the degrade. 21.5 / 21.6 afr_draw /
#           afr_deep at depth 0; 21.7 afr_dep_occlusion / 21.8 afr_dep_readback at depth 2 (results owed by B across the flip:
#           step 15's environment; the scenario's self-check passes, AFR_RESULTS q_get_b / rb_delivered > 0, q_lost=0 rb_lost=0
#           rb_undelivered=0).
# Assertions are read from wdb_smoke's stdout and the layer log (WDB_LOG_LEVEL=debug for AFR_FRAME):
#   AFR_INIT ... state=on; the final AFR_STATS (frames, frames_a/b, handovers, handover_fail=0, verify_mismatch=0); every
#   "AFR_FRAME frame=<f> owner=b ... px0=<hex> pxc=<hex> uniform=<0|1>" line equals the scenario's "AFR_EXPECT scenario=<n>
#   frame=<f> px0=<hex> pxc=<hex>" line (uniform=1 for afr_clear / afr_inflight, uniform=0 for afr_draw); no MIRROR_LEAK; the final
#   MIRROR_STATS has b_calls_after_degrade=0.
# ASSUMPTIONS (state them where they matter):
#   - The frame numbers correlate 1:1: AFR_EXPECT frame=<k> is the application's k-th present counted from 0 and AFR_FRAME
#     frame=<f> is the layer's present counter; for a scenario that presents exactly once per frame from frame 0 (these three do,
#     one swapchain, no extra presents) f == k.
#   - px0 / pxc are four texel bytes in memory order as 8 hex digits (AFR_EXPECT prints them that way). The layer may print the
#     same texel as a little-endian word; both spellings are accepted (byte-reversed).
#   - One swapchain, one image per present: handovers == frames_b.
# Docker rules as in the mirror script: always --rm, a hard timeout on every in-container command, a named container that is
# killed on timeout/interrupt, never left behind.
# Env: WDB_LAVAPIPE_PLATFORM (linux/arm64), WDB_LAVAPIPE_BASE (debian:trixie), WDB_LAVAPIPE_BUILD (build-lavapipe),
#      WDB_LAVAPIPE_TIMEOUT (total seconds, 3600), WDB_SMOKE_STEP_TIMEOUT (seconds per wdb_smoke run, 900),
#      WDB_LAVAPIPE_DOCKER_ARGS (extra `docker run` arguments), WDB_AFR_FRAMES (frames per afr scenario, 30),
#      WDB_ABANDON_LOOPS (step 13 runs, 8).
#      --only <ids>: run only these sub-checks of the selected steps.
# Logs land in <build>/lavapipe-logs-afr/ on the host (the mirror script's lavapipe-logs/ is left alone).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_LAVAPIPE_BUILD:-build-lavapipe}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-900}
afr_frames=${WDB_AFR_FRAMES:-30}
# Window size of every afr run (wdb_smoke --width / --height; its default is 1280x720). Step 7 changes it for afr_fullsize.
afr_w=640
afr_h=360

# Scenarios that must pass on lavapipe in a full (non-windowed) run, as in the mirror script.
must_pass="compute render_dynamic render_renderpass timeline binary_chain fences queries descriptors secondary mt_record mt_submit churn hostmem upload_readback"
all_count=16
afr_scenarios="afr_clear afr_draw afr_inflight"
# Stage 2b P3: the xfer-variant scenarios (UNORM only). Not in afr_scenarios: under Stage 2a (WDB_AFR_XFER=off) they fail by design.
afr_xfer_scenarios="afr_mixed afr_layout afr_layout_rp afr_secondary"

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps=""; only=""; twin=${WDB_BENCH_TWIN:-0}
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
      --only) shift; only=$1 ;;
      --twin) twin=1 ;;
    esac
    shift
  done
  [ "$twin" = 1 ] || twin=0
  if [ -z "$steps" ]; then if [ "$twin" -eq 1 ]; then steps="1,2,3,4,5,6,7,8,9,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32"; else steps="1,2,3,4,5,6,7,8,9,10,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,40,41"; fi; fi
  cd /src
  B=/src/$build_dir
  logs=$B/lavapipe-logs-afr
  [ "$twin" -eq 1 ] && logs=$B/lavapipe-logs-afr-twin
  smoke=$B/tools/wdb_smoke/wdb_smoke
  export HOME=/root
  failed=0
  declare -A step_result
  summary_files=()
  rows=()  # summary table rows: "<id>|<result>|<title>|<detail>"
  sub_ok=1; sub_note=""; sub_warn=0

  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; step_ok=0; sub_ok=0; }
  # Hard timeout on every in-container command (TERM, then KILL 10 s later).
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  # Clean environment for every run so a stray variable cannot change what is tested.
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1)
  [ "$twin" -eq 1 ] && cenv+=("VK_ICD_FILENAMES=$B/twin_icd/wdb_twin_icd.json")
  have_xvfb() { command -v xvfb-run >/dev/null 2>&1; }

  # sdev [ENV=VAL...]: the arguments, minus the same-device test knobs under --twin (WDB_TEST_SAME_DEVICE, WDB_TEST_B_EXEC=full:
  # a two-card B executes by itself). Result in the array `sdev_out`.
  sdev() {
    sdev_out=()
    local a
    for a in "$@"; do
      if [ "$twin" -eq 1 ]; then case $a in WDB_TEST_SAME_DEVICE=*|WDB_TEST_B_EXEC=full) continue ;; esac; fi
      sdev_out+=("$a")
    done
  }
  # twin_check <label> <layer log>: under --twin, a log that brought B up shows the two-card selection and topology.
  twin_sel="0:1"; twin_bdf="0000:02:00.0"
  twin_check() {
    [ "$twin" -eq 1 ] || return 0
    local label=$1 f=$2 icd
    icd=$(grep 'MIRROR_ICD path=' "$f" | head -1 || true)
    [ -n "$icd" ] || return 0
    case "$icd" in *"selected=$twin_sel b_bdf=$twin_bdf match=ok"*) ;; *) bad "$label: ${f##*/}: $(printf '%s' "$icd" | grep -oE 'MIRROR_ICD .*' | cut -c1-200), expected selected=$twin_sel b_bdf=$twin_bdf match=ok" ;; esac
    grep -q 'MIRROR_TOPOLOGY topology=TwoCard same_physical=0 ' "$f" || bad "$label: ${f##*/}: no MIRROR_TOPOLOGY topology=TwoCard same_physical=0"
    grep -qE 'MIRROR_BUDGET .* same_device=0( |$)' "$f" || bad "$label: ${f##*/}: no MIRROR_BUDGET same_device=0"
  }

  # assert_smoke <label> <stdout-file> <exit-code> [required scenarios...]
  assert_smoke() {
    local label=$1 out=$2 rc=$3; shift 3
    local want=("$@") s
    [ ${#want[@]} -gt 0 ] || want=($must_pass)
    [ "$rc" -eq 0 ] || bad "$label: wdb_smoke exited $rc"
    grep -q '^SMOKE_RESULT ' "$out" || bad "$label: no SMOKE_RESULT line"
    grep -E '^SMOKE_RESULT ' "$out" | grep -q ' fail=0 ' || bad "$label: $(grep -E '^SMOKE_RESULT ' "$out" | tail -1)"
    if grep -E '^SMOKE scenario=[a-z_]+ result=fail' "$out"; then bad "$label: scenario failure(s) above"; fi
    for s in "${want[@]}"; do
      grep -qE "^SMOKE scenario=$s result=pass " "$out" || bad "$label: scenario '$s' did not pass"
    done
    if [ ${#want[@]} -ge 10 ]; then
      local n; n=$(grep -cE '^SMOKE scenario=' "$out" || true)
      [ "$n" -eq "$all_count" ] || bad "$label: expected $all_count SMOKE lines, found $n"
    fi
    grep -E '^SMOKE scenario=[a-z_]+ result=skip' "$out" | sed 's/^/  skip: /' || true
  }

  # smoke_run <label> <required|all> [ENV=VAL...] -- [wdb_smoke args...]
  smoke_run() {
    local label=$1 mode=$2; shift 2
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local dir=$logs/$label; mkdir -p "$dir"
    local rc=0
    say "$label: wdb_smoke $*"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${envs[@]}" "$smoke" --out "$dir" --timeout 240 "$@" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|  device|VALIDATION|  (ERROR|WARN))' "$dir/stdout.txt" | cut -c1-400 || true
    summary_files+=("$dir/stdout.txt")
    if [ "$mode" = all ]; then assert_smoke "$label" "$dir/stdout.txt" "$rc"; else assert_smoke "$label" "$dir/stdout.txt" "$rc" $mode; fi
  }

  run_step() {
    local n=$1 title=$2 fn=$3
    case ",$steps," in *",$n,"*) ;; *) return 0 ;; esac
    say "STEP $n: $title"
    step_ok=1
    local row=${#rows[@]}
    rows+=("")  # the step's own row goes above its sub-checks
    "$fn" || step_ok=0
    if [ "$step_ok" -eq 1 ]; then step_result[$n]="PASS $title"; else step_result[$n]="FAIL $title"; failed=1; fi
    rows[$row]="$n|${step_result[$n]%% *}|$title|"
  }

  # run_sub <id> <title> <fn> [args...]: one row of the summary table inside a step. The function may set sub_note
  # (shown as the detail), sub_warn=1 (a non-fatal check: WARN instead of FAIL, the step is not failed) and sub_skip=1 (nothing
  # could be checked in this configuration: SKIP, not PASS; the step is not failed).
  run_sub() {
    local id=$1 title=$2; shift 2
    [ -n "${sub_prefix:-}" ] && id="$sub_prefix:$id" && title="[${sub_tag:-gpu}] $title"  # steps 24 / 25 run earlier steps again under their own ids
    if [ -n "$only" ]; then case ",$only," in *",$id,"*) ;; *) return 0 ;; esac; fi
    say "$id: $title"
    sub_ok=1; sub_note=""; sub_warn=0; sub_skip=0
    local saved_failed=$failed saved_step=$step_ok
    "$@" || sub_ok=0
    local res=PASS
    [ "$sub_skip" -eq 1 ] && [ "$sub_ok" -eq 1 ] && res=SKIP  # nothing was checked (the function set sub_skip=1 and returned)
    if [ "$sub_ok" -ne 1 ]; then
      if [ "$sub_warn" -eq 1 ]; then res=WARN; failed=$saved_failed; step_ok=$saved_step; else res=FAIL; failed=1; step_ok=0; fi
    fi
    rows+=("  $id|$res|$title|$sub_note")
  }

  # field <record line> <key>: the value of key=<value> in a log record ("" when absent).
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  # assert_mirror <label> <b_exec>: mirror really engaged in every process that wrote a layer log to $logs/<label>.
  assert_mirror() {
    local label=$1 want=$2 dir=$logs/$1 f last a b so nlog=0 active=0 cmd=0 sa=0 sb=0
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      nlog=$((nlog + 1))
      grep -q 'MIRROR_TOPOLOGY ' "$f" || bad "$label: no MIRROR_TOPOLOGY in ${f##*/}"
      twin_check "$label" "$f"
      if grep -q 'MIRROR_LEAK ' "$f"; then grep -h 'MIRROR_LEAK ' "$f" | cut -c1-200; bad "$label: MIRROR_LEAK in ${f##*/}"; fi
      # Stage 2b pacer (P7 step 7.5, F14): no AFR_PACE line outside afr exec=owner (the config dump names the knob: not a line).
      if grep -qE ' (INFO|DEBUG|WARN) AFR_(PACE|LAT|GATE)' "$f"; then bad "$label: AFR_PACE / AFR_LAT / AFR_GATE line(s) in ${f##*/} (mirror / exec=both / record-only must have no pacer)"; fi
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -n "$last" ] || { bad "$label: no MIRROR_STATS in ${f##*/}"; continue; }
      [ "$(field "$last" b_exec)" = "$want" ] || bad "$label: ${f##*/}: final MIRROR_STATS b_exec=$(field "$last" b_exec), expected $want"
      [ "$(field "$last" b_state)" = healthy ] || bad "$label: ${f##*/}: final MIRROR_STATS b_state=$(field "$last" b_state)"
      a=$(field "$last" a_submits); b=$(field "$last" b_submits); so=$(field "$last" b_submits_sync_only)
      a=${a:-0}; b=${b:-0}; so=${so:-0}
      sa=$((sa + a)); sb=$((sb + b))
      if [ "$a" -gt 0 ]; then
        active=$((active + 1))
        [ "$b" -gt 0 ] || bad "$label: ${f##*/}: a_submits=$a but b_submits=0 (B received nothing)"
      fi
      cmd=$((cmd + b - so))
    done
    [ "$nlog" -ge 1 ] || bad "$label: no layer logs (layer-*.log) in $dir"
    [ "$active" -ge 1 ] || bad "$label: no process submitted anything (a_submits=0 everywhere)"
    if [ "$want" = full ]; then [ "$cmd" -gt 0 ] || bad "$label: b_exec=full but no B submit carried command buffers"; fi
    sub_note="logs=$nlog a_submits=$sa b_submits=$sb b_cmd_submits=$cmd"
    echo "mirror $label: $sub_note"
  }

  build_all() {
    say "configure + build ($build_dir)"
    to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; return 1; }
    to 3000 cmake --build "$B" >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; tail -5 /tmp/build.log; bad "build failed"; return 1; }
    [ -x "$smoke" ] || { bad "$smoke was not built"; return 1; }
    if [ "$twin" -eq 1 ]; then [ -f "$B/twin_icd/wdb_twin_icd.json" ] || { bad "the twin ICD was not built"; return 1; }; fi
    echo "built $(basename "$smoke") and the layer"
  }

  install_manifest() {
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
  }


  # ---- AFR helpers -------------------------------------------------------------------------------------------
  # afr_run <label> <scenario> [ENV=VAL...]: one afr scenario in a window (xvfb, else the headless surface). The surface format
  # comes from $afr_surface (unorm | srgb). stdout / layer logs land in $logs/<label>/.
  afr_surface=unorm
  # Step 24 (ruling 57): extra environment for every afr_run (WDB_AFR_DEPSYNC_WAIT=gpu while steps 19-22 run again); empty otherwise.
  ov_env=()
  # Ruling 67a: WDB_AFR_DEPSYNC_WAIT=auto (the default) is gpu only on two devices both driven by RADV, so the twin (two lavapipe
  # devices) runs cpu by default again, as without --twin: no pin (8652f6c's pin is gone). Steps 24 and 32 name gpu
  # themselves; 25.5 runs the gpu form once under --twin with its two validation messages as a documented exception (AFR.md 17.10).
  afr_run() {
    local label=$1 scen=$2; shift 2
    local dir=$logs/$label; mkdir -p "$dir"
    local rc=0 runner=()
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    say "$label: wdb_smoke --windowed --scenario $scen --frames $afr_frames --width $afr_w --height $afr_h --surface-format $afr_surface (${runner[*]:-no xvfb: headless surface})"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "$@" ${ov_env[@]+"${ov_env[@]}"} "${runner[@]}" "$smoke" --out "$dir" --timeout 120 --windowed --scenario "$scen" \
      --frames "$afr_frames" --width "$afr_w" --height "$afr_h" --surface-format "$afr_surface" ${afr_smoke_extra[@]+"${afr_smoke_extra[@]}"} \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|  device|VALIDATION|  (ERROR|WARN)|AFR_FORMAT|AFR_FULLSIZE|afr_[a-z]+:)' "$dir/stdout.txt" | cut -c1-300 || true
    summary_files+=("$dir/stdout.txt")
    afr_rc=$rc
  }

  # afr_plain_run <label> <scenario> [ENV=VAL...]: afr_run + the scenario must pass (no layer, or mirror: no AFR assertions).
  afr_plain_run() {
    local label=$1 scen=$2; shift 2
    afr_run "$label" "$scen" "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    local n; n=$(grep -c "^AFR_EXPECT scenario=$scen " "$logs/$label/stdout.txt" || true)
    [ "$n" -eq "$afr_frames" ] || bad "$label: $n AFR_EXPECT lines, expected $afr_frames"
    grep -q "^$scen: self-check=" "$logs/$label/stdout.txt" || bad "$label: no self-check line"
    grep -q "^$scen: self-check=on" "$logs/$label/stdout.txt" || echo "NOTE: $label: the scenario's readback self-check was off ($(grep -h "^$scen: self-check=" "$logs/$label/stdout.txt"))"
  }

  # afr_px_check <layer log> <wdb_smoke stdout> <scenario> <draw 0|1>: compares every "AFR_FRAME ... owner=b" line with the scenario's
  # AFR_EXPECT line of the same frame number (px0 and pxc; either memory-order bytes or the byte-reversed little-endian word) and
  # checks uniform (1 for the clear scenarios, 0 for afr_draw). Prints the first mismatches, then "checked=<n> bad=<n>".
  afr_px_check() {
    awk -v scen="$3" -v draw="$4" '
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) {
        n = split(line, a, " ")
        for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2)
        return ""
      }
      function same(got, want) { got = norm(got); return got == want || got == rev(want) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT / && kv($0, "scenario") == scen) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        f = kv($0, "frame") + 0; checked++
        if (!(f in e0)) { bad++; if (shown++ < 5) print "  px mismatch: frame " f ": no AFR_EXPECT for this frame"; next }
        ok = 1
        if (!same(kv($0, "px0"), e0[f])) { ok = 0; why = "px0=" kv($0, "px0") " expected " e0[f] }
        else if (!same(kv($0, "pxc"), ec[f])) { ok = 0; why = "pxc=" kv($0, "pxc") " expected " ec[f] }
        else if (kv($0, "uniform") != (draw ? "0" : "1")) { ok = 0; why = "uniform=" kv($0, "uniform") " expected " (draw ? "0" : "1") }
        if (!ok) { bad++; if (shown++ < 5) print "  px mismatch: frame " f ": " why }
      }
      END { printf "checked=%d bad=%d\n", checked, bad }' "$2" "$1"
  }

  # afr_assert <label> <scenario> <kind> [verify]: the layer-log assertions of one afr run.
  #   kind: ab (alternating, owner exec), b (every frame B), a (every frame A), both (exec=both: alternating image), stall
  afr_assert() {
    local label=$1 scen=$2 kind=$3 verify=${4:-0} dir=$logs/$1 f init st ms n=0 nsc=0 draw=0
    { [ "$scen" = afr_draw ] || [ "$scen" = afr_fullsize ] || [ "$scen" = afr_gamelike ]; } && draw=1
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      init=$(grep 'AFR_INIT ' "$f" | head -1 || true)
      [ -n "$init" ] || continue  # a process that never created a device (the harness parent)
      n=$((n + 1))
      [ "$(field "$init" state)" = on ] || bad "$label: ${f##*/}: AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason), expected on"
      if grep -q 'MIRROR_LEAK ' "$f"; then grep -h 'MIRROR_LEAK ' "$f" | cut -c1-200; bad "$label: MIRROR_LEAK in ${f##*/}"; fi
      ms=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      case " $ms " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: ${f##*/}: final MIRROR_STATS lacks b_calls_after_degrade=0 ($(printf '%s' "$ms" | grep -oE 'b_calls_after_degrade=[^ ]*' || echo absent))" ;; esac
      afr_pace_check "$label" "$f" "$kind"
      twin_check "$label" "$f"
      # wdb_smoke's diagnostics child creates a device but no swapchain: its AFR_STATS has frames=0. The frame assertions
      # below are for the process that ran the scenario (the one with an AFR_SWAPCHAIN line).
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      nsc=$((nsc + 1))
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ -n "$st" ] || { bad "$label: no AFR_STATS in ${f##*/}"; continue; }
      local fr fa fb ho hf vm vo
      fr=$(field "$st" frames); fa=$(field "$st" frames_a); fb=$(field "$st" frames_b); ho=$(field "$st" handovers)
      hf=$(field "$st" handover_fail); vm=$(field "$st" verify_mismatch); vo=$(field "$st" verify_ok)
      fr=${fr:--1}; fa=${fa:--1}; fb=${fb:--1}; ho=${ho:--1}; hf=${hf:--1}; vm=${vm:--1}; vo=${vo:--1}
      echo "$label: AFR_STATS frames=$fr frames_a=$fa frames_b=$fb handovers=$ho handover_fail=$hf verify_ok=$vo verify_mismatch=$vm state=$(field "$st" state)"
      sub_note="$scen frames=$fr a=$fa b=$fb handovers=$ho"
      if [ "$kind" != stall ]; then
        [ "$hf" -eq 0 ] || bad "$label: handover_fail=$hf"
        [ "$vm" -eq 0 ] || bad "$label: verify_mismatch=$vm"
        [ "$fr" -eq "$afr_frames" ] || bad "$label: frames=$fr, the scenario presented $afr_frames"
        [ "$(field "$st" state)" = on ] || bad "$label: final AFR_STATS state=$(field "$st" state) off_reason=$(field "$st" off_reason)"
      fi
      case $kind in
        ab) [ "$fb" -gt 0 ] || bad "$label: frames_b=$fb"; [ "$fa" -gt 0 ] || bad "$label: frames_a=$fa"
            [ "$ho" -gt 0 ] || bad "$label: handovers=$ho"; [ "$ho" -eq "$fb" ] || bad "$label: handovers=$ho != frames_b=$fb (one swapchain)"
            [ $((fa - fb)) -le 1 ] && [ $((fb - fa)) -le 1 ] || bad "$label: frames_a=$fa frames_b=$fb are not alternating" ;;
        b)  [ "$fb" -gt 0 ] || bad "$label: frames_b=$fb"; [ "$ho" -gt 0 ] || bad "$label: handovers=$ho"
            [ "$fa" -eq 0 ] || bad "$label: frames_a=$fa, pattern b gives every frame to B" ;;
        a)  [ "$fb" -eq 0 ] || bad "$label: frames_b=$fb with pattern a"; [ "$ho" -eq 0 ] || bad "$label: handovers=$ho with pattern a"
            [ "$fa" -gt 0 ] || bad "$label: frames_a=$fa" ;;
        both) [ "$fb" -gt 0 ] || bad "$label: frames_b=$fb"; [ "$ho" -gt 0 ] || bad "$label: handovers=$ho"
            if [ "$verify" -eq 1 ]; then [ "$vo" -gt 0 ] || bad "$label: verify_ok=$vo with WDB_AFR_VERIFY=1"; fi ;;
        stall) grep -q 'AFR_OFF ' "$f" || bad "$label: no AFR_OFF line"
            [ "$(field "$st" state)" = off ] || bad "$label: final AFR_STATS state=$(field "$st" state), expected off" ;;
      esac
      # afr_draw's frame is render work (afr_clear's vkCmdClearColorImage is not: it runs on both devices, docs/AFR.md A6), so
      # under exec=owner with B frames, A must have left some command buffers to B.
      if [ "$draw" -eq 1 ] && { [ "$kind" = ab ] || [ "$kind" = b ]; }; then
        [ "$(field "$st" a_cbs_skipped)" -gt 0 ] || bad "$label: a_cbs_skipped=$(field "$st" a_cbs_skipped): no render work was routed to B alone"
      fi
      # Stage 2b P3: with exec=owner no variant is bad, lost, or replaced by the full recording; afr_draw's barriers reach the device
      # that does not render the frame (its xfer variant).
      if [ "$kind" != stall ] && [ "$kind" != both ]; then
        local k2 v2
        for k2 in xfer_bad cbs_xfer_full cbs_xfer_lost; do
          v2=$(field "$st" $k2); [ "$v2" = 0 ] || bad "$label: ${f##*/}: AFR_STATS $k2=${v2:-absent}, expected 0"
        done
        if [ "$draw" -eq 1 ]; then
          local ax bx; ax=$(field "$st" a_cbs_xfer); bx=$(field "$st" b_cbs_xfer); ax=${ax:-0}; bx=${bx:-0}
          case $kind in
            ab|aab) [ "$ax" -gt 0 ] && [ "$bx" -gt 0 ] || bad "$label: a_cbs_xfer=$ax b_cbs_xfer=$bx, both must be > 0" ;;
            b) [ "$ax" -gt 0 ] || bad "$label: a_cbs_xfer=$ax with pattern b" ;;
            a) [ "$bx" -gt 0 ] || bad "$label: b_cbs_xfer=$bx with pattern a" ;;
          esac
        fi
      fi
      # Pixel checks on every B-owned frame that was handed over.
      local res chk bd
      res=$(afr_px_check "$f" "$dir/stdout.txt" "$scen" "$draw")
      printf '%s\n' "$res" | grep -v '^checked=' || true
      chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); bd=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
      chk=${chk:-0}; bd=${bd:-0}
      echo "$label: AFR_FRAME owner=b lines checked=$chk bad=$bd"
      [ "$bd" -eq 0 ] || bad "$label: $bd AFR_FRAME line(s) differ from AFR_EXPECT"
      if [ "$kind" != stall ] && [ "$kind" != a ]; then [ "$chk" -gt 0 ] || bad "$label: no AFR_FRAME owner=b line (is WDB_LOG_LEVEL=debug in effect?)"; fi
      if [ "$kind" != stall ] && [ "$chk" -ne "$ho" ] && [ "$ho" -ge 0 ]; then bad "$label: $chk AFR_FRAME owner=b lines for $ho handovers"; fi
      sub_note="$sub_note px_checked=$chk"
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log with an AFR_INIT line in $dir"
    [ "$nsc" -eq 1 ] || bad "$label: $nsc layer logs with an AFR_SWAPCHAIN line in $dir, expected 1 (the scenario's process)"
  }

  # xfer_off_check <label> <layer log> <inactive|off>: Stage 2b P3 X7: no xfer variant was recorded or submitted (exec=both,
  # WDB_AFR_XFER=off): AFR_INIT xfer=<mode>, and every AFR_STATS line has xfer_live=0 xfer_cbs=0 a_cbs_xfer=0 b_cbs_xfer=0.
  xfer_off_check() {
    local label=$1 f=$2 mode=$3 init line k v
    init=$(grep 'AFR_INIT ' "$f" | head -1 || true)
    [ -z "$init" ] || [ "$(field "$init" xfer)" = "$mode" ] || bad "$label: ${f##*/}: AFR_INIT xfer=$(field "$init" xfer), expected $mode"
    while IFS= read -r line; do
      for k in xfer_live xfer_cbs a_cbs_xfer b_cbs_xfer; do
        v=$(field "$line" $k)
        [ "$v" = 0 ] || { bad "$label: ${f##*/}: AFR_STATS $k=${v:-absent}, expected 0"; break 2; }
      done
    done < <(grep 'AFR_STATS ' "$f" || true)
  }
  # afr_pace_check <label> <layer log> <kind>: the Stage 2b pacer lines (P7). exec=both: none (F14). exec=owner with AFR on at
  # creation: one AFR_PACE_INIT whose alternating flag matches the pattern (ab only), an AFR_PACE line after every AFR_STATS
  # line, and in the final one the w_* counters add up to releases; after a stall (AFR_OFF) the final line says mode=off.
  afr_pace_check() {
    local label=$1 f=$2 kind=$3 init last want_alt=0 sum=0 k v ns np
    if [ "$kind" = both ]; then
      if grep -qE ' (INFO|DEBUG|WARN) AFR_(PACE|LAT|GATE)' "$f"; then bad "$label: AFR_PACE / AFR_LAT / AFR_GATE line(s) under exec=both in ${f##*/} (F14)"; fi
      return 0
    fi
    init=$(grep 'AFR_PACE_INIT ' "$f" | head -1 || true)
    [ -n "$init" ] || { bad "$label: no AFR_PACE_INIT in ${f##*/}"; return 0; }
    [ "$(grep -c 'AFR_PACE_INIT ' "$f")" -eq 1 ] || bad "$label: more than one AFR_PACE_INIT in ${f##*/}"
    [ "$kind" = ab ] || [ "$kind" = stall ] && want_alt=1
    [ "$(field "$init" alternating)" = "$want_alt" ] || bad "$label: AFR_PACE_INIT alternating=$(field "$init" alternating), expected $want_alt"
    ns=$(grep -c 'AFR_STATS ' "$f" || true); np=$(grep -c 'AFR_PACE why=' "$f" || true)
    [ "$ns" -eq "$np" ] || bad "$label: ${f##*/}: $ns AFR_STATS lines but $np AFR_PACE lines"
    # P8 (DECISIONS 25): AFR_LAT and AFR_GATE next to every AFR_PACE line; the gate is off by default.
    np=$(grep -c 'AFR_LAT why=' "$f" || true); [ "$ns" -eq "$np" ] || bad "$label: ${f##*/}: $ns AFR_STATS lines but $np AFR_LAT lines"
    np=$(grep -c 'AFR_GATE why=' "$f" || true); [ "$ns" -eq "$np" ] || bad "$label: ${f##*/}: $ns AFR_STATS lines but $np AFR_GATE lines"
    if grep -qE 'AFR_GATE why=.* gated=[1-9]' "$f"; then bad "$label: ${f##*/}: AFR_GATE gated > 0 with the gate at its default (off)"; fi
    last=$(grep 'AFR_PACE why=' "$f" | tail -1 || true)
    [ -n "$last" ] || { bad "$label: no AFR_PACE line in ${f##*/}"; return 0; }
    for k in w_metered w_off w_pattern w_warmup w_late w_cpu_bound w_next_ready w_flush w_inline w_display_bound; do
      v=$(field "$last" "$k"); [ -n "$v" ] || { bad "$label: AFR_PACE lacks $k"; v=0; }
      sum=$((sum + v))
    done
    [ "$sum" -eq "$(field "$last" releases)" ] || bad "$label: AFR_PACE w_* add up to $sum, releases=$(field "$last" releases)"
    if [ "$kind" = stall ] && grep -q 'AFR_OFF ' "$f"; then
      [ "$(field "$last" mode)" = off ] || bad "$label: final AFR_PACE mode=$(field "$last" mode) after AFR_OFF, expected off"
    fi
  }

  # afr_case <label> <scenario> <kind> <verify 0|1> [ENV=VAL...]: run one afr scenario under WDB_MODE=afr and assert.
  sdev WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug
  afr_env=("${sdev_out[@]}")
  afr_case() {
    local label=$1 scen=$2 kind=$3 verify=$4; shift 4
    afr_run "$label" "$scen" "${afr_env[@]}" "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    afr_assert "$label" "$scen" "$kind" "$verify"
  }

  # afr_each <label prefix> <kind> <verify> [ENV=VAL...]: afr_case for each of the three scenarios (one process each, so one layer log each).
  afr_each() {
    local prefix=$1 kind=$2 verify=$3 s notes=""; shift 3
    for s in $afr_scenarios; do
      afr_case "$prefix-$s" "$s" "$kind" "$verify" "$@"
      notes="$notes $s:[$sub_note]"
    done
    sub_note=${notes# }
  }

  # ---- steps -------------------------------------------------------------------------------------------------
  step1() {
    run_sub 1.1 "build, ctest, gen.py --check" step1_body
  }
  step1_body() {
    to 600 ctest --test-dir "$B" --output-on-failure || bad "ctest failed"
    to 300 python3 codegen/gen.py --check || bad "codegen/gen.py --check: src/generated is stale"
    to 300 python3 tests/tools/test_codegen_afr.py || bad "codegen self-tests of the afr xfer decisions failed"
  }

  step2() {
    run_sub 2.1 "afr scenarios, no layer (UNORM)" plain_each plain
    run_sub 2.2 "afr scenarios, no layer (SRGB)" plain_each plain-srgb srgb
    run_sub 2.3 "xfer scenarios, no layer" plain_xfer plain
  }
  plain_xfer() {  # <label prefix>
    local s
    for s in $afr_xfer_scenarios; do afr_plain_run "$1-$s" "$s"; done
    sub_note="$afr_xfer_scenarios x $afr_frames frames"
  }
  plain_each() {  # <label prefix> [srgb]
    local s afr_surface=unorm; [ "${2:-}" = srgb ] && afr_surface=srgb
    for s in $afr_scenarios; do afr_plain_run "$1-$s" "$s"; done
    sub_note="$afr_scenarios x $afr_frames frames, $afr_surface"
  }

  step3() {
    run_sub 3.1 "afr scenarios under WDB_MODE=mirror" mirror_each mirror-afr
    run_sub 3.2 "afr scenarios under WDB_MODE=mirror (SRGB)" mirror_each mirror-afr-srgb srgb
    run_sub 3.3 "xfer scenarios under WDB_MODE=mirror" mirror_xfer mirror-xfer
  }
  mirror_xfer() {  # <label prefix>
    local s note=""
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1  # minus the same-device knobs under --twin
    for s in $afr_xfer_scenarios; do afr_plain_run "$1-$s" "$s" "${sdev_out[@]}"; done
    for s in $afr_xfer_scenarios; do assert_mirror "$1-$s" full; note="$note [$sub_note]"; done
    sub_note="$afr_xfer_scenarios x $afr_frames frames;$note"
  }
  mirror_each() {  # <label prefix> [srgb]
    local s afr_surface=unorm; [ "${2:-}" = srgb ] && afr_surface=srgb
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1
    for s in $afr_scenarios; do afr_plain_run "$1-$s" "$s" "${sdev_out[@]}"; done
    assert_mirror_dirs "$1" full
    sub_note="$afr_scenarios x $afr_frames frames, $afr_surface; $sub_note"
  }
  # assert_mirror_dirs <label prefix> <b_exec>: assert_mirror over each scenario's directory.
  assert_mirror_dirs() {
    local s note=""
    for s in $afr_scenarios; do assert_mirror "$1-$s" "$2"; note="$note [$sub_note]"; done
    sub_note=$note
  }

  step4() {
    run_sub 4.1 "afr exec=both: full mirror smoke list equals mirror" afr_both_all
    run_sub 4.2 "afr exec=both + WDB_AFR_VERIFY=1: afr scenarios" afr_both_verify
    run_sub 4.3 "afr exec=both, Stage 2b knobs at their defaults: Stage 2a" afr_both_default
  }
  # 4.3 (docs/stage2b/P1-present-thread.md section 13): exec=both with WDB_AFR_DEPTH unset runs no present thread, raises no
  # minImageCount and takes the Stage 2a present path; the deterministic MIRROR_STATS fields equal step 3's mirror runs.
  afr_both_default() {
    local s f m k a b note=""
    for s in $afr_scenarios; do
      afr_case "afr-both-def-$s" "$s" both 0 WDB_AFR_EXEC=both
      pt_assert "afr-both-def-$s" 0 0
      grep -q 'AFR_SWAPCHAIN .*depth=0 depth_reason=knob' "$logs/afr-both-def-$s"/layer-*.log || bad "4.3: $s: no AFR_SWAPCHAIN depth=0 depth_reason=knob"
      [ "$(stat_of "afr-both-def-$s" presents_stage2a)" = "$afr_frames" ] || bad "4.3: $s: presents_stage2a=$(stat_of "afr-both-def-$s" presents_stage2a)"
      f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/afr-both-def-$s"/layer-*.log | head -1)
      m=$(grep -l 'MIRROR_STATS .*a_submits=[1-9]' "$logs/mirror-afr-$s"/layer-*.log 2>/dev/null | head -1)
      if [ -n "$m" ]; then
        for k in a_submits b_cmdbufs_dropped b_waits_elided; do
          a=$(field "$(grep 'MIRROR_STATS ' "$f" | tail -1)" $k); b=$(field "$(grep 'MIRROR_STATS ' "$m" | tail -1)" $k)
          [ "$a" = "$b" ] || bad "4.3: $s: MIRROR_STATS $k=$a under exec=both, $b under mirror"
        done
        # Stage 2a as built: a handed-over frame's copy-out consumes the present's semaphores on B, so its present makes no
        # consume submit (b_consumes, b_submits and b_submits_sync_only are lower by one per handover than in mirror mode).
        a=$(field "$(grep 'MIRROR_STATS ' "$f" | tail -1)" b_consumes); b=$(field "$(grep 'MIRROR_STATS ' "$m" | tail -1)" b_consumes)
        k=$(stat_of "afr-both-def-$s" handovers)
        [ $((a + k)) -eq "$b" ] || bad "4.3: $s: b_consumes=$a + handovers=$k under exec=both, b_consumes=$b under mirror"
      else
        note="$note (no step-3 log to compare $s)"
      fi
    done
    sub_note="pt=off depth=0 stage2a=$afr_frames$note"
  }
  afr_both_all() {
    # The environment of the mirror bench's 5.1 (b_exec=full, no WDB_TEST_MEM): exec=both must equal it. WDB_TEST_MEM=shadow_cached
    # on its own fails every scenario in plain mirror mode too.
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1
    local benv=("${sdev_out[@]}")
    smoke_run afr-both-all all "${benv[@]}" --
    assert_mirror afr-both-all full
    # Ruling 33: threads ended inside layer calls (as Wine ends them at exit) in afr mode; the process must exit cleanly.
    smoke_run afr-both-thread-exit thread_exit "${benv[@]}" -- --scenario thread_exit
    local note=$sub_note f n=0
    for f in "$logs"/afr-both-all/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      n=$((n + 1))
      grep -q 'AFR_INIT .*state=on' "$f" || bad "afr-both-all: no AFR_INIT state=on in ${f##*/}"
      xfer_off_check afr-both-all "$f" inactive
    done
    [ "$n" -ge 1 ] || bad "afr-both-all: no mirror layer log"
    windowed_run afr-both-windowed "${benv[@]}"
    assert_mirror afr-both-windowed full
    sub_note="$note; windowed: $sub_note"
  }
  # windowed_run <label> [ENV=VAL...]: bda + present in a window (as the mirror script).
  windowed_run() {
    local label=$1; shift
    local dir=$logs/$label; mkdir -p "$dir"
    local rc=0 runner=()
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    say "$label: wdb_smoke --windowed --scenario bda,present (${runner[*]:-no xvfb: headless surface})"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "$@" "${runner[@]}" "$smoke" --out "$dir" --timeout 240 --windowed --scenario bda,present --frames 30 \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|  device|VALIDATION|  (ERROR|WARN)|swapchain|bda:|present:)' "$dir/stdout.txt" | cut -c1-400 || true
    summary_files+=("$dir/stdout.txt")
    assert_smoke "$label" "$dir/stdout.txt" "$rc" bda present
  }
  afr_both_verify() {
    afr_each afr-both-verify both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1
    local s f
    for s in $afr_scenarios; do
      for f in "$logs/afr-both-verify-$s"/layer-*.log; do if [ -f "$f" ]; then xfer_off_check "afr-both-verify-$s" "$f" inactive; fi; done
    done
  }

  # extent_assert <label> <scenario>: the swapchain is the size that was asked for ($afr_w x $afr_h), reported in SMOKE_EXTENT and
  # AFR_FORMAT; with a window (xvfb) the window itself is that size too.
  extent_assert() {
    local label=$1 scen=$2 out=$logs/$1/stdout.txt ln
    ln=$(grep "^SMOKE_EXTENT scenario=$scen " "$out" | head -1 || true)
    [ -n "$ln" ] || { bad "$label: no SMOKE_EXTENT line"; return 0; }
    echo "$ln" | cut -c1-240
    case " $ln " in *" match=1 "*) ;; *) bad "$label: swapchain extent differs from the request: $ln" ;; esac
    case " $ln " in *" surface=${afr_w}x${afr_h} "*) ;; *) bad "$label: surface is not ${afr_w}x${afr_h}: $ln" ;; esac
    if have_xvfb; then
      case " $ln " in *" surface_kind=xcb "*" window=${afr_w}x${afr_h} "*) ;; *) bad "$label: expected an xcb window of ${afr_w}x${afr_h}: $ln" ;; esac
    fi
    grep -q "^AFR_FORMAT scenario=$scen .* extent=${afr_w}x${afr_h} " "$out" || bad "$label: AFR_FORMAT extent is not ${afr_w}x${afr_h}"
  }
  # fullsize_assert <label>: the AFR_FULLSIZE line of afr_fullsize (extent, bytes per frame, frames).
  fullsize_assert() {
    local label=$1 ln want
    ln=$(grep '^AFR_FULLSIZE ' "$logs/$label/stdout.txt" | head -1 || true)
    [ -n "$ln" ] || { bad "$label: no AFR_FULLSIZE line"; return 0; }
    echo "$ln"
    want="extent=${afr_w}x${afr_h} bytes_per_frame=$((afr_w * afr_h * 4)) frames=$afr_frames"
    [ "$ln" = "AFR_FULLSIZE $want" ] || bad "$label: AFR_FULLSIZE line is '$ln', expected 'AFR_FULLSIZE $want'"
  }
  step9() {
    run_sub 9.1 "window size is what was asked for (xvfb, no layer)" size_check
    run_sub 9.2 "afr_fullsize, no layer" fullsize_plain
    run_sub 9.3 "afr_fullsize, owner pattern b" fullsize_layer b WDB_AFR_PATTERN=b
    run_sub 9.4 "afr_fullsize, owner pattern ab" fullsize_layer ab WDB_AFR_PATTERN=ab
  }
  size_check() {
    local s
    for s in afr_clear afr_draw; do afr_plain_run "size-$s" "$s"; extent_assert "size-$s" "$s"; done
    # a second, different size: 480x270 must be honoured too (a fixed 640x360 would pass the first check by luck)
    local afr_w=480 afr_h=270
    afr_plain_run size-480-afr_draw afr_draw; extent_assert size-480-afr_draw afr_draw
    sub_note="windows $afr_w x $afr_h and 640x360, swapchain extents match"
  }
  fullsize_plain() {
    local afr_w=320 afr_h=180
    afr_plain_run fullsize-plain afr_fullsize
    extent_assert fullsize-plain afr_fullsize; fullsize_assert fullsize-plain
    sub_note="afr_fullsize ${afr_w}x${afr_h} x $afr_frames frames, self-check ok"
  }
  fullsize_layer() {  # <kind> [ENV=VAL...]
    local kind=$1; shift
    local afr_w=320 afr_h=180
    afr_case "fullsize-$kind" afr_fullsize "$kind" 0 WDB_AFR_EXEC=owner "$@"
    extent_assert "fullsize-$kind" afr_fullsize; fullsize_assert "fullsize-$kind"
  }

  step5() {
    run_sub 5.1 "afr owner, pattern ab" afr_each afr-ab ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    run_sub 5.2 "afr owner, pattern b" afr_each afr-b b 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b
    run_sub 5.3 "afr owner, pattern a" afr_each afr-a a 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=a
    run_sub 5.4 "afr owner, pattern ab, SRGB swapchain" afr_srgb
    run_sub 5.5 "afr owner, pattern aab" afr_aab
    run_sub 5.6 "xfer scenarios, owner ab" xfer_each xfer-ab ab
    run_sub 5.7 "negative control: WDB_AFR_XFER=off, afr_mixed must fail" xfer_negative
    run_sub 5.8 "validation layer on A: 2a baseline, xfer scenarios, the layout oracle" xfer_vvl
    run_sub 5.9 "xfer scenarios, owner b and aab" xfer_patterns
    run_sub 5.10 "vkcube under owner ab" xfer_vkcube
    run_sub 5.11 "WDB_TEST_AFR_XFER_RECORD with a record-only B" xfer_record
  }

  # ---- Stage 2b P3: the xfer variant ---------------------------------------------------------------------------------
  # The xfer scenarios upload from the CPU and read back: B must receive the CPU's writes (shadow_cached) and the readback's
  # invalidate must bring A's GPU write into the shadow (noncoherent), addendum 1.
  xfer_env=("${afr_env[@]}" WDB_TEST_MEM=shadow_cached,noncoherent WDB_AFR_EXEC=owner)
  # xfer_assert <label> <scenario> <kind: ab|b|aab>: the variant counters of the scenario's process, and no AFR_XFER_FAIL anywhere.
  xfer_assert() {
    local label=$1 scen=$2 kind=$3 dir=$logs/$1 f st k v ax bx live
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      if grep -q 'AFR_XFER_FAIL ' "$f"; then grep -h 'AFR_XFER_FAIL ' "$f" | head -3 | cut -c1-200; bad "$label: AFR_XFER_FAIL in ${f##*/}"; fi
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" xfer)" = on ] || bad "$label: AFR_STATS xfer=$(field "$st" xfer), expected on"
      for k in xfer_cbs xfer_cmds; do v=$(field "$st" $k); [ "${v:-0}" -gt 0 ] || bad "$label: $k=${v:-absent}, expected > 0"; done
      for k in xfer_bad xfer_partial cbs_xfer_full cbs_xfer_lost cbs_xfer_partial; do v=$(field "$st" $k); [ "$v" = 0 ] || bad "$label: $k=${v:-absent}, expected 0"; done
      ax=$(field "$st" a_cbs_xfer); bx=$(field "$st" b_cbs_xfer); ax=${ax:-0}; bx=${bx:-0}
      case $kind in
        ab|aab) [ "$ax" -gt 0 ] && [ "$bx" -gt 0 ] || bad "$label: a_cbs_xfer=$ax b_cbs_xfer=$bx, both must be > 0" ;;
        b) [ "$ax" -gt 0 ] || bad "$label: a_cbs_xfer=$ax with pattern b"; [ "$bx" -eq 0 ] || bad "$label: b_cbs_xfer=$bx with pattern b (B renders every frame)" ;;
      esac
      # the scenarios free their command buffers every frame: nothing is left at the final AFR_STATS (after the pools went)
      live=$(field "$st" xfer_live); [ "${live:-x}" = 0 ] || bad "$label: final xfer_live=${live:-absent}, expected 0"
      grep -qE 'AFR_XFER_CB .* a=ready:[0-9]+ b=ready:[0-9]+ afr=0x(9|b|d|f)\b' "$f" || bad "$label: no AFR_XFER_CB line with a=ready b=ready for a mixed command buffer"
      sub_note="$sub_note a_cbs_xfer=$ax b_cbs_xfer=$bx xfer_cmds=$(field "$st" xfer_cmds)"
    done
  }
  # xfer_case <label> <scenario> <kind> [ENV=VAL...]
  xfer_case() {
    local label=$1 scen=$2 kind=$3; shift 3
    afr_run "$label" "$scen" "${xfer_env[@]}" WDB_AFR_PATTERN="$kind" "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    afr_assert "$label" "$scen" "$kind" 0
    xfer_assert "$label" "$scen" "$kind"
  }
  xfer_each() {  # <label prefix> <pattern> [scenarios...]
    local prefix=$1 kind=$2 s notes=""; shift 2
    local list=("$@"); [ ${#list[@]} -gt 0 ] || list=($afr_xfer_scenarios)
    for s in "${list[@]}"; do
      xfer_case "$prefix-$s" "$s" "$kind"
      notes="$notes $s:[$sub_note]"
    done
    sub_note=${notes# }
  }
  xfer_patterns() {  # 5.9
    local n1 n2
    xfer_each xfer-b b afr_mixed afr_layout; n1=$sub_note
    xfer_each xfer-aab aab afr_mixed afr_layout; n2=$sub_note
    sub_note="b: $n1; aab: $n2"
  }
  # 5.7: Stage 2a behaviour (no variant) must break afr_mixed: B's frames miss A's uploads and A's readback misses B's.
  xfer_negative() {
    local label=xfer-off-afr_mixed dir=$logs/xfer-off-afr_mixed f res
    afr_run "$label" afr_mixed "${xfer_env[@]}" WDB_AFR_PATTERN=ab WDB_AFR_XFER=off
    for f in "$dir"/layer-*.log; do if [ -f "$f" ]; then xfer_off_check "$label" "$f" off; fi; done
    local failed_self=0 px_bad=0
    [ "$afr_rc" -ne 0 ] && grep -qE '^afr_mixed: frame [0-9]+ readback of T' "$dir/stdout.txt" && failed_self=1
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] && grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      res=$(afr_px_check "$f" "$dir/stdout.txt" afr_mixed 0)
      px_bad=$(printf '%s
' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    done
    px_bad=${px_bad:-0}
    if [ "$failed_self" -eq 0 ] && [ "$px_bad" -eq 0 ]; then bad "$label: afr_mixed passed with WDB_AFR_XFER=off: the xfer steps prove nothing"; fi
    sub_note="expected failure seen: rc=$afr_rc self_check_failed=$failed_self px_bad=$px_bad"
  }
  # 5.8: Khronos validation sits below WDB on A (loader order WDB -> device_select -> validation), so it validates A's real command
  # buffers, the xfer variants included, and tracks image layouts across submits.
  xfer_vvl() {
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      bad "vulkan-validationlayers is not installed in the image (5.8 needs it)"; return 0
    fi
    # WDB_AFR_DEPTH=0: this step validates the xfer variant against the Stage 2a present, as the P3 lane built it. Since the
    # merge exec=owner defaults to depth 2, and below the layer the validation layer then sees the real present on the
    # present thread after the application's next acquire with the same semaphore; it reports MissingAcquireWait and
    # WRITE_AFTER_PRESENT there (integration round 1: under investigation, not counted against the xfer variant).
    local venv=(VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT WDB_AFR_DEPTH=0)
    local s p note=""
    # a) the Stage 2a baseline: owner ab, no variants, the 2a scenarios
    for s in $afr_scenarios; do
      afr_run "vvl-2a-$s" "$s" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_XFER=off "${venv[@]}"
      assert_smoke "vvl-2a-$s" "$logs/vvl-2a-$s/stdout.txt" "$afr_rc" "$s"
      vvl_check "vvl-2a-$s"
    done
    note="2a baseline ok;"
    # b) every afr scenario with the variants, patterns ab, b (A only ever runs variants of render work) and a (B only)
    for p in ab b a; do
      for s in $afr_scenarios $afr_xfer_scenarios; do
        afr_run "vvl-$p-$s" "$s" "${xfer_env[@]}" WDB_AFR_PATTERN=$p "${venv[@]}"
        assert_smoke "vvl-$p-$s" "$logs/vvl-$p-$s/stdout.txt" "$afr_rc" "$s"
        vvl_check "vvl-$p-$s"
      done
    done
    note="$note 7 scenarios x ab/b/a checked;"
    # c) the layout oracle: without variants A skips B's frames' barriers and render passes, and validation must say so, about T
    for s in afr_layout afr_layout_rp; do
      local dir=$logs/vvl-off-$s
      # WDB_AFR_DEPSYNC=off (ruling 54: auto is the default and would copy T to the reader, hiding the missing xfer variant)
      afr_run "vvl-off-$s" "$s" "${xfer_env[@]}" WDB_AFR_PATTERN=ab WDB_AFR_XFER=off WDB_AFR_DEPSYNC=off "${venv[@]}"
      grep -q '^DIAG vvl_loaded=1' "$dir/stdout.txt" || bad "vvl-off-$s: the validation layer is not loaded"
      grep -E '^  ERROR ' "$dir/stdout.txt" | grep 'xfer_T' | grep -qi 'layout' || { grep -E '^  ERROR' "$dir/stdout.txt" | head -3 | cut -c1-300; bad "vvl-off-$s: no image-layout error naming xfer_T (the oracle did not fire)"; }
      if grep -E '^  ERROR .*xfer_swapchain' "$dir/stdout.txt" | head -2 | cut -c1-300 | grep -q .; then bad "vvl-off-$s: a validation error about a swapchain image"; fi
      note="$note off/$s: $(grep -cE '^  ERROR ' "$dir/stdout.txt" || true) error(s) shown;"
    done
    sub_note=$note
  }
  # vvl_check <label>: the validation layer was loaded and reported nothing.
  vvl_check() {
    local dir=$logs/$1
    grep -q '^DIAG vvl_loaded=1' "$dir/stdout.txt" || bad "$1: the Khronos validation layer is not loaded (DIAG vvl_loaded=1 missing)"
    if grep -E 'val_errors=[1-9]' "$dir/stdout.txt"; then grep -E '^  (ERROR|WARN)' "$dir/stdout.txt" | head -4 | cut -c1-400; bad "$1: validation errors reported"; fi
  }
  # 5.10: vkcube records its command buffers once per swapchain image (legacy render pass) and submits them every frame.
  xfer_vkcube() {
    local label=xfer-vkcube dir=$logs/xfer-vkcube rc=0 f st n=0; mkdir -p "$dir"
    have_xvfb || { bad "xvfb-run missing, cannot run vkcube"; return 0; }
    command -v vkcube >/dev/null 2>&1 || { bad "vkcube missing (vulkan-tools)"; return 0; }
    to 300 "${cenv[@]}" WDB_LOG_DIR="$dir" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 300 \
      >"$dir/vkcube.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || { tail -20 "$dir/vkcube.txt"; bad "vkcube exited $rc"; }
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] && grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      n=$((n + 1))
      if grep -q 'MIRROR_LEAK ' "$f"; then bad "$label: MIRROR_LEAK"; fi
      if grep -q 'AFR_XFER_FAIL ' "$f"; then bad "$label: AFR_XFER_FAIL"; fi
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" frames_b)" -gt 0 ] 2>/dev/null || bad "$label: frames_b=$(field "$st" frames_b)"
      [ "$(field "$st" b_cbs_xfer)" -gt 0 ] 2>/dev/null || bad "$label: b_cbs_xfer=$(field "$st" b_cbs_xfer) (its render passes replayed empty on B)"
      [ "$(field "$st" xfer_bad)" = 0 ] || bad "$label: xfer_bad=$(field "$st" xfer_bad)"
      [ "$(field "$st" cbs_xfer_lost)" = 0 ] || bad "$label: cbs_xfer_lost=$(field "$st" cbs_xfer_lost)"
      [ "$(field "$st" state)" = on ] || bad "$label: final AFR_STATS state=$(field "$st" state) off_reason=$(field "$st" off_reason)"
      # pre-recorded command buffers: the variants are made once, so xfer_live does not grow after the first frames
      local lives; lives=$(grep 'AFR_STATS why=periodic' "$f" | grep -oE 'xfer_live=[0-9-]+' | cut -d= -f2 | sort -u | tr '\n' ' ')
      [ "$(printf '%s' "$lives" | wc -w)" -le 1 ] || bad "$label: xfer_live changed between periodic AFR_STATS lines: $lives"
      sub_note="frames_b=$(field "$st" frames_b) b_cbs_xfer=$(field "$st" b_cbs_xfer) a_cbs_xfer=$(field "$st" a_cbs_xfer) xfer_live(periodic)=${lives:-none}"
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log with an AFR_SWAPCHAIN line"
  }
  # 5.11: the record-cost knob with a record-only B (Darktide on one card): variants recorded, AFR off, nothing submitted.
  xfer_record() {
    local label=xfer-record dir=$logs/xfer-record f st init n=0
    afr_run "$label" afr_mixed "${xfer_env[@]}" WDB_AFR_PATTERN=ab WDB_TEST_B_EXEC=record_only WDB_TEST_AFR_XFER_RECORD=1
    assert_smoke "$label" "$dir/stdout.txt" "$afr_rc" afr_mixed
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] && grep -q 'AFR_SWAPCHAIN \|MIRROR_TOPOLOGY ' "$f" || continue
      init=$(grep 'AFR_INIT ' "$f" | head -1 || true)
      [ -n "$init" ] || continue
      case " $init " in *" state=off reason=record_only "*" xfer=record "*) ;; *) bad "$label: ${f##*/}: $init (expected state=off reason=record_only ... xfer=record)" ;; esac
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" a_cbs_xfer)" = 0 ] && [ "$(field "$st" b_cbs_xfer)" = 0 ] || bad "$label: a variant was submitted with AFR off"
      if [ "$(field "$st" xfer_cbs)" -gt 0 ] 2>/dev/null; then n=$((n + 1)); fi
      sub_note="xfer_cbs=$(field "$st" xfer_cbs) xfer_cmds=$(field "$st" xfer_cmds) xfer_bad=$(field "$st" xfer_bad)"
    done
    [ "$n" -ge 1 ] || bad "$label: no process recorded a variant (xfer_cbs=0)"
  }
  afr_srgb() {
    local afr_surface=srgb
    afr_each afr-ab-srgb ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
  }
  afr_aab() {  # two of three frames on A: frames_b is a third of the run, so only the generic checks apply
    local s
    for s in $afr_scenarios; do
      afr_run "afr-aab-$s" "$s" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=aab
      assert_smoke "afr-aab-$s" "$logs/afr-aab-$s/stdout.txt" "$afr_rc" "$s"
      afr_assert "afr-aab-$s" "$s" aab 0
    done
  }

  # 6.1: B stalls while AFR runs (WDB_TEST_B_STALL=handover: B's first handover copy-out never finishes): the present waits for B,
  # the wait limit expires, D1 degrades B, AFR turns off (reason=handover) and the application carries on, on A, within 30 s.
  # afr_clear and afr_draw both. Not WDB_TEST_B_STALL=1: lavapipe executes B's submits on a host thread, so a stalled application
  # submit leaves its semaphore signals unsubmitted and Mesa blocks the next B submit that waits for one (the present's consume
  # on B) with no bound. That hangs plain mirror mode with a windowed scenario too; the stall is placed where the layer's own
  # bounded wait is the first to meet it.
  afr_stall() {
    local s t0 t1 ms note=""
    for s in afr_clear afr_draw; do
      t0=$(date +%s%N)
      afr_run "afr-stall-$s" "$s" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
      assert_smoke "afr-stall-$s" "$logs/afr-stall-$s/stdout.txt" "$afr_rc" "$s"
      afr_assert "afr-stall-$s" "$s" stall 0
      grep -q 'MIRROR_TEST_B_STALL injected' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null || bad "afr-stall-$s: the stall was not injected"
      grep -q 'MIRROR_B_DEGRADED reason=handover_timeout ' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null || bad "afr-stall-$s: no MIRROR_B_DEGRADED reason=handover_timeout line"
      grep -q 'AFR_OFF .*reason=handover ' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null || bad "afr-stall-$s: no AFR_OFF reason=handover line"
      if grep -q 'MIRROR_B_LOST ' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null; then bad "afr-stall-$s: MIRROR_B_LOST under WDB_B_FAIL=degrade"; fi
      grep -hE 'AFR_OFF ' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null | cut -c1-200 || true
      [ "$ms" -le 30000 ] || bad "afr-stall-$s: took ${ms} ms, bound is 30000 ms"
      note="$note $s: ${ms} ms $(grep -ohE 'AFR_OFF [^ ]+ reason=[^ ]+' "$logs/afr-stall-$s"/layer-*.log 2>/dev/null | head -1);"
    done
    sub_note=$note
  }
  # 6.3 (the stall lane, wdb/dist/reports-2616904/twocard/stall/STALL.md): the poll pattern of Cyberpunk 2077. wdb_smoke --token
  # --poll-counter reads the frame-end timeline's counter right after the frame-end signal of each frame B owns: A has nothing to run
  # there and its own frames are light, B has the heavy frame, so the poll (3 ms after the signal: lavapipe's A has finished its
  # empty batch by then) finds B one value behind every time. B reaches each value within milliseconds. 9dde745's
  # per-object lag timer ended only at a poll that found B level with A, so it ran from the first poll and degraded B at
  # WDB_B_LAG_MS (MIRROR_B_DEGRADED reason=b_lag_timeout what=vkGetSemaphoreCounterValue); the per-value timer must not.
  lag_trail() {
    local label=afr-lag-trail f st p afr_frames=240 afr_w=128 afr_h=72 afr_smoke_extra=(--token --poll-counter --poll-delay-us 3000 --gpu-load-a 8 --gpu-load-b 1500)
    afr_run "$label" afr_gpuload "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=off WDB_B_LAG_MS=200 WDB_B_TRACE=1
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gpuload
    p=$(grep -h '^AFR_POLL scenario=afr_gpuload ' "$logs/$label/stdout.txt" | tail -1)
    [ -n "$p" ] || { bad "$label: no AFR_POLL line (wdb_smoke did not poll)"; return 0; }
    [ "$(field "$p" polls)" -ge 100 ] 2>/dev/null || bad "$label: AFR_POLL $p (expected >= 100 polls)"
    [ "$(( $(field "$p" below) * 2 ))" -ge "$(field "$p" polls)" ] 2>/dev/null || bad "$label: AFR_POLL $p: fewer than half the polls found B behind (the shape is not reproduced)"
    if grep -q 'MIRROR_B_DEGRADED ' "$logs/$label"/layer-*.log 2>/dev/null; then
      bad "$label: $(grep -h 'MIRROR_B_DEGRADED ' "$logs/$label"/layer-*.log | head -1 | cut -c1-200)"
      grep -h 'MIRROR_B_STALL \(head\|lag\|verdict\)' "$logs/$label"/layer-*.log | head -6 | cut -c1-300 || true
    fi
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    st=$(grep -h 'AFR_STATS ' "$f" | tail -1)
    [ "$(field "$st" state)" = on ] || bad "$label: final AFR_STATS state=$(field "$st" state) off_reason=$(field "$st" off_reason)"
    [ "$(field "$st" frames_b)" -ge 100 ] 2>/dev/null || bad "$label: frames_b=$(field "$st" frames_b)"
    if grep -q 'MIRROR_B_STALL ' "$f"; then bad "$label: a MIRROR_B_STALL dump without a failure"; fi
    grep -q 'MIRROR_B_TRACE state=on' "$f" || bad "$label: WDB_B_TRACE=1 did not turn the trace on"
    sub_note="$p frames_b=$(field "$st" frames_b) $(grep -h 'MIRROR_STATS ' "$f" | tail -1 | grep -oE 'b_lag_(p50|p99|max)_us=[0-9]+|wait_timeouts=[0-9]+' | tr '\n' ' ')"
  }
  # 6.4: the negative control of 6.3: WDB_TEST_B_LAG_PER_OBJECT=1 brings back 9dde745's timer; the same run must degrade B with the
  # game's line, and the MIRROR_B_STALL dump must show a B that kept moving (timer_b_moved > 0, b_signal=seq<n> waits_met=1).
  lag_trail_old() {
    local label=afr-lag-trail-old f d l afr_frames=240 afr_w=128 afr_h=72 afr_smoke_extra=(--token --poll-counter --poll-delay-us 3000 --gpu-load-a 8 --gpu-load-b 1500)
    afr_run "$label" afr_gpuload "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=off WDB_B_LAG_MS=200 WDB_B_TRACE=1 WDB_TEST_B_LAG_PER_OBJECT=1
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gpuload
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    d=$(grep -h 'MIRROR_B_DEGRADED ' "$f" | head -1)
    case " $d " in *" reason=b_lag_timeout what=vkGetSemaphoreCounterValue "*) ;; *) bad "$label: expected MIRROR_B_DEGRADED reason=b_lag_timeout what=vkGetSemaphoreCounterValue, got: ${d:-none}" ;; esac
    l=$(grep -h 'MIRROR_B_STALL lag role=chain0 ' "$f" | head -1)
    [ "$(field "$l" timer_b_moved)" -ge 1 ] 2>/dev/null || bad "$label: the dump does not show B moving during the timer: ${l:-no lag line}"
    grep -q 'MIRROR_B_STALL verdict depth=0 .* b_signal=seq[0-9]* waits_met=1' "$f" || bad "$label: the dump's verdict is not 'given and waits met': $(grep -h 'MIRROR_B_STALL verdict' "$f" | head -1 | cut -c1-160)"
    sub_note="negative control: $(printf '%s' "$d" | grep -oE 'reason=[^ ]+ what=[^ ]+'); $(printf '%s' "$l" | grep -oE 'timer_ms=[0-9]+ timer_polls=[0-9]+ timer_b_moved=[0-9]+')"
  }
  step6() {
    run_sub 6.1 "afr + B stall -> AFR off, scenario passes on A" afr_stall
    run_sub 6.2 "xfer: afr_mixed + B stall, 10 runs" xfer_stall
    run_sub 6.3 "the stall lane: a B that trails at every counter poll is not degraded (per-value lag)" lag_trail
    run_sub 6.4 "the stall lane's negative control: 9dde745's per-object timer degrades the same run (WDB_TEST_B_LAG_PER_OBJECT=1)" lag_trail_old
  }
  xfer_stall() {
    local i t0 t1 ms worst=0 label
    for i in 1 2 3 4 5 6 7 8 9 10; do
      label=xfer-stall-$i
      t0=$(date +%s%N)
      afr_run "$label" afr_mixed "${xfer_env[@]}" WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 )); [ "$ms" -gt "$worst" ] && worst=$ms
      assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_mixed
      afr_assert "$label" afr_mixed stall 0
      grep -q 'MIRROR_B_DEGRADED ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_B_DEGRADED line"
      if grep -q 'MIRROR_B_LOST ' "$logs/$label"/layer-*.log 2>/dev/null; then bad "$label: MIRROR_B_LOST under WDB_B_FAIL=degrade"; fi
      [ "$ms" -le 30000 ] || bad "$label: took ${ms} ms, bound is 30000 ms"
    done
    sub_note="10 runs, slowest ${worst} ms"
  }

  # ---- Stage 2b: the deferred present (docs/stage2b/P1-present-thread.md section 14.3) ---------------------------------------
  # pt_assert <label> <depth> [pt_on 1|0]: the present-thread assertions of the scenario's process (the one with AFR_SWAPCHAIN).
  #   pt on: AFR_PRESENT_THREAD started and stopped records_left=0, AFR_STATS pt=on presents_stale=0 depth_overflow=0
  #   b_submit_watch_trips=0, every AFR_SWAPCHAIN depth=<depth> with min_images = min_images_app + depth (when the depth is not
  #   capped), the deferred AFR_PRESENT lines (seq>0) with strictly increasing seq and frame. pt off: none of that ran.
  pt_assert() {
    local label=$1 want=$2 on=${3:-1} dir=$logs/$1 f st sw n=0
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      n=$((n + 1))
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      while IFS= read -r sw; do
        [ "$(field "$sw" depth)" = "$want" ] || bad "$label: AFR_SWAPCHAIN depth=$(field "$sw" depth) depth_reason=$(field "$sw" depth_reason), expected $want"
        if [ "$(field "$sw" depth_reason)" = ok ] || [ "$(field "$sw" depth_reason)" = knob ]; then
          [ "$(field "$sw" min_images)" -eq $(( $(field "$sw" min_images_app) + want )) ] || bad "$label: AFR_SWAPCHAIN min_images=$(field "$sw" min_images) min_images_app=$(field "$sw" min_images_app) depth=$want"
        fi
      done < <(grep -h 'AFR_SWAPCHAIN ' "$f")
      if [ "$on" -eq 1 ]; then
        grep -q 'AFR_PRESENT_THREAD .*state=started' "$f" || bad "$label: no AFR_PRESENT_THREAD state=started"
        grep -q 'AFR_PRESENT_THREAD .*state=stopped records_left=0' "$f" || bad "$label: no AFR_PRESENT_THREAD state=stopped records_left=0"
        [ "$(field "$st" pt)" = on ] || bad "$label: AFR_STATS pt=$(field "$st" pt)"
        for k in presents_stale depth_overflow b_submit_watch_trips pt_present_errors; do
          [ "$(field "$st" $k)" = 0 ] || bad "$label: AFR_STATS $k=$(field "$st" $k)"
        done
        # The real present runs under the queue's mutex (P1 critique 10): a loose bound on what that costs the other side.
        for k in aq_wait_app_us_p99 aq_wait_pt_us_p99; do
          [ "$(field "$st" $k)" -le 250000 ] || bad "$label: AFR_STATS $k=$(field "$st" $k) (bound 250 ms)"
        done
        awk 'BEGIN { ls = -1; lf = -1 } /AFR_PRESENT frame=/ { s = ""; fr = ""; n = split($0, a, " "); for (i = 1; i <= n; i++) { if (a[i] ~ /^seq=/) s = substr(a[i], 5) + 0; if (a[i] ~ /^frame=/) fr = substr(a[i], 7) + 0 }
               if (s > 0) { if (s <= ls || fr <= lf) { bad++; if (bad < 4) print "  out of order: seq=" s " frame=" fr " after seq=" ls " frame=" lf } ls = s; lf = fr; m++ } }
             END { printf "deferred_lines=%d bad=%d\n", m, bad + 0; exit bad > 0 }' "$f" || bad "$label: deferred AFR_PRESENT lines out of order"
      else
        if grep -q 'AFR_PRESENT_THREAD ' "$f"; then bad "$label: a present thread ran ($(grep -h 'AFR_PRESENT_THREAD ' "$f" | head -1 | cut -c1-120))"; fi
        [ "$(field "$st" pt)" = off ] || bad "$label: AFR_STATS pt=$(field "$st" pt), expected off"
        [ "$(field "$st" presents_deferred_b)" = 0 ] && [ "$(field "$st" presents_deferred_a)" = 0 ] || bad "$label: deferred presents without a present thread"
      fi
      sub_note="$sub_note pt=$(field "$st" pt) deferred_b=$(field "$st" presents_deferred_b) deferred_a=$(field "$st" presents_deferred_a) inline=$(field "$st" presents_inline) stage2a=$(field "$st" presents_stage2a) blocked=$(field "$st" present_blocked) hist=$(field "$st" depth_hist) app_present_us_p99=$(field "$st" app_present_us_p99) aq_wait_us_p99=$(field "$st" aq_wait_app_us_p99)/$(field "$st" aq_wait_pt_us_p99)"
    done
    [ "$n" -eq 1 ] || bad "$label: $n layer logs with AFR_SWAPCHAIN, expected 1"
  }
  # dcase <label> <scenario> <kind> <depth> [ENV=VAL...]: afr_case + pt_assert.
  dcase() {
    local label=$1 scen=$2 kind=$3 depth=$4; shift 4
    afr_case "$label" "$scen" "$kind" 0 WDB_AFR_DEPTH="$depth" "$@"
    pt_assert "$label" "$depth" 1
  }
  dcase_each() {  # <prefix> <kind> <depth> [ENV=VAL...]
    local prefix=$1 kind=$2 depth=$3 s notes=""; shift 3
    for s in $afr_scenarios; do
      dcase "$prefix-$s" "$s" "$kind" "$depth" "$@"
      notes="$notes $s:[$sub_note]"
    done
    sub_note=${notes# }
  }
  # stat_of <label> <key>: the field of the final AFR_STATS of the scenario's process.
  stat_of() {
    local f
    for f in "$logs/$1"/layer-*.log; do
      [ -f "$f" ] && grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      field "$(grep 'AFR_STATS ' "$f" | tail -1)" "$2"
      return
    done
  }
  pt_blocked() {  # 7.2: the application's present waited for room, the FIFO held two records, acquires polled
    local s blocked=0 q2=0 polls=0 h notes
    dcase_each pt-delay ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_AFR_PT_DELAY_MS=40
    notes=$sub_note
    for s in afr_deep afr_acquire; do
      dcase "pt-delay-$s" "$s" ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_AFR_PT_DELAY_MS=40
      polls=$((polls + $(stat_of "pt-delay-$s" acquire_poll_path)))
    done
    for s in $afr_scenarios afr_deep afr_acquire; do
      blocked=$((blocked + $(stat_of "pt-delay-$s" present_blocked)))
      h=$(stat_of "pt-delay-$s" depth_hist); q2=$((q2 + $(printf '%s' "$h" | cut -d/ -f2)))
    done
    [ "$blocked" -gt 0 ] || bad "7.2: present_blocked=0 in every scenario (PT_DELAY_MS=40, depth 2)"
    [ "$q2" -gt 0 ] || bad "7.2: depth_hist has no enqueue that left two records queued"
    [ "$polls" -gt 0 ] || bad "7.2: acquire_poll_path=0 in afr_deep and afr_acquire (no acquire met a queued record)"
    sub_note="present_blocked=$blocked q2=$q2 acquire_poll_path=$polls; $notes"
  }
  pt_drains() {  # 7.5: every drain point drains records that were really queued
    local s why f note=""
    local afr_frames=40  # afr_recreate recreates at frames 15 and 30
    for s in afr_recreate afr_idle afr_acquire; do
      dcase "pt-drain-$s" "$s" ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_AFR_PT_DELAY_MS=20
      note="$note $s:[$(grep -ohE 'AFR_DRAIN why=[a-z_]+ records=[1-9]' "$logs/pt-drain-$s"/layer-*.log | sort | uniq -c | awk '{print $3 "x" $1}' | tr '\n' ' ')]"
    done
    for why in recreate destroy queue_wait_idle device_wait_idle; do
      grep -qhE "AFR_DRAIN why=$why records=[1-9]" "$logs"/pt-drain-*/layer-*.log || bad "7.5: no AFR_DRAIN why=$why with records>0"
    done
    sub_note=$note
  }
  pt_late() {  # 7.6: late results reach the application through the next present or acquire
    local out f st sub ood
    afr_run pt-late afr_late "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b WDB_AFR_DEPTH=2 WDB_TEST_AFR_PT_DELAY_MS=20 \
      WDB_TEST_AFR_PRESENT_RESULT=10:suboptimal,20:out_of_date
    out=$logs/pt-late/stdout.txt
    assert_smoke pt-late "$out" "$afr_rc" afr_late
    afr_assert pt-late afr_late late 0
    pt_assert pt-late 2 1
    sub=$(grep -E '^AFR_RESULT frame=(11|12) .*VK_SUBOPTIMAL_KHR' "$out" | head -1)
    [ -n "$sub" ] || bad "7.6: no VK_SUBOPTIMAL_KHR at frame 11 or 12 ($(grep -E '^AFR_RESULT frame=1[0-3] ' "$out" | tr '\n' ';'))"
    ood=$(grep -E '^AFR_RESULT frame=(21|22) .*VK_ERROR_OUT_OF_DATE_KHR' "$out" | head -1)
    [ -n "$ood" ] || bad "7.6: no VK_ERROR_OUT_OF_DATE_KHR at frame 21 or 22 ($(grep -E '^AFR_RESULT frame=2[0-3] ' "$out" | tr '\n' ';'))"
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs"/pt-late/layer-*.log | head -1)
    grep -q 'AFR_LATE_RESULT .*result=VK_SUBOPTIMAL_KHR .*delivered_by=' "$f" || bad "7.6: no AFR_LATE_RESULT for SUBOPTIMAL"
    grep -q 'AFR_LATE_RESULT .*result=VK_ERROR_OUT_OF_DATE_KHR .*delivered_by=' "$f" || bad "7.6: no AFR_LATE_RESULT for OUT_OF_DATE"
    grep -q 'AFR_DRAIN why=recreate\|AFR_SWAPCHAIN .*' "$f" || true
    [ "$(grep -c 'AFR_SWAPCHAIN .*proxy=ok' "$f")" -ge 2 ] || bad "7.6: the swapchain was not recreated"
    st=$(grep 'AFR_STATS ' "$f" | tail -1)
    [ "$(field "$st" late_results)" = 2 ] || bad "7.6: late_results=$(field "$st" late_results), expected 2"
    sub_note="${sub%% acquire*}; ${ood%% acquire*}; late_results=$(field "$st" late_results)"
  }
  pt_vkcube() {  # 7.7: vkcube with the HUD drawing on the present thread
    local dir=$logs/pt-vkcube rc=0 f st; mkdir -p "$dir"
    have_xvfb || { bad "xvfb-run missing, cannot run vkcube"; return 0; }
    command -v vkcube >/dev/null 2>&1 || { bad "vkcube missing (vulkan-tools)"; return 0; }
    to 180 "${cenv[@]}" WDB_LOG_DIR="$dir" WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached \
      WDB_AFR_EXEC=owner WDB_AFR_DEPTH=2 WDB_HUD=compact xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 300 >"$dir/vkcube.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || { tail -20 "$dir/vkcube.txt"; bad "10.7: vkcube exited $rc"; }
    f=$(grep -l 'AFR_SWAPCHAIN ' "$dir"/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "7.7: no layer log with AFR_SWAPCHAIN"; return 0; }
    st=$(grep 'AFR_STATS ' "$f" | tail -1)
    [ "$(field "$st" pt)" = on ] || bad "7.7: AFR_STATS pt=$(field "$st" pt)"
    [ "$(field "$st" presents_deferred_b)" -gt 0 ] || bad "7.7: presents_deferred_b=0"
    grep -q 'HUD_SWAPCHAIN ' "$f" || bad "7.7: no HUD_SWAPCHAIN"
    if grep -q 'HUD_DISABLED' "$f"; then bad "7.7: HUD_DISABLED"; fi
    if grep -q 'MIRROR_LEAK ' "$f"; then bad "7.7: MIRROR_LEAK"; fi
    sub_note="deferred_b=$(field "$st" presents_deferred_b) inline=$(field "$st" presents_inline) app_present_us_p99=$(field "$st" app_present_us_p99) release_lat_us_p50=$(field "$st" release_lat_us_p50)"
  }
  pt_both_verify() {  # 7.3: the deferred path under the pixel oracle
    local s vo=0
    for s in $afr_scenarios; do
      dcase "pt-both-$s" "$s" both 2 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1
      vo=$((vo + $(stat_of "pt-both-$s" verify_ok)))
      [ "$(stat_of "pt-both-$s" presents_deferred_b)" -gt 0 ] || bad "pt-both-$s: presents_deferred_b=0"
    done
    [ "$vo" -gt 0 ] || bad "7.3: verify_ok=0"
    sub_note="verify_ok=$vo"
  }
  pt_max_images() {  # 7.4: the surface's image count caps the depth
    local app f
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs"/pt-ab-afr_clear/layer-*.log 2>/dev/null | head -1)
    app=$(field "$(grep -h 'AFR_SWAPCHAIN ' "$f" 2>/dev/null | head -1)" min_images_app)
    [ -n "$app" ] || { bad "7.4: needs 7.1a's log (min_images_app)"; return; }
    afr_case pt-max1 afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_AFR_MAX_IMAGES=$((app + 1))
    pt_assert pt-max1 1 1
    grep -q 'AFR_SWAPCHAIN .*depth=1 depth_reason=test_max' "$logs"/pt-max1/layer-*.log || bad "7.4: no AFR_SWAPCHAIN depth=1 depth_reason=test_max"
    afr_case pt-max0 afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_AFR_MAX_IMAGES=$app
    pt_assert pt-max0 0 0
    grep -q 'AFR_SWAPCHAIN .*depth=0 depth_reason=test_max' "$logs"/pt-max0/layer-*.log || bad "7.4: no AFR_SWAPCHAIN depth=0 depth_reason=test_max"
    [ "$(stat_of pt-max0 presents_stage2a)" = "$afr_frames" ] || bad "7.4: presents_stage2a=$(stat_of pt-max0 presents_stage2a), expected $afr_frames"
    sub_note="min_images_app=$app"
  }
  pt_recon() {  # 8.4: the recon overlay sees every present of the application
    local f n
    dcase pt-recon afr_inflight ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_RECON=1
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs"/pt-recon/layer-*.log | head -1)
    n=$(grep -c ' PRESENT frame=' "$f" || true)
    [ "$n" -ge "$afr_frames" ] || bad "8.4: $n recon PRESENT lines, expected $afr_frames"
    grep -q 'PRESENT_TIMING ' "$f" || bad "8.4: no PRESENT_TIMING line"
    sub_note="recon_present_lines=$n; $sub_note"
  }
  step7() {
    run_sub 7.1a "deferred present, depth 2, pattern ab" dcase_each pt-ab ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    run_sub 7.1b "deferred present, depth 2, pattern b" dcase_each pt-b b 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b
    run_sub 7.2 "deferred present, present thread delayed 40 ms" pt_blocked
    run_sub 7.3 "deferred present, exec=both + verify" pt_both_verify
    run_sub 7.4 "the surface's image count caps the depth" pt_max_images
    run_sub 7.5 "drains: recreate, destroy, queue / device wait-idle" pt_drains
    run_sub 7.6 "late present results (SUBOPTIMAL, OUT_OF_DATE)" pt_late
    run_sub 7.7 "vkcube + HUD on the deferred present" pt_vkcube
    run_sub 8.4 "deferred present with the recon overlay" pt_recon
  }

  # ---- 8: device B fails with the present thread running ---------------------------------------------------------------
  # stall_run <label> <scenario> [ENV=VAL...]: one run, wall time in $stall_ms, the layer log of the scenario in $stall_log.
  stall_run() {
    local label=$1 scen=$2 t0 t1; shift 2
    t0=$(date +%s%N)
    afr_run "$label" "$scen" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_DEPTH=2 WDB_WAIT_LIMIT_MS=2000 "$@"
    t1=$(date +%s%N); stall_ms=$(( (t1 - t0) / 1000000 ))
    stall_log=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    [ -n "$stall_log" ] || { bad "$label: no layer log of the scenario"; stall_log=/dev/null; }
    [ "$stall_ms" -le 60000 ] || bad "$label: took ${stall_ms} ms"
    grep -q 'MIRROR_TEST_B_STALL injected' "$stall_log" || bad "$label: the stall was not injected"
    if grep -q 'MIRROR_LEAK ' "$stall_log"; then bad "$label: MIRROR_LEAK"; fi
    case " $(grep 'MIRROR_STATS ' "$stall_log" | tail -1) " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: b_calls_after_degrade is not 0" ;; esac
  }
  pt_stall_handover() {  # 8.1: B's first deferred copy-out never finishes: the record and those behind it are shown stale
    local s st stale note=""
    for s in afr_clear afr_draw; do
      stall_run "pt-stall-$s" "$s" WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade
      assert_smoke "pt-stall-$s" "$logs/pt-stall-$s/stdout.txt" "$afr_rc" "$s"
      afr_assert "pt-stall-$s" "$s" stall 0
      grep -qE 'MIRROR_B_DEGRADED reason=(handover_timeout|b_submit_blocked) ' "$stall_log" || bad "pt-stall-$s: no MIRROR_B_DEGRADED reason=handover_timeout|b_submit_blocked"
      grep -q 'AFR_OFF ' "$stall_log" || bad "pt-stall-$s: no AFR_OFF"
      grep -q 'AFR_DROP ' "$stall_log" || bad "pt-stall-$s: no AFR_DROP line"
      st=$(grep 'AFR_STATS ' "$stall_log" | tail -1); stale=$(field "$st" presents_stale)
      [ "${stale:-0}" -ge 1 ] && [ "${stale:-0}" -le 3 ] || bad "pt-stall-$s: presents_stale=$stale, expected 1-3"
      # every frame after the last AFR_DROP is A's
      if awk '/AFR_DROP /{d=1; next} d && /AFR_FRAME .*owner=b/ {exit 1}' "$stall_log"; then :; else bad "pt-stall-$s: an owner=b frame after the drop"; fi
      note="$note $s: ${stall_ms} ms stale=$stale $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$stall_log" | head -1);"
    done
    sub_note=$note
  }
  pt_stall_watchdog() {  # 8.2: an application B submit blocks inside lavapipe; only the watchdog can free it (critique 6)
    stall_run pt-watchdog afr_clear WDB_AFR_PATTERN=a WDB_TEST_B_STALL=after_present:4 WDB_B_FAIL=degrade
    assert_smoke pt-watchdog "$logs/pt-watchdog/stdout.txt" "$afr_rc" afr_clear
    grep -q 'MIRROR_B_DEGRADED reason=b_submit_blocked ' "$stall_log" || bad "8.2: no MIRROR_B_DEGRADED reason=b_submit_blocked"
    grep -q 'AFR_B_SUBMIT_BLOCKED ' "$stall_log" || bad "8.2: no AFR_B_SUBMIT_BLOCKED line"
    [ "$(field "$(grep 'AFR_STATS ' "$stall_log" | tail -1)" b_submit_watch_trips)" = 1 ] || bad "8.2: b_submit_watch_trips is not 1"
    sub_note="${stall_ms} ms; $(grep -ohE 'AFR_B_SUBMIT_BLOCKED [^ ]+ age_ms=[0-9]+' "$stall_log" | head -1)"
  }
  pt_stall_lost() {  # 8.3: as 8.1 under WDB_B_FAIL=lost: the application sees VK_ERROR_DEVICE_LOST, nothing hangs
    stall_run pt-lost afr_clear WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=lost
    grep -q 'MIRROR_B_LOST ' "$stall_log" || bad "8.3: no MIRROR_B_LOST"
    grep -q 'VK_ERROR_DEVICE_LOST' "$logs/pt-lost/stdout.txt" || bad "8.3: the scenario did not see VK_ERROR_DEVICE_LOST"
    [ "$afr_rc" -ne 124 ] && [ "$afr_rc" -ne 137 ] || bad "8.3: the scenario was killed by the timeout"
    sub_note="${stall_ms} ms rc=$afr_rc"
  }
  step8() {
    run_sub 8.1 "deferred present + B stall at the copy-out -> stale, AFR off" pt_stall_handover
    run_sub 8.2 "deferred present + blocked B submit -> watchdog" pt_stall_watchdog
    run_sub 8.3 "deferred present + B stall under WDB_B_FAIL=lost" pt_stall_lost
  }

  # ---- step 7: the Stage 2b transport ---------------------------------------------------------------------------
  # Stage 2a's MIRROR_DEVICE_CREATE internal_added on this image (a mirror run of afr_clear at a0de37f): mirror mode must keep
  # it, afr mode must append VK_EXT_queue_family_foreign to it and nothing else (DECISIONS 10).
  internal_2a="VK_KHR_external_memory,VK_KHR_external_memory_fd,VK_EXT_external_memory_dma_buf,VK_KHR_external_semaphore,VK_EXT_external_memory_host"
  probe=$B/tools/probes/xfer_probe/xfer_probe

  # xfer_need <label> <ERE>...: every layer log of the run that created an AFR device has a line matching each ERE.
  xfer_need() {
    local label=$1 f n=0 re; shift
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_INIT ' "$f" || continue
      n=$((n + 1))
      for re in "$@"; do grep -qE "$re" "$f" || bad "$label: ${f##*/}: no line matching /$re/"; done
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log with an AFR_INIT line"
  }
  # xfer_none <label> <ERE>...: no layer log of the run has a line matching any ERE.
  xfer_none() {
    local label=$1 re; shift
    for re in "$@"; do
      if grep -hE "$re" "$logs/$label"/layer-*.log 2>/dev/null | head -3 | cut -c1-240 | grep .; then bad "$label: unexpected line /$re/ (above)"; fi
    done
  }
  # xfer_stats <label> <key> <value>: the final AFR_STATS of the scenario's process has key=value.
  xfer_stats() {
    local label=$1 key=$2 want=$3 f st
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" "$key")" = "$want" ] || bad "$label: ${f##*/}: final AFR_STATS $key=$(field "$st" "$key"), expected $want"
    done
  }
  # The self-test must have proved both directions on its slots: an ok line and the two channels it made (b2a, a2b).
  xfer_selftest_ok() {  # <label> <rung>
    xfer_need "$1" "AFR_XFER_SELFTEST dev=D[0-9]+ rung=$2 [^ ]+ result=ok " "AFR_XFER_CHANNEL .*client=selftest .*dir=b2a rung=$2 .*result=ok" \
      "AFR_XFER_CHANNEL .*client=selftest .*dir=a2b rung=$2 .*result=ok"
  }

  step10() {
    run_sub 10.0 "xfer_probe: the FOREIGN protocol outside the layer" xfer_probe_check
    run_sub 10.1 "transport default: hostptr by self-test" xfer_default
    run_sub 10.2 "WDB_AFR_TRANSPORT=memcpy" xfer_memcpy
    run_sub 10.3 "dmabuf rung code with OPAQUE_FD handles" xfer_opaque
    run_sub 10.4 "WDB_AFR_TRANSPORT=dmabuf is a ceiling" xfer_dmabuf_cap
    run_sub 10.5 "WDB_TEST_XFER_FAIL: fallback to a tested rung" xfer_fallback
    run_sub 10.6 "B stall with the transport selected" transport_stall
    run_sub 10.7 "vkcube (API 1.0): memcpy, no_extensions" transport_vkcube
    run_sub 10.8 "mirror mode: no transport, internal_added as 2a" xfer_mirror
    run_sub 10.9 "WDB_TEST_XFER_BENCH: timed and checked rungs" xfer_bench
  }
  xfer_probe_check() {
    local dir=$logs/xfer-probe; mkdir -p "$dir"
    [ -x "$probe" ] || { bad "7.0: $probe was not built"; return 0; }
    local v
    for v in plain validation; do
      local args=() rc=0
      [ $v = validation ] && args=(--validation)
      to 120 "${cenv[@]}" "$probe" "${args[@]}" >"$dir/$v.txt" 2>&1 || rc=$?
      grep -E '^XFER_PROBE' "$dir/$v.txt" | cut -c1-200
      [ "$rc" -eq 0 ] || bad "7.0 $v: xfer_probe exited $rc"
      local r d
      for r in opaque_fd hostptr; do
        for d in b2a a2b; do grep -q "^XFER_PROBE rung=$r dir=$d result=ok .*bad_bytes=0" "$dir/$v.txt" || bad "7.0 $v: $r $d not ok"; done
      done
      for d in b2a a2b; do grep -q "^XFER_PROBE rung=dmabuf dir=$d result=setup_failed " "$dir/$v.txt" || bad "7.0 $v: dmabuf $d did not fail at setup (lavapipe cannot export a dma-buf)"; done
      grep -q '^XFER_PROBE_SUMMARY .*vuids=0' "$dir/$v.txt" || bad "7.0 $v: $(grep '^XFER_PROBE_SUMMARY' "$dir/$v.txt")"
    done
    sub_note="$(grep -h '^XFER_PROBE_SUMMARY' "$dir/validation.txt" | cut -c1-80)"
    grep -q '^XFER_PROBE_SUMMARY validation=1' "$dir/validation.txt" || { sub_note="$sub_note (validation layer not installed: the protocol was not validated)"; }
  }
  # transport_handover <label> <rung>: the handover went over the transport (the integration's port): every process that made
  # proxies logs AFR_SWAPCHAIN ... transport=<rung>, made one handover channel on it, and counted channels and bytes; the
  # memcpy rung also counts host-copy time.
  transport_handover() {
    local label=$1 rung=$2 f st n=0
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      n=$((n + 1))
      grep -q "AFR_SWAPCHAIN .*proxy=ok .* transport=$rung slots=[1-9]" "$f" || bad "$label: ${f##*/}: no AFR_SWAPCHAIN proxy=ok ... transport=$rung"
      grep -q "AFR_XFER_CHANNEL .*client=handover .*rung=$rung .*result=ok" "$f" || bad "$label: ${f##*/}: no handover channel on $rung"
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" xfer_channels)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: AFR_STATS xfer_channels=$(field "$st" xfer_channels)"
      if [ "$(field "$st" handovers)" -gt 0 ] 2>/dev/null; then
        [ "$(field "$st" xfer_bytes)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: handovers=$(field "$st" handovers) but xfer_bytes=$(field "$st" xfer_bytes)"
        if [ "$rung" = memcpy ]; then
          [ "$(field "$st" xfer_host_us_avg)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: memcpy rung with xfer_host_us_avg=$(field "$st" xfer_host_us_avg)"
        fi
      fi
    done
    [ "$n" -gt 0 ] || bad "$label: no process made proxies"
  }
  xfer_default() {
    local l
    afr_each xfer-auto-ab ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    local note=$sub_note s
    afr_each xfer-auto-both both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1
    for s in $afr_scenarios; do
      for l in xfer-auto-ab-$s xfer-auto-both-$s; do
        xfer_need "$l" "AFR_XFER dev=D[0-9]+ rung=hostptr basis=hostptr_selftest .*foreign=1 .*dmabuf=skipped hostptr=ok" \
          "AFR_XFER_SELFTEST dev=D[0-9]+ rung=dmabuf .*result=skipped reason=dmabuf_not_exportable" "AFR_INIT .* transport=hostptr"
        xfer_selftest_ok "$l" hostptr
        xfer_stats "$l" transport hostptr
        transport_handover "$l" hostptr
        xfer_stats "$l" xfer_fallbacks 0
        xfer_stats "$l" xfer_misuse 0
        xfer_none "$l" "AFR_XFER_LEAK " "AFR_XFER_MISUSE " "MIRROR_B_DEGRADED "
      done
    done
    sub_note="$note; $(grep -ohE 'AFR_XFER_SELFTEST [^ ]+ rung=hostptr .* us=[0-9]+' "$logs"/xfer-auto-ab-afr_clear/layer-*.log | grep -oE 'us=[0-9]+' | head -1)"
  }
  xfer_memcpy() {
    local l
    afr_each xfer-memcpy-ab ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_TRANSPORT=memcpy
    local s note=$sub_note
    afr_each xfer-memcpy-both both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_TRANSPORT=memcpy
    for s in $afr_scenarios; do
      for l in xfer-memcpy-ab-$s xfer-memcpy-both-$s; do
        xfer_need "$l" "AFR_XFER dev=D[0-9]+ rung=memcpy basis=cap_memcpy cap=memcpy " "AFR_XFER_SELFTEST [^ ]+ rung=dmabuf .*result=skipped reason=cap " \
          "AFR_XFER_SELFTEST [^ ]+ rung=hostptr .*result=skipped reason=cap "
        xfer_none "$l" "AFR_XFER_SELFTEST .*result=ok"
        xfer_stats "$l" transport memcpy
        transport_handover "$l" memcpy
      done
    done
    sub_note=$note
  }
  xfer_opaque() {
    local l oenv=(WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_HANDLE=opaque_fd)
    afr_each xfer-opaque-ab ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "${oenv[@]}"
    local s note=$sub_note
    afr_each xfer-opaque-both both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 "${oenv[@]}"
    for s in $afr_scenarios; do
      for l in xfer-opaque-ab-$s xfer-opaque-both-$s; do
        xfer_need "$l" "AFR_XFER dev=D[0-9]+ rung=dmabuf basis=dmabuf_selftest cap=dmabuf handle=opaque_fd .*foreign=1 .*dmabuf=ok hostptr=ok"
        xfer_selftest_ok "$l" dmabuf
        xfer_selftest_ok "$l" hostptr  # every rung below the cap is tested too (critique 2)
        xfer_stats "$l" transport dmabuf
        transport_handover "$l" dmabuf
        xfer_none "$l" "AFR_XFER_LEAK " "AFR_XFER_MISUSE "
      done
    done
    sub_note=$note
  }
  xfer_dmabuf_cap() {
    afr_case xfer-dmabuf-cap-afr_clear afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_TRANSPORT=dmabuf
    xfer_need xfer-dmabuf-cap-afr_clear "AFR_XFER dev=D[0-9]+ rung=hostptr basis=hostptr_selftest cap=dmabuf .*dmabuf=skipped hostptr=ok" \
      "AFR_XFER_SELFTEST [^ ]+ rung=dmabuf .*result=skipped reason=dmabuf_not_exportable"
  }
  xfer_fallback() {
    # The bench's first channel is made through the ladder (xfer::create), so the fail knob hits it: a real fallback.
    afr_case xfer-fail-hostptr afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_XFER_BENCH=64x64 WDB_TEST_XFER_FAIL=hostptr:1
    xfer_need xfer-fail-hostptr "AFR_XFER_FALLBACK dev=D[0-9]+ from=hostptr to=memcpy client=bench step=test_fail " \
      "AFR_XFER_CHANNEL .*client=bench .*rung=hostptr .*result=fail step=test_fail"
    xfer_stats xfer-fail-hostptr transport memcpy
    xfer_stats xfer-fail-hostptr transport_cap hostptr
    xfer_stats xfer-fail-hostptr xfer_fallbacks 1
    afr_case xfer-fail-dmabuf afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_XFER_BENCH=64x64 WDB_TEST_XFER_FAIL=dmabuf:1 \
      WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_HANDLE=opaque_fd
    xfer_need xfer-fail-dmabuf "AFR_XFER_FALLBACK dev=D[0-9]+ from=dmabuf to=hostptr client=bench step=test_fail "
    xfer_stats xfer-fail-dmabuf transport hostptr
    xfer_stats xfer-fail-dmabuf xfer_fallbacks 1
    # The handover's own channel (no bench): hostptr's first client creation fails, the device demotes to memcpy, and the frames
    # still equal AFR_EXPECT (afr_case).
    afr_case xfer-fail-handover afr_draw ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_XFER_FAIL=hostptr:1
    # (only the scenario's process makes a handover channel; the diagnostics child makes none)
    grep -qhE "AFR_XFER_FALLBACK dev=D[0-9]+ from=hostptr to=memcpy client=handover step=test_fail " "$logs"/xfer-fail-handover/layer-*.log ||
      bad "xfer-fail-handover: no AFR_XFER_FALLBACK from=hostptr to=memcpy client=handover"
    transport_handover xfer-fail-handover memcpy
    xfer_stats xfer-fail-handover xfer_channel_fail 1
    xfer_stats xfer-fail-handover xfer_fallbacks 1
    sub_note="$(grep -ohE 'AFR_XFER_FALLBACK [^ ]+ from=[a-z]+ to=[a-z]+ client=[a-z]+' "$logs"/xfer-fail-*/layer-*.log | sort -u | tr '\n' ';')"
  }
  transport_stall() {
    local s t0 t1 ms note="" l
    for l in auto opaque; do
      local extra=()
      [ $l = opaque ] && extra=(WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_HANDLE=opaque_fd)
      t0=$(date +%s%N)
      afr_run "xfer-stall-$l" afr_clear "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 "${extra[@]}"
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
      assert_smoke "xfer-stall-$l" "$logs/xfer-stall-$l/stdout.txt" "$afr_rc" afr_clear
      afr_assert "xfer-stall-$l" afr_clear stall 0
      grep -q 'AFR_OFF .*reason=handover ' "$logs/xfer-stall-$l"/layer-*.log 2>/dev/null || bad "xfer-stall-$l: no AFR_OFF reason=handover line"
      xfer_none "xfer-stall-$l" "AFR_XFER_LEAK .*side=A" "AFR_XFER_MISUSE "
      [ "$ms" -le 30000 ] || bad "xfer-stall-$l: took ${ms} ms, bound is 30000 ms"
      note="$note $l: ${ms} ms;"
    done
    sub_note=$note
  }
  transport_vkcube() {
    local dir=$logs/transport-vkcube rc=0 runner=() f st
    mkdir -p "$dir"
    command -v vkcube >/dev/null 2>&1 || { bad "10.7: vkcube not installed"; return 0; }
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    to 300 "${cenv[@]}" WDB_LOG_DIR="$dir" WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached \
      "${runner[@]}" vkcube --c 60 >"$dir/stdout.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || bad "10.7: vkcube exited $rc"
    xfer_need transport-vkcube "AFR_XFER dev=D[0-9]+ rung=memcpy basis=no_extensions " "AFR_INIT .*state=on .* transport=memcpy"
    for f in "$dir"/layer-*.log; do
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ -n "$st" ] || continue
      local ho; ho=$(field "$st" handovers); ho=${ho:-0}
      [ "$ho" -gt 0 ] || bad "10.7: handovers=$ho"
      [ "$(field "$st" handover_fail)" = 0 ] || bad "10.7: handover_fail=$(field "$st" handover_fail)"
      sub_note="handovers=$(field "$st" handovers) handover_fail=$(field "$st" handover_fail)"
    done
  }
  xfer_mirror() {
    afr_plain_run xfer-mirror-afr_clear afr_clear WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1
    assert_mirror xfer-mirror-afr_clear full
    xfer_none xfer-mirror-afr_clear "(INFO|DEBUG|WARN|ERROR) AFR_XFER" "AFR_INIT "  # not the config dump's WDB_AFR_XFER knob (P3)
    local got f
    for f in "$logs"/xfer-mirror-afr_clear/layer-*.log; do
      got=$(grep -oE 'MIRROR_DEVICE_CREATE .*internal_added=[^ ]+' "$f" | head -1 | sed 's/.*internal_added=//')
      [ -n "$got" ] || continue
      [ "$got" = "$internal_2a" ] || bad "7.8: mirror internal_added=$got, Stage 2a: $internal_2a"
    done
    for f in "$logs"/xfer-auto-ab-afr_clear/layer-*.log; do  # 7.1's afr run, when it ran
      [ -f "$f" ] || continue
      got=$(grep -oE 'MIRROR_DEVICE_CREATE .*internal_added=[^ ]+' "$f" | head -1 | sed 's/.*internal_added=//')
      [ "$got" = "$internal_2a,VK_EXT_queue_family_foreign" ] || bad "7.8: afr internal_added=$got, expected Stage 2a's plus VK_EXT_queue_family_foreign"
    done
  }
  xfer_bench() {
    local l f n rungs
    afr_case xfer-bench afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_XFER_BENCH=256x256,640x480
    afr_case xfer-bench-opaque afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_XFER_BENCH=256x256,640x480 \
      WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_HANDLE=opaque_fd
    for l in xfer-bench xfer-bench-opaque; do
      rungs="hostptr memcpy"; [ $l = xfer-bench-opaque ] && rungs="dmabuf hostptr memcpy"
      for f in "$logs/$l"/layer-*.log; do
        grep -q 'AFR_INIT ' "$f" || continue
        local r want got
        for r in $rungs; do
          got=$(grep -cE "AFR_XFER_BENCH dev=D[0-9]+ rung=$r .* check=ok" "$f" || true)
          [ "$got" -eq 8 ] || bad "$l: ${f##*/}: $got checked AFR_XFER_BENCH lines for $r, expected 8 (2 extents x 2 formats x 2 directions)"
        done
        if grep -E 'AFR_XFER_BENCH .*(result=fail|check=mismatch)' "$f" | head -3 | cut -c1-240 | grep .; then bad "$l: a bench transfer failed (above)"; fi
      done
    done
    sub_note="$(cat "$logs"/xfer-bench*/layer-*.log | grep -cE 'AFR_XFER_BENCH .*check=ok' || true) checked bench lines"
  }

  # ---- 12: the pacer on the present thread (docs/stage2b/P7-pacer-twin-icd.md A6, sub-steps 7.1-7.4 there) -----------------
  # pace_frames <label> <allowed why regex|-> : the AFR_PACE_FRAME lines of the scenario's process (DEBUG): frames strictly
  # increasing, hold_us <= I_us + 5000 and <= 105000, every why matching the regex (unless -). Sets pace_note. pace_extra_us
  # (default 0) widens both bounds: a run with WDB_TEST_AFR_PT_DELAY_MS sleeps between the ready time and the release, and
  # hold_us is release minus ready, so the delay is part of it (afr_present_thread.cpp: "this sleep is a hold too").
  pace_frames() {
    local label=$1 whys=$2 f ln fr prev=-1 why hold iv n=0 bad_n=0 st pace extra=${pace_extra_us:-0}
    pace_note=""
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      while IFS= read -r ln; do
        n=$((n + 1))
        fr=$(field "$ln" frame); why=$(field "$ln" why); hold=$(field "$ln" hold_us); iv=$(field "$ln" I_us)
        if [ "$fr" -le "$prev" ] 2>/dev/null; then bad_n=$((bad_n + 1)); [ "$bad_n" -le 3 ] && bad "$label: AFR_PACE_FRAME frame=$fr after frame=$prev"; fi
        prev=$fr
        if [ "$hold" -gt $((iv + 5000 + extra)) ] 2>/dev/null || [ "$hold" -gt $((105000 + extra)) ] 2>/dev/null; then bad "$label: AFR_PACE_FRAME frame=$fr hold_us=$hold I_us=$iv"; fi
        if [ "$whys" != - ] && ! printf '%s' "$why" | grep -qE "^($whys)$"; then bad "$label: AFR_PACE_FRAME frame=$fr why=$why (allowed: $whys)"; fi
      done < <(grep -oE 'AFR_PACE_FRAME .*' "$f" || true)
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      pace=$(grep -oE 'AFR_PACE why=.*' "$f" | tail -1 || true)
      [ "$(field "$pace" releases)" = "$(field "$st" frames)" ] || bad "$label: AFR_PACE releases=$(field "$pace" releases), AFR_STATS frames=$(field "$st" frames)"
      pace_note="releases=$(field "$pace" releases) metered=$(field "$pace" w_metered) held=$(field "$pace" held) I_us=$(field "$pace" I_us) inline=$(field "$pace" w_inline) flush=$(field "$pace" w_flush) warmup=$(field "$pace" w_warmup) late=$(field "$pace" w_late) next_ready=$(field "$pace" w_next_ready) display_bound=$(field "$pace" w_display_bound) exact_a=$(field "$pace" exact_a) exact_b=$(field "$pace" exact_b) obs_b=$(field "$pace" obs_b)"
    done
    [ "$n" -gt 0 ] || bad "$label: no AFR_PACE_FRAME line"
  }
  # bench_load_start / bench_load_stop: WDB_BENCH_LOAD=<n> busy loops on the host CPUs while a sub-check runs (a machine
  # under load: 12.1 once failed so with other agents' benches running).
  load_pids=()
  bench_load_start() { local i; for ((i = 0; i < ${WDB_BENCH_LOAD:-0}; i++)); do ( while :; do :; done ) & load_pids+=($!); done; }
  bench_load_stop() { [ ${#load_pids[@]} -gt 0 ] && kill "${load_pids[@]}" 2>/dev/null; wait "${load_pids[@]}" 2>/dev/null; load_pids=(); return 0; }
  pace_metered() {
    local s note="" afr_frames=60 m=0 warm_n=0 v k eb ea ob lt nr
    bench_load_start
    for s in $afr_scenarios; do
      afr_case "pace-auto-$s" "$s" ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1
      grep -qh 'AFR_PACE_INIT .*mode=auto alternating=1 force=1' "$logs/pace-auto-$s"/layer-*.log || bad "pace-auto-$s: no AFR_PACE_INIT mode=auto alternating=1 force=1"
      pace_frames "pace-auto-$s" -
      k() { printf '%s' "$pace_note" | grep -oE "(^| )$1=[0-9]+" | cut -d= -f2; }
      v=$(k metered); eb=$(k exact_b); ea=$(k exact_a); ob=$(k obs_b); lt=$(k late); nr=$(k next_ready)
      [ "${v:-0}" -gt 0 ] && m=$((m + 1))
      # Warm (Pacer::warm, D1): 8 exact B samples, or 8 exact A samples once B was observed 8 times. A warm, forced GPU-bound
      # pacer meters every record that is neither late nor followed by a ready one: it cannot have metered nothing otherwise.
      if [ "${eb:-0}" -ge 8 ] || { [ "${ea:-0}" -ge 8 ] && [ "${ob:-0}" -ge 8 ]; }; then
        warm_n=$((warm_n + 1))
        if [ "${v:-0}" -eq 0 ] && [ $(( ${lt:-0} + ${nr:-0} )) -eq 0 ]; then bad "pace-auto-$s: warm, forced GPU-bound, nothing late or next_ready, and still no metered frame"; fi
      fi
      note="$note $s:[$pace_note]"
    done
    bench_load_stop
    # Metering needs service samples, and those need a fence the present thread finds unsignalled (P7 critique 4): when the
    # machine is so loaded that lavapipe always finishes before the thread looks (the run is CPU-bound), no scenario warms up
    # and none can meter. That is a WARN naming the cause, never a pass that proves nothing: a run in which some scenario
    # warmed up must meter (above, and here).
    if [ "$m" -eq 0 ]; then
      if [ "$warm_n" -eq 0 ]; then sub_warn=1; bad "12.1: no scenario took 8 exact service samples (a CPU-bound run, machine load?): nothing could be metered"
      else bad "12.1: no scenario metered a frame (w_metered=0 everywhere) although $warm_n warmed up"; fi
    fi
    sub_note=$note
  }
  pace_off() {
    afr_case pace-off-afr_clear afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=off
    pace_frames pace-off-afr_clear 'off|inline|flush'
    printf '%s' "$pace_note" | grep -q ' held=0 ' || bad "12.2: $pace_note (held must be 0 with WDB_AFR_PACE=off)"
    sub_note=$pace_note
  }
  pace_stall() {
    local t0 t1 ms label=pace-stall
    t0=$(date +%s%N)
    afr_run "$label" afr_clear "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1 \
      WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000
    t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_clear
    afr_assert "$label" afr_clear stall 0
    local f off_ln
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      grep -q 'AFR_OFF ' "$f" || bad "$label: no AFR_OFF"
      off_ln=$(grep -n 'AFR_OFF ' "$f" | head -1 | cut -d: -f1)
      if tail -n +"${off_ln:-1}" "$f" | grep -q 'AFR_PACE_FRAME .*why=metered'; then bad "$label: a metered frame after AFR_OFF"; fi
      grep -oE 'AFR_PACE why=.*' "$f" | tail -1 | grep -q ' mode=off ' || bad "$label: final AFR_PACE is not mode=off"
    done
    [ "$ms" -le 30000 ] || bad "$label: took ${ms} ms, bound is 30000 ms"
    sub_note="${ms} ms"
  }
  pace_aab() {
    afr_case pace-aab-afr_draw afr_draw aab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=aab WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1
    grep -qh 'AFR_PACE_INIT .*alternating=0' "$logs/pace-aab-afr_draw"/layer-*.log || bad "pace-aab-afr_draw: AFR_PACE_INIT is not alternating=0"
    pace_frames pace-aab-afr_draw 'pattern|inline|flush'
    sub_note=$pace_note
  }
  # 12.5 WDB_AFR_TRUE_DONE=1 (docs/AFR.md 19.4): the watchers start, stamp frames of both devices and stop; AFR_PACE carries td=1
  # with stamps of A and B, the default run (12.2's) carries td=0, and AFR_PACE_INIT names the knob.
  pace_truedone() {
    local label=pace-td-afr_clear f p na nb n
    afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto WDB_AFR_TRUE_DONE=1
    grep -qh 'AFR_TDONE_INIT .*state=on' "$logs/$label"/layer-*.log || bad "$label: no AFR_TDONE_INIT state=on"
    grep -qh 'AFR_PACE_INIT .* td=1' "$logs/$label"/layer-*.log || bad "$label: AFR_PACE_INIT is not td=1"
    pace_frames "$label" -
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      p=$(grep -oE 'AFR_PACE why=.*' "$f" | tail -1 || true)
      na=$(field "$p" td_n_a); nb=$(field "$p" td_n_b); n=$(field "$p" td_n)
      [ "$(field "$p" td)" = 1 ] || bad "$label: final AFR_PACE has no td=1"
      [ "${na:-0}" -gt 0 ] && [ "${nb:-0}" -gt 0 ] || bad "$label: td_n_a=$na td_n_b=$nb (both devices must be stamped)"
      sub_note="td_n_a=$na td_n_b=$nb td_n=$n td_miss_a=$(field "$p" td_miss_a) td_miss_b=$(field "$p" td_miss_b) td_alt_pm=$(field "$p" td_alt_pm) td_svc_a_us_p50=$(field "$p" td_svc_a_us_p50)"
    done
    for f in "$logs/pace-off-afr_clear"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      grep -oE 'AFR_PACE why=.*' "$f" | tail -1 | grep -q ' td=0' || bad "pace-off-afr_clear: the default AFR_PACE line is not td=0"
      if grep -q 'AFR_TDONE' "$f"; then bad "pace-off-afr_clear: an AFR_TDONE line with the knob off"; fi
    done
  }
  # 12.6 ruling 59 (docs/AFR.md 19.5): WDB_AFR_SCREEN=1 on a driver without present_wait measures with the release time
  # (AFR_SCREEN_OFF ... fallback=release, AFR_SCREEN src=release) and the judder fields count frames of both devices; the
  # setting WDB_AFR_PHASE_MODE=space reaches AFR_PACE_INIT (its old test name is unit-tested).
  pace_judder() {
    local label=pace-judder-afr_clear f l
    afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto WDB_AFR_SCREEN=1 WDB_AFR_PHASE=half WDB_AFR_PHASE_MODE=space
    grep -qh 'AFR_SCREEN_OFF .*reason=no_extension fallback=release' "$logs/$label"/layer-*.log || bad "$label: no AFR_SCREEN_OFF reason=no_extension fallback=release"
    grep -qh 'AFR_PACE_INIT .* phase_mode=space' "$logs/$label"/layer-*.log || bad "$label: AFR_PACE_INIT is not phase_mode=space"
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      l=$(grep -oE 'AFR_SCREEN why=destroy.*' "$f" | tail -1 || true)
      [ "$(field "$l" src)" = release ] || bad "$label: final AFR_SCREEN is not src=release: $l"
      [ "$(field "$l" anim_n)" -gt 0 ] 2>/dev/null || bad "$label: anim_n=$(field "$l" anim_n) (no animation error measured)"
      [ "$(field "$l" lat_a_n)" -gt 0 ] 2>/dev/null && [ "$(field "$l" lat_b_n)" -gt 0 ] 2>/dev/null ||
        bad "$label: lat_a_n=$(field "$l" lat_a_n) lat_b_n=$(field "$l" lat_b_n) (both devices must have a latency)"
      sub_note="released=$(field "$l" released) anim_n=$(field "$l" anim_n) anim_err_us_p95=$(field "$l" anim_err_us_p95) lat_a_n=$(field "$l" lat_a_n) lat_b_n=$(field "$l" lat_b_n) start_alt_pm=$(field "$l" start_alt_pm)"
    done
  }
  step12() {
    run_sub 12.1 "pacer: owner ab, forced GPU-bound, every afr scenario" pace_metered
    run_sub 12.2 "pacer: WDB_AFR_PACE=off" pace_off
    run_sub 12.3 "pacer: B stall, AFR off ends the holds" pace_stall
    run_sub 12.4 "pacer: pattern aab is not paced" pace_aab
    run_sub 12.5 "true completion times: WDB_AFR_TRUE_DONE=1 stamps both devices (td=0 by default)" pace_truedone
    run_sub 12.6 "judder: WDB_AFR_SCREEN=1 without present_wait measures with the release (src=release, anim_n > 0)" pace_judder
  }

  # ---- 17: the present lane, wave 2 (DECISIONS 24, 25, 28, 29; docs/AFR.md 12.7) --------------------------------------------
  have_vvl() { [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; }
  # Validation runs (steps 17 and 18): VVL with synchronisation validation below WDB, as the loader orders an implicit layer and
  # one named in VK_INSTANCE_LAYERS, with VK_LAYER_WDB_sync_trace between them (scripts/sanitize/sync_trace_layer.cpp: the call
  # sequence VVL validates). vvl_env <label> sets venv; the messages go to $logs/<label>/vvl.txt (duplicate limit off).
  trace_dir=$B/sync_trace
  build_trace_layer() {
    [ -f "$trace_dir/libVkLayer_wdb_sync_trace.so" ] && [ "$trace_dir/libVkLayer_wdb_sync_trace.so" -nt scripts/sanitize/sync_trace_layer.cpp ] && return 0
    mkdir -p "$trace_dir"
    to 300 g++ -O1 -shared -fPIC -fvisibility=hidden -I third_party/Vulkan-Headers/include scripts/sanitize/sync_trace_layer.cpp \
      -o "$trace_dir/libVkLayer_wdb_sync_trace.so" || { bad "the trace layer (scripts/sanitize/sync_trace_layer.cpp) does not build"; return 1; }
    printf '{"file_format_version":"1.1.2","layer":{"name":"VK_LAYER_WDB_sync_trace","type":"GLOBAL","library_path":"%s","api_version":"1.4.309","implementation_version":"1","description":"WDB bench: the calls between WDB and the validation layer"}}\n' \
      "$trace_dir/libVkLayer_wdb_sync_trace.so" >"$trace_dir/VkLayer_wdb_sync_trace.json"
  }
  vvl_env() {  # <label>
    build_trace_layer
    mkdir -p "$logs/$1"
    venv=("VK_LAYER_PATH=$trace_dir:/usr/share/vulkan/explicit_layer.d" VK_INSTANCE_LAYERS=VK_LAYER_WDB_sync_trace:VK_LAYER_KHRONOS_validation
          VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT VK_LAYER_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG
          VK_LAYER_REPORT_FLAGS=error,warn VK_LAYER_ENABLE_MESSAGE_LIMIT=false "VK_LAYER_LOG_FILENAME=$logs/$1/vvl.txt"
          "WDB_SYNC_TRACE=$logs/$1/sync-trace.txt")
  }
  # 17.1 (ruling 28; sanitizer-findings.md finding 1): a failed handover, or a frame A skipped and nobody handed over, is
  # presented with A's image put into PRESENT_SRC_KHR by a layer submit, at depth 0 (Stage 2a, inline) and at depth 2
  # (deferred). Before the fix the validation layer reported VUID-VkPresentInfoKHR-pImageIndices-01430 (UNDEFINED) here.
  stale_layout() {
    have_vvl || { bad "vulkan-validationlayers is not installed"; return 0; }
    local d p x label f note=""
    for d in 0 2; do
      for p in ab b; do
        for x in on off; do
          label=stale-d$d-$p-x$x
          vvl_env "$label"
          afr_run "$label" afr_draw "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p WDB_AFR_DEPTH=$d WDB_AFR_XFER=$x WDB_TEST_B_STALL=handover \
            WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 WDB_LOG_LEVEL=debug "${venv[@]}"
          f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
          if grep -q 'pImageIndices-01430' "$logs/$label/vvl.txt" "$logs/$label/stdout.txt"; then bad "$label: an image presented in the wrong layout (VUID-VkPresentInfoKHR-pImageIndices-01430)"; fi
          if [ "$d" = 0 ]; then
            grep -q '^DIAG vvl_loaded=1' "$logs/$label/stdout.txt" || bad "$label: the validation layer is not loaded"
            assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_draw  # depth 0: no validation message at all
          else
            # depth 2: the documented exceptions only (17.2), the scenario otherwise passes
            case "$(grep -E '^SMOKE scenario=afr_draw ' "$logs/$label/stdout.txt" | head -1)" in
              *"result=pass "*|*"validation error(s) with the Khronos validation layer loaded"*) ;;
              *) bad "$label: $(grep -E '^SMOKE scenario=afr_draw ' "$logs/$label/stdout.txt" | head -1)" ;;
            esac
          fi
          vvl_judge "$label"
          [ -n "$f" ] && { grep -q 'AFR_DROP .*shown=stale' "$f" || bad "$label: no AFR_DROP (the stale frame was not shown as stale)"; }
          note="$note $label:$(grep -ohE 'AFR_DROP [^ ]+ [^ ]+ [^ ]+ reason=[a-z_]+' "$f" 2>/dev/null | head -1 | grep -oE 'reason=[a-z_]+')"
        done
      done
    done
    # The negative control: without the transition (WDB_TEST_AFR_STALE_OFF=1) the validation layer must report the layout.
    label=stale-control
    afr_run "$label" afr_draw "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b WDB_AFR_DEPTH=0 WDB_AFR_XFER=off WDB_TEST_B_STALL=handover \
      WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 WDB_TEST_AFR_STALE_OFF=1 VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
    grep -q 'pImageIndices-01430' "$logs/$label/stdout.txt" || bad "$label: no VUID-VkPresentInfoKHR-pImageIndices-01430 without the fix: 17.1 proves nothing"
    sub_note="$note control:$(grep -c 'pImageIndices-01430' "$logs/$label/stdout.txt") x 01430 without the fix"
  }
  # 17.5 (ruling 28, deferred): the present thread's copy-in of a B frame cannot be recorded (WDB_TEST_AFR_COPYIN_FAIL=1). A
  # skipped the frame's render work, so the record turns stale and the stale barrier goes instead of a bare wait on fwd.
  copyin_fail() {
    have_vvl || { bad "vulkan-validationlayers is not installed"; return 0; }
    local label=copyin-fail f
    vvl_env "$label"
    afr_run "$label" afr_draw "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b WDB_AFR_DEPTH=2 WDB_TEST_AFR_COPYIN_FAIL=1 WDB_LOG_LEVEL=debug "${venv[@]}"
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "$label: no layer log with AFR_SWAPCHAIN"; return 0; }
    if grep -q 'pImageIndices-01430' "$logs/$label/vvl.txt" "$logs/$label/stdout.txt"; then bad "$label: an image presented in the wrong layout (VUID-VkPresentInfoKHR-pImageIndices-01430)"; fi
    grep -q 'AFR_HANDOVER fail step=present_thread_copy_in ' "$f" || bad "$label: no AFR_HANDOVER fail step=present_thread_copy_in"
    grep -q 'AFR_DROP .*reason=copy_in shown=stale' "$f" || bad "$label: no AFR_DROP reason=copy_in (the frame was not shown stale)"
    if grep -q 'AFR_HANDOVER fail step=present_thread_submit ' "$f"; then bad "$label: the stale barrier's submit failed too (presented on fwd alone)"; fi
    case "$(grep -E '^SMOKE scenario=afr_draw ' "$logs/$label/stdout.txt" | head -1)" in
      *"result=pass "*|*"validation error(s) with the Khronos validation layer loaded"*) ;;
      *) bad "$label: $(grep -E '^SMOKE scenario=afr_draw ' "$logs/$label/stdout.txt" | head -1)" ;;
    esac
    vvl_judge "$label"
    sub_note="$vvl_note stale=$(grep -c 'AFR_DROP .*reason=copy_in' "$f")"
  }
  # 17.2 (ruling 29): the validation layer with synchronisation validation at depth 2. Every message is judged by
  # scripts/sanitize/vvl_check.py against scripts/sanitize/vvl-exceptions.tsv, the one list of documented exceptions that the
  # sanitizer bench's step 3 uses too (docs/SANITIZE.md 4.1; evidence: docs/stage2b/background/sanitizer-findings.md section 7):
  # VX1 MissingAcquireWait and VX2 WRITE_AFTER_PRESENT, each allowed only with a deferred present in the run and only when the
  # run's call trace (VK_LAYER_WDB_sync_trace, between WDB and VVL) proves the acquire was waited (VX1) / the write or present is
  # ordered after its acquire (VX2). Every other message, and a listed one whose condition fails, fails the sub-check.
  vvl_judge() {  # <label>: sets vvl_note
    local label=$1 dir=$logs/$1 out
    grep -q '^DIAG vvl_loaded=1' "$dir/stdout.txt" || bad "$label: the validation layer is not loaded"
    [ -s "$dir/sync-trace.txt" ] || bad "$label: no call trace (VK_LAYER_WDB_sync_trace not loaded)"
    out=$(python3 scripts/sanitize/vvl_check.py --vvl "$dir/vvl.txt" --trace "$dir/sync-trace.txt" --layer-logs "$dir" \
      --exceptions scripts/sanitize/vvl-exceptions.tsv --label "$label") || {
      printf '%s\n' "$out" | grep -E '^VVL_(MSG .*class=unexplained|CHAIN_FAIL)' | head -5 | cut -c1-300
      bad "$label: validation message(s) outside the documented exceptions (above)"
    }
    vvl_note="$(printf '%s\n' "$out" | grep -oE 'id=[^ ]+ n=[0-9]+ class=exception:[A-Z0-9]+' | sed -E 's/id=[^ ]+ n=([0-9]+) class=exception:([A-Z0-9]+)/\2=\1/' | tr '\n' ' ')"
    vvl_note="${vvl_note:-none}"
  }
  # 17.8: the end-to-end negative controls (docs/SANITIZE.md 4.2), as the sanitizer bench's 3.9. WDB_TEST_AFR_BREAK (test
  # only) makes one real ordering fault of the layer's own; vvl_check.py --expect-fault must reject its message by name (the
  # ID unexplained, none of it excepted). A fault absorbed under the documented exceptions, or not reported, fails.
  break_controls() {
    have_vvl || { bad "vulkan-validationlayers is not installed"; return 0; }
    local k want label dir f out note=""
    for k in copyin_no_wait write_after_present present_no_acquire_wait; do
      case $k in
        present_no_acquire_wait) want=UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait ;;
        copyin_no_wait) want=SYNC-HAZARD-WRITE-AFTER-PRESENT,VVL_CHAIN_FAIL ;;  # on one queue VVL 1.4.309 orders it by submission
        *) want=SYNC-HAZARD-WRITE-AFTER-PRESENT ;;
      esac
      label=vvl-break-$k
      dir=$logs/$label
      vvl_env "$label"
      afr_run "$label" afr_draw "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_AFR_BREAK=$k WDB_LOG_LEVEL=debug "${venv[@]}"
      f=$(grep -l "AFR_TEST_BREAK kind=$k " "$dir"/layer-*.log 2>/dev/null | head -1)
      [ -n "$f" ] || { bad "$label: no AFR_TEST_BREAK kind=$k (the fault was not made)"; continue; }
      out=$(python3 scripts/sanitize/vvl_check.py --vvl "$dir/vvl.txt" --trace "$dir/sync-trace.txt" --layer-logs "$dir" \
        --exceptions scripts/sanitize/vvl-exceptions.tsv --label "$label" --expect-fault "$want") || bad "$label: the checker did not reject the deliberate fault by name"
      printf '%s\n' "$out" | grep -E '^VVL_(CHAIN_FAIL|FAULT)' | head -4 | cut -c1-300
      note="$note $k:$(printf '%s\n' "$out" | grep -oE 'verdict=[a-z]+' | cut -d= -f2)"
    done
    sub_note=$note
  }
  vvl_depth2() {
    have_vvl || { bad "vulkan-validationlayers is not installed"; return 0; }
    local p s label note="" rc_note
    for p in ab b; do
      for s in $afr_scenarios $afr_xfer_scenarios; do
        label=vvl-d2-$p-$s
        local envx=("${afr_env[@]}"); case " $afr_xfer_scenarios " in *" $s "*) envx=("${xfer_env[@]}") ;; esac
        vvl_env "$label"
        afr_run "$label" "$s" "${envx[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p WDB_AFR_DEPTH=2 WDB_LOG_LEVEL=debug "${venv[@]}"
        # the scenario itself (pixels, self-check) must pass; its only failure reason may be the counted validation errors
        rc_note=$(grep -E "^SMOKE scenario=$s " "$logs/$label/stdout.txt" | head -1)
        case "$rc_note" in *"result=pass "*|*"validation error(s) with the Khronos validation layer loaded"*) ;; *) bad "$label: $rc_note" ;; esac
        vvl_judge "$label"
        note="$note $p/$s:[$vvl_note]"
      done
    done
    sub_note=$note
  }
  # 17.3 (ruling 25): AFR_LAT next to AFR_STATS, the polled fences (queue time measured, not blind), A's work seen complete.
  lat_lines() {
    local label=lat-afr_inflight f lat gate
    afr_case "$label" afr_inflight ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_AFR_PT_DELAY_MS=15
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    lat=$(grep -oE 'AFR_LAT why=.*' "$f" | tail -1); gate=$(grep -oE 'AFR_GATE why=.*' "$f" | tail -1)
    [ -n "$lat" ] || { bad "$label: no AFR_LAT line"; return 0; }
    grep -q 'AFR_INIT .* latency=off latency_site=auto' "$f" || bad "$label: AFR_INIT does not say latency=off latency_site=auto"
    [ "$(field "$lat" rec_b)" -gt 0 ] 2>/dev/null || bad "$label: AFR_LAT rec_b=$(field "$lat" rec_b)"
    [ "$(field "$lat" blind_b)" -lt "$(field "$lat" rec_b)" ] 2>/dev/null || bad "$label: every B frame blind (blind_b=$(field "$lat" blind_b) rec_b=$(field "$lat" rec_b)): the polling does not work"
    # The delayed present thread holds the head 15 ms; a finished record behind it must show that wait as queue (on lavapipe the
    # A records do: B's copy-out finishes later, behind A's work on the same CPU device).
    [ $(( $(field "$lat" queue_a_us_avg) + $(field "$lat" queue_b_us_avg) )) -gt 1000 ] 2>/dev/null || bad "$label: queue_a/b_us_avg=$(field "$lat" queue_a_us_avg)/$(field "$lat" queue_b_us_avg) with a delayed present thread (the queue time is not measured)"
    [ "$(field "$lat" k2img_b_us_p50)" -gt 0 ] 2>/dev/null || bad "$label: k2img_b_us_p50=0 (A's work for the image never seen complete)"
    # site_why=no_frame_end: auto would take the token site only on a confident frame-end detection, which does not run with the gate off
    case " $gate " in *" mode=off site=none "*" site_why=no_frame_end "*" fend=none "*) ;; *) bad "$label: AFR_GATE is not mode=off site=none site_why=no_frame_end fend=none: $(printf '%s' "$gate" | cut -c1-120)" ;; esac
    [ "$(field "$gate" decisions)" = 0 ] || bad "$label: the gate decided with WDB_AFR_LATENCY at its default"
    grep -q 'AFR_PACE why=.* img_n=[1-9]' "$f" || bad "$label: AFR_PACE img_n=0 (the pacer's image-complete intervals, D2)"
    sub_note="rec_a=$(field "$lat" rec_a) rec_b=$(field "$lat" rec_b) blind_b=$(field "$lat" blind_b) queue_a_us_avg=$(field "$lat" queue_a_us_avg) queue_b_us_avg=$(field "$lat" queue_b_us_avg) post_b_us_avg=$(field "$lat" post_b_us_avg) k2img_b_us_p50=$(field "$lat" k2img_b_us_p50) post_lost=$(field "$lat" post_lost)"
  }
  # 17.4 (ruling 25): the gate at its present site, only as an explicit opt-in. lavapipe proves bounds and ordering only: the site
  # becomes present after the probe's 64 presents, every delay <= 20 ms, the pixels stay right, nothing hangs.
  gate_present() {
    local label=gate-afr_clear f g afr_frames=120
    afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_AFR_LATENCY_SITE=present WDB_TEST_PACE_FORCE=1
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    g=$(grep -oE 'AFR_GATE why=.*' "$f" | tail -1)
    case " $g " in *" mode=ultra site=present "*" site_why=probe_ok "*) ;; *) bad "$label: AFR_GATE is not mode=ultra site=present site_why=probe_ok: $(printf '%s' "$g" | cut -c1-160)" ;; esac
    [ "$(field "$g" decisions)" -gt 0 ] 2>/dev/null || bad "$label: the gate made no decision"
    [ "$(field "$g" delay_us_max)" -le 20000 ] 2>/dev/null || bad "$label: delay_us_max=$(field "$g" delay_us_max) above the 20 ms cap"
    sub_note="decisions=$(field "$g" decisions) gated=$(field "$g" gated) delay_us_max=$(field "$g" delay_us_max) w_no_queue=$(field "$g" w_no_queue) w_warmup=$(field "$g" w_warmup)"
  }
  # 17.6 (ruling 25, P8 token site): wdb_smoke --token waits at the top of each frame on a timeline an empty batch signals right
  # before each present. With WDB_AFR_LATENCY_SITE=token the recon's frame-end detection runs alone (no AFR_DEP line), finds that
  # timeline (shape pre, waited on by the presenting thread), the gate learns the lead (afr_deep: depth 3, the wait for frame k - 3
  # lets frame k start, L = 2 from the value k - 2) and decides at the wait. lavapipe proves wiring and bounds only.
  gate_token() {
    local label=gate-token-afr_deep f g gl afr_frames=120 afr_smoke_extra=(--token)
    # WDB_AFR_DEPSYNC=off (ruling 54): the detection running alone, without the recon the default auto turns on
    afr_case "$label" afr_deep ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_AFR_LATENCY_SITE=token WDB_TEST_PACE_FORCE=1 WDB_AFR_DEPSYNC=off
    grep -q '^AFR_TOKEN scenario=afr_deep depth=3' "$logs/$label/stdout.txt" || bad "$label: wdb_smoke did not run the token loop (no AFR_TOKEN line)"
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    g=$(grep -oE 'AFR_GATE why=.* site=token .*' "$f" | tail -1); gl=$(grep -oE 'AFR_GATE why=.*' "$f" | tail -1)
    [ -n "$g" ] || { bad "$label: no AFR_GATE line with site=token: $(printf '%s' "$gl" | cut -c1-200)"; return 0; }
    case " $g " in *" site_why=token_knob "*" fend=found fend_cand=1 fend_waiter=same "*) ;; *) bad "$label: AFR_GATE is not site_why=token_knob fend=found fend_cand=1 fend_waiter=same: $(printf '%s' "$g" | grep -oE 'site_why=.*')" ;; esac
    [ "$(field "$g" token_L)" = 2 ] || bad "$label: token_L=$(field "$g" token_L), expected 2 (depth 3)"
    [ "$(field "$gl" token_waits)" -gt 60 ] 2>/dev/null || bad "$label: token_waits=$(field "$gl" token_waits)"
    [ "$(field "$gl" token_warmup)" = 8 ] || bad "$label: token_warmup=$(field "$gl" token_warmup), expected 8 (TokenMap::kSamples)"
    [ "$(field "$gl" decisions)" -gt 0 ] 2>/dev/null || bad "$label: the gate made no decision at the token site"
    [ "$(field "$gl" delay_us_max)" -le 20000 ] 2>/dev/null || bad "$label: delay_us_max=$(field "$gl" delay_us_max) above the 20 ms cap"
    if grep -qE 'AFR_DEP(_INIT|_FEND|_TOTAL)? ' "$f"; then bad "$label: an AFR_DEP line without WDB_AFR_REPORT (the detection must run silently)"; fi
    sub_note="decisions=$(field "$gl" decisions) gated=$(field "$gl" gated) delay_us_max=$(field "$gl" delay_us_max) w_no_queue=$(field "$gl" w_no_queue) token_waits=$(field "$gl" token_waits) token_held=$(field "$gl" token_held) token_L=$(field "$g" token_L)"
  }
  # 17.7: auto with the gate on takes the token site only on a confident detection; the smoke's waiter is the presenting thread
  # (a frame loop and a render thread look alike), so auto refuses it (waiter_presents) and the gate decides nothing.
  gate_token_auto() {
    local label=gate-token-auto f gl afr_frames=120 afr_smoke_extra=(--token)
    afr_case "$label" afr_deep ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_TEST_PACE_FORCE=1 WDB_AFR_DEPSYNC=off
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
    gl=$(grep -oE 'AFR_GATE why=.*' "$f" | tail -1)
    case " $gl " in *" site=none "*" site_why=waiter_presents "*" fend=found "*" fend_waiter=same "*) ;; *) bad "$label: AFR_GATE is not site=none site_why=waiter_presents fend=found fend_waiter=same: $(printf '%s' "$gl" | grep -oE ' site=[a-z]+|site_why=.*' | tr '\n' ' ')" ;; esac
    [ "$(field "$gl" decisions)" = 0 ] || bad "$label: the gate decided $(field "$gl" decisions) times under auto without a confident detection"
    grep -q 'AFR_INIT .* latency=ultra latency_site=auto' "$f" || bad "$label: AFR_INIT does not say latency=ultra latency_site=auto"
    sub_note="site_why=$(field "$gl" site_why) token_waits=$(field "$gl" token_waits) fend_waits=$(field "$gl" fend_waits)"
  }
  # 17.9: the gated run to its end, many times (the RTX 5080 teardown crash: the application destroyed its acquire semaphores
  # after waiting only for its fences while the present thread was still inside the real vkQueuePresentKHR). Every run must
  # pass; the final AFR_STATS carries drains_destroy (semaphore / fence destroys that drained the queued records first).
  gate_loop() {
    local i label f st n=0 dd=0 cfg afr_frames=96  # past the site probe's 64 presents: the gate decides
    for i in $(seq 1 "${WDB_GATE_LOOPS:-3}"); do
      for cfg in ultra low ultra3; do
        label=gateloop-$cfg-$i
        case $cfg in
          ultra) afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_AFR_LATENCY_SITE=present ;;
          low) afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=low WDB_AFR_LATENCY_SITE=present ;;
          ultra3) afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_AFR_LATENCY_SITE=present WDB_AFR_DEPTH=3 ;;
        esac
        f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log | head -1)
        st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
        case " $st " in *" drains_destroy="*) ;; *) bad "$label: the final AFR_STATS has no drains_destroy field" ;; esac
        dd=$((dd + $(field "$st" drains_destroy || echo 0)))
        n=$((n + 1))
      done
    done
    sub_note="runs=$n drains_destroy_total=$dd"
  }
  step17() {
    run_sub 17.1 "ruling 28: a stale frame is transitioned to PRESENT_SRC_KHR (validation layer), depth 0 and 2" stale_layout
    run_sub 17.2 "ruling 29: validation + sync validation at depth 2, documented exceptions only" vvl_depth2
    run_sub 17.3 "frame-age accounting: AFR_LAT, polled fences" lat_lines
    run_sub 17.4 "the frame-start gate at its present site (opt-in)" gate_present
    run_sub 17.5 "ruling 28 on the deferred path: a failed copy-in is presented stale, never UNDEFINED" copyin_fail
    run_sub 17.6 "the frame-start gate at its token site (WDB_AFR_LATENCY_SITE=token, wdb_smoke --token)" gate_token
    run_sub 17.7 "auto refuses the token site without a confident detection" gate_token_auto
    run_sub 17.8 "negative controls: three deliberate faults rejected by name (WDB_TEST_AFR_BREAK)" break_controls
    run_sub 17.9 "the gated run to its end, ultra / low / depth 3, ${WDB_GATE_LOOPS:-3} times each (teardown drains)" gate_loop
  }

  # ---- 18: P9, the layer's own present queue (DECISIONS 22, 23; docs/AFR.md 12.8) ---------------------------------------------
  # lavapipe has one queue family with one queue, so the own queue of another family cannot run here. The stand-in
  # WDB_TEST_AFR_OWN_SAME_FAMILY=1 lets WDB_AFR_PRESENT_QUEUE=own take a queue of the present family (a second one when the
  # driver has one, else the application's own, shared under its A-queue mutex): the deferred records then run the own-queue
  # code (A's work submitted before the pacer's hold, the frame ready at its fence, the present on that queue, ruling 23).
  # That the queue runs beside the game's graphics queue, and the sharing edit, need the real machine (the kit's step pair).
  own_log() {  # <label>: the scenario's layer log in own_f, its AFR_INIT / final AFR_STATS / AFR_LAT in own_init / own_st / own_lat
    own_f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$1"/layer-*.log 2>/dev/null | head -1)
    own_init=$(grep -h 'AFR_INIT ' "$own_f" 2>/dev/null | head -1); own_st=$(grep -h 'AFR_STATS ' "$own_f" 2>/dev/null | tail -1)
    own_lat=$(grep -oE 'AFR_LAT why=.*' "$own_f" 2>/dev/null | tail -1)
  }
  own_default() {  # 18.1: the default knob (auto) is app on lavapipe (ruling 46: own on RADV only): nothing requested
    local label=own-auto
    afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    own_log "$label"
    case " $own_init " in *" present_queue=app present_queue_knob=auto present_family=- present_index=- present_how=- present_queue_why=auto_driver_unmeasured "*) ;;
      *) bad "$label: AFR_INIT does not say present_queue=app knob=auto why=auto_driver_unmeasured (lavapipe: ruling 46): $(printf '%s' "$own_init" | grep -oE 'present_queue=.*')" ;; esac
    [ "$(field "$own_st" present_queue)" = app ] && [ "$(field "$own_st" presents_own)" = 0 ] && [ "$(field "$own_st" own_fallbacks)" = 0 ] ||
      bad "$label: AFR_STATS present_queue=$(field "$own_st" present_queue) presents_own=$(field "$own_st" presents_own) own_fallbacks=$(field "$own_st" own_fallbacks)"
    grep -q 'AFR_SWAPCHAIN .* present_queue=app sharing_edit=none present_queue_why=-' "$own_f" || bad "$label: AFR_SWAPCHAIN is not present_queue=app sharing_edit=none"
    if grep -q 'AFR_PRESENT_QUEUE ' "$own_f"; then bad "$label: an AFR_PRESENT_QUEUE line at the default"; fi
    if grep -q 'AFR_PRESENT .*queue=own' "$own_f"; then bad "$label: a record presented on the own queue at the default"; fi
    sub_note="$(printf '%s' "$own_init" | grep -oE 'present_queue=[a-z]+ present_queue_knob=[a-z]+') why=$(field "$own_init" present_queue_why)"
  }
  own_unavailable() {  # 18.2: own on a driver without a second family: one WARN, the application's queue
    local label=own-noqueue n
    afr_case "$label" afr_clear ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PRESENT_QUEUE=own
    own_log "$label"
    n=$(grep -c 'AFR_PRESENT_QUEUE dev=D[0-9]* fallback=app why=no_second_family' "$own_f" || true)
    [ "$n" -eq 1 ] || bad "$label: $n AFR_PRESENT_QUEUE fallback=app why=no_second_family lines, expected 1"
    [ "$(field "$own_init" present_queue)" = app ] && [ "$(field "$own_init" present_queue_knob)" = own ] && [ "$(field "$own_init" present_queue_why)" = no_second_family ] ||
      bad "$label: AFR_INIT $(printf '%s' "$own_init" | grep -oE 'present_queue=.*')"
    [ "$(field "$own_st" presents_own)" = 0 ] || bad "$label: presents_own=$(field "$own_st" presents_own)"
    sub_note="$(grep -ohE 'AFR_PRESENT_QUEUE .* why=[a-z_]+' "$own_f" | head -1 | cut -c1-100)"
  }
  # own_assert <label> <depth>: the stand-in's records all went to the own queue, and with ruling 23's order A's work for the
  # image is complete at the release (AFR_LAT post 0 for every record that had A work).
  own_assert() {
    local label=$1 dfr db da po
    own_log "$label"
    case "$(field "$own_init" present_how)" in shared|extra_index) ;; *) bad "$label: AFR_INIT present_how=$(field "$own_init" present_how)" ;; esac
    [ "$(field "$own_init" present_queue)" = own ] && [ "$(field "$own_init" present_family)" = 0 ] && [ "$(field "$own_init" present_queue_why)" = ok ] ||
      bad "$label: AFR_INIT $(printf '%s' "$own_init" | grep -oE 'present_queue=.*')"
    grep -q 'AFR_SWAPCHAIN .* present_queue=own sharing_edit=none present_queue_why=ok' "$own_f" || bad "$label: AFR_SWAPCHAIN is not present_queue=own (same family: no sharing edit)"
    db=$(field "$own_st" presents_deferred_b); da=$(field "$own_st" presents_deferred_a); dfr=$(field "$own_st" presents_own)
    [ "$dfr" -gt 0 ] 2>/dev/null && [ "$dfr" -eq $((db + da)) ] || bad "$label: presents_own=$dfr, deferred b+a=$db+$da"
    [ "$(field "$own_st" own_fallbacks)" = 0 ] || bad "$label: own_fallbacks=$(field "$own_st" own_fallbacks)"
    [ "$(field "$own_st" present_queue)" = own ] || bad "$label: AFR_STATS present_queue=$(field "$own_st" present_queue)"
    if grep -E 'AFR_PRESENT frame=.* seq=[1-9]' "$own_f" | grep -qv ' queue=own'; then bad "$label: a deferred record presented on the application's queue"; fi
    if grep -q 'AFR_PRESENT_QUEUE ' "$own_f"; then bad "$label: $(grep -h 'AFR_PRESENT_QUEUE ' "$own_f" | head -1 | cut -c1-140)"; fi
    po=$(field "$own_lat" post_b_us_p99)
    [ -z "$own_lat" ] || [ "${po:-0}" = 0 ] || bad "$label: AFR_LAT post_b_us_p99=$po: A's work for a B image finished after its release (ruling 23's order not kept)"
    sub_note="how=$(field "$own_init" present_how) own=$dfr b=$db a=$da copyin_us_p50/p99=$(field "$own_st" own_copyin_us_p50)/$(field "$own_st" own_copyin_us_p99) post_b_us_p99=${po:--}"
  }
  own_standin() {  # 18.3: every afr scenario, patterns ab and b, depth 2, on the stand-in
    local p sc note=""
    for p in ab b; do
      for sc in $afr_scenarios; do
        dcase "own-$p-$sc" "$sc" "$p" 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p WDB_AFR_PRESENT_QUEUE=own WDB_TEST_AFR_OWN_SAME_FAMILY=1
        own_assert "own-$p-$sc"
        note="$note $p/$sc:[$sub_note]"
      done
    done
    sub_note=${note# }
  }
  own_pace() {  # 18.4: ruling 23 with the pacer holding (forced GPU-bound) and a delayed present thread: order and bounds
    local label=own-pace-afr_inflight afr_frames=60
    afr_case "$label" afr_inflight ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1 WDB_TEST_AFR_PT_DELAY_MS=10       WDB_AFR_PRESENT_QUEUE=own WDB_TEST_AFR_OWN_SAME_FAMILY=1
    pace_extra_us=10000 pace_frames "$label" -  # the 10 ms present-thread delay is inside hold_us
    own_assert "$label"
    sub_note="$sub_note $pace_note"
  }
  own_drains() {  # 18.5: the drain points (recreate, destroy, queue / device wait-idle) with records on the own queue
    local sc note="" afr_frames=40
    for sc in afr_recreate afr_idle afr_acquire; do
      dcase "own-drain-$sc" "$sc" ab 2 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_AFR_PT_DELAY_MS=20 WDB_AFR_PRESENT_QUEUE=own WDB_TEST_AFR_OWN_SAME_FAMILY=1
      own_assert "own-drain-$sc"
      note="$note $sc:[$(grep -ohE 'AFR_DRAIN why=[a-z_]+ records=[1-9]' "$logs/own-drain-$sc"/layer-*.log | sort | uniq -c | awk '{print $3 "x" $1}' | tr '
' ' ')]"
    done
    sub_note=$note
  }
  own_vvl() {  # 18.6: validation + sync validation at depth 2 on the stand-in: the documented exceptions only (vvl_judge)
    have_vvl || { bad "vulkan-validationlayers is not installed"; return 0; }
    local p sc label note="" rc_note
    for p in ab b; do
      for sc in afr_clear afr_draw; do
        label=own-vvl-$p-$sc
        vvl_env "$label"
        afr_run "$label" "$sc" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p WDB_AFR_DEPTH=2 WDB_AFR_PRESENT_QUEUE=own WDB_TEST_AFR_OWN_SAME_FAMILY=1 \
          "${venv[@]}"
        rc_note=$(grep -E "^SMOKE scenario=$sc " "$logs/$label/stdout.txt" | head -1)
        case "$rc_note" in *"result=pass "*|*"validation error(s) with the Khronos validation layer loaded"*) ;; *) bad "$label: $rc_note" ;; esac
        vvl_judge "$label"
        own_log "$label"
        [ "$(field "$own_st" presents_own)" -gt 0 ] 2>/dev/null || bad "$label: presents_own=$(field "$own_st" presents_own)"
        note="$note $p/$sc:[$vvl_note own=$(field "$own_st" presents_own)]"
      done
    done
    sub_note=$note
  }
  step18() {
    run_sub 18.1 "own queue: the default (auto) behaves as app" own_default
    run_sub 18.2 "own queue: =own without a second family falls back with one WARN" own_unavailable
    run_sub 18.3 "own queue: the same-family stand-in, every afr scenario, ab and b" own_standin
    run_sub 18.4 "own queue: ruling 23's order with the pacer holding" own_pace
    run_sub 18.5 "own queue: the drain points" own_drains
    run_sub 18.6 "own queue: validation at depth 2" own_vvl
  }

  # ---- step 19: Stage 2b P6, dependency synchronisation (first cut) ----------------------------------------------------------
  dsync_prof=/tmp/wdb-dsync.prof
  printf 'version 1\n# every colour attachment the scenario creates (its history images)\nimage usage_has=color_attachment policy=transfer\n' >"$dsync_prof"
  # dsync_px <layer log> <stdout> <scenario> [first frame]: AFR_FRAME owner=b against AFR_EXPECT with one count per channel
  # (afr-dep-baseline.sh); frames before [first frame] (default 0) are not checked.
  dsync_px() {
    awk -v scen="$3" -v tol=1 -v first="${4:-0}" '
      function hx(c) { return index("0123456789abcdef", c) - 1 }
      function close8(a, b,   i, d) { for (i = 1; i <= 7; i += 2) { d = hx(substr(a, i, 1)) * 16 + hx(substr(a, i + 1, 1)) - hx(substr(b, i, 1)) * 16 - hx(substr(b, i + 1, 1)); if (d > tol || d < -tol) return 0 } return 1 }
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function same(got, want) { got = norm(got); return length(got) == 8 && (close8(got, want) || close8(got, rev(want))) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT / && kv($0, "scenario") == scen) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        f = kv($0, "frame") + 0; if (f < first) next; checked++
        if (!(f in e0) || !same(kv($0, "px0"), e0[f]) || !same(kv($0, "pxc"), ec[f])) { bad++; if (shown++ < 3) print "  px mismatch: frame " f ": px0=" kv($0, "px0") " pxc=" kv($0, "pxc") " expected " e0[f] " " ec[f] }
      }
      END { printf "checked=%d bad=%d\n", checked, bad }' "$2" "$1"
  }
  # The rule WDB_TEST_DEPSYNC_RULE=auto (the default) means: dsync::kAutoRule, exact since ruling 56 (conservative before; the
  # default-rule checks of 19.5-19.14 and 20.4 compare with it; the conservative rule itself is run by name in 19.16-19.18).
  auto_rule=exact
  # dsync_case <label> <scenario> <on 0|1|auto|written>: one owner ab run; sets dsync_chk / dsync_bad / dsync_tot (the
  # AFR_DEP_SYNC_TOTAL line), dsync_log, and under auto dsync_first (the frame after the last promotion, reported only).
  dsync_case() {
    local label=$1 scen=$2 on=$3 f res extra=() first=0
    # Ruling 54: auto is the layer's default, so 0 (no synchronisation) and 1 (the profile alone, the first cut) say off.
    case $on in
      0) extra=(WDB_AFR_DEPSYNC=off) ;;
      1) extra=(WDB_AFR_PROFILE="$dsync_prof" WDB_AFR_DEPSYNC=off) ;;
      written) extra=(WDB_AFR_PROFILE="$dsync_prof" WDB_AFR_DEPSYNC=written) ;;
      auto) extra=(WDB_AFR_DEPSYNC=auto) ;;
    esac
    afr_run "$label" "$scen" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 "${extra[@]}"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    dsync_chk=0; dsync_bad=0; dsync_tot=""; dsync_log=$f; dsync_first=0
    [ -n "$f" ] || { bad "$label: no layer log with AFR_FRAME lines"; return; }
    if [ "$on" = auto ]; then
      first=$(grep -ohE 'AFR_DEP_AUTO .*state=promoted .*' "$f" | grep -oE ' frame=[0-9]+' | cut -d= -f2 | sort -n | tail -1)
      [ -n "$first" ] && first=$((first + 1)) || first=0
      dsync_first=$first
    fi
    res=$(dsync_px "$f" "$logs/$label/stdout.txt" "$scen" 0)  # every frame: auto's learning window synchronises from the first write
    printf '%s\n' "$res" | grep -v '^checked=' || true
    dsync_chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); dsync_bad=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    dsync_tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)
    if [ "$on" != 0 ]; then
      grep -q 'AFR_DEP_INIT .*tracking=1 transfers=1 .*reason=ok' "$f" || bad "$label: no AFR_DEP_INIT tracking=1 transfers=1 reason=ok"
      [ -n "$dsync_tot" ] || bad "$label: no AFR_DEP_SYNC_TOTAL line"
      ! grep -qE 'AFR_DEP_FAIL |AFR_OFF ' "$f" || bad "$label: $(grep -ohE 'AFR_DEP_FAIL .*|AFR_OFF .*' "$f" | head -1)"
    else
      ! grep -qE ' (AFR_DEP_[A-Z_]+|AFR_PROFILE) ' "$f" || bad "$label: AFR_DEP / AFR_PROFILE lines without WDB_AFR_PROFILE (F14)"
    fi
  }
  dsync_on() {
    local scen n note=""
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      dsync_case "dsync-on-$scen" "$scen" 1
      [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.1: $scen: B frames checked=$dsync_chk bad=$dsync_bad (expected checked>0 bad=0)"
      n=$(field "$dsync_tot" syncs); n=${n:-0}
      [ "$n" -ge $((afr_frames - 1)) ] || bad "19.1: $scen: syncs=$n, expected one per present ($afr_frames)"
      [ "$(field "$dsync_tot" tracked)" -ge 1 ] 2>/dev/null || bad "19.1: $scen: tracked=$(field "$dsync_tot" tracked)"
      [ "$(field "$dsync_tot" fails)" = 0 ] || bad "19.1: $scen: fails=$(field "$dsync_tot" fails)"
      note="$note $scen:px=$dsync_chk/0,bytes_per_sync=$(field "$dsync_tot" bytes_per_sync),us_avg=$(field "$dsync_tot" us_avg)"
    done
    sub_note="$note"
  }
  dsync_off() {
    local scen note=""
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      dsync_case "dsync-off-$scen" "$scen" 0
      [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -gt 0 ] || bad "19.2: $scen: checked=$dsync_chk bad=$dsync_bad: the negative control must show stale B frames"
      note="$note $scen:bad=$dsync_bad/$dsync_chk"
    done
    sub_note="$note"
  }
  dsync_none() {
    dsync_case dsync-none afr_dep_mixed 1
    [ "$(field "$dsync_tot" tracked)" = 0 ] && [ "$(field "$dsync_tot" bytes)" = 0 ] || bad "19.3: afr_dep_mixed: $dsync_tot (expected tracked=0 bytes=0)"
    sub_note="tracked=$(field "$dsync_tot" tracked) bytes=$(field "$dsync_tot" bytes)"
  }
  dsync_static() {
    dsync_case dsync-static afr_dep_static written
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.4: afr_dep_static: B frames checked=$dsync_chk bad=$dsync_bad"
    grep -q 'AFR_DEP_INIT .*currency=written' "$dsync_log" || bad "19.4: no AFR_DEP_INIT currency=written"
    [ "$(field "$dsync_tot" syncs)" = 1 ] || bad "19.4: afr_dep_static: syncs=$(field "$dsync_tot" syncs), expected exactly 1"
    [ "$(field "$dsync_tot" skip_current)" -gt 0 ] 2>/dev/null || bad "19.4: afr_dep_static: skip_current=$(field "$dsync_tot" skip_current)"
    sub_note="px=$dsync_chk/$dsync_bad syncs=$(field "$dsync_tot" syncs) skip_current=$(field "$dsync_tot" skip_current) syncs_none=$(field "$dsync_tot" syncs_none) bytes=$(field "$dsync_tot" bytes)"
  }
  dsync_auto() {
    local scen note="" p
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      dsync_case "dsync-auto-$scen" "$scen" auto
      p=$(field "$dsync_tot" promotions); p=${p:-0}
      [ "$p" -ge 1 ] || bad "19.5: $scen: promotions=$p (expected >= 1 with WDB_AFR_DEPSYNC=auto and no profile)"
      grep -q 'AFR_DEP_AUTO_PROFILE .*policy=transfer' "$dsync_log" || bad "19.5: $scen: no AFR_DEP_AUTO_PROFILE line"
      [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.5: $scen: B frames checked=$dsync_chk bad=$dsync_bad"
      [ "$(field "$dsync_tot" fails)" = 0 ] || bad "19.5: $scen: fails=$(field "$dsync_tot" fails)"
      # Ruling 44: the conservative rule is the default; these scenarios read their history visibly, so what it selects it selects
      # on a seen read (sel_reads), never on "untouched" alone (sel_conservative=0).
      [ "$(field "$dsync_tot" rule)" = "$auto_rule" ] && [ "$(field "$dsync_tot" sel_conservative)" = 0 ] ||
        bad "19.5: $scen: rule=$(field "$dsync_tot" rule) sel_conservative=$(field "$dsync_tot" sel_conservative) (expected $auto_rule, 0: the recon sees these reads)"
      note="$note $scen:promotions=$p,sel_reads=$(field "$dsync_tot" sel_reads),learning=$(field "$dsync_tot" learning),dropped=$(field "$dsync_tot" dropped),first_checked=$dsync_first,px=$dsync_chk/$dsync_bad,syncs=$(field "$dsync_tot" syncs),bytes=$(field "$dsync_tot" bytes),us_avg=$(field "$dsync_tot" us_avg)"
    done
    sub_note="$note"
  }
  dsync_auto_none() {
    dsync_case dsync-auto-none afr_dep_mixed auto
    [ "$(field "$dsync_tot" promotions)" = 0 ] && [ "$(field "$dsync_tot" bytes)" = 0 ] || bad "19.6: afr_dep_mixed: $dsync_tot (expected promotions=0 bytes=0)"
    ! grep -q 'AFR_DEP_AUTO ' "$dsync_log" || bad "19.6: afr_dep_mixed: $(grep -ohE 'AFR_DEP_AUTO .*' "$dsync_log" | head -1)"
    # Ruling 44: under the conservative default its learning windows cost nothing here: its only candidate (the texture) is
    # written by uploads only (first=unwritten: no learning window opens), the swapchain image is never a candidate.
    [ "$(field "$dsync_tot" rule)" = "$auto_rule" ] && [ "$(field "$dsync_tot" learning)" = 0 ] && [ "$(field "$dsync_tot" syncs)" = 0 ] ||
      bad "19.6: afr_dep_mixed: rule=$(field "$dsync_tot" rule) learning=$(field "$dsync_tot" learning) syncs=$(field "$dsync_tot" syncs) (expected $auto_rule, 0, 0)"
    sub_note="rule=$(field "$dsync_tot" rule) learning=$(field "$dsync_tot" learning) syncs=$(field "$dsync_tot" syncs) candidates=$(field "$dsync_tot" candidates) promotions=$(field "$dsync_tot" promotions) bytes=$(field "$dsync_tot" bytes)"
  }
  dsync_auto_static() {
    dsync_case dsync-auto-static afr_dep_static auto
    [ "$(field "$dsync_tot" promotions)" = 1 ] || bad "19.7: afr_dep_static: promotions=$(field "$dsync_tot" promotions), expected 1"
    [ "$(field "$dsync_tot" syncs)" = 1 ] || bad "19.7: afr_dep_static: syncs=$(field "$dsync_tot" syncs), expected 1"
    [ "$dsync_bad" -eq 0 ] || bad "19.7: afr_dep_static: B frames bad=$dsync_bad"
    [ "$(field "$dsync_tot" rule)" = "$auto_rule" ] || bad "19.7: afr_dep_static: rule=$(field "$dsync_tot" rule) (expected $auto_rule, rulings 44 / 56)"
    sub_note="promotions=$(field "$dsync_tot" promotions) syncs=$(field "$dsync_tot" syncs) px=$dsync_chk/$dsync_bad first_checked=$dsync_first"
  }
  # Ruling 41: afr_dep_bindless. bl_case <label> <rule knob|auto>: dsync_case under auto with WDB_SMOKE_BINDLESS=1; sets bl_hist
  # (the history signature fragment, from the scenario's extent), bl_g / bl_s (G-buffer and static).
  bl_case() {
    local label=$1 knob=$2 ext w h
    local -a rk=()
    [ "$knob" = auto ] || rk=(WDB_TEST_DEPSYNC_RULE="$knob")
    afr_env_save=("${afr_env[@]}")
    afr_env+=(WDB_SMOKE_BINDLESS=1 "${rk[@]}")
    dsync_case "$label" afr_dep_bindless auto
    afr_env=("${afr_env_save[@]}")
    ext=$(grep -ohE 'AFR_FORMAT scenario=afr_dep_bindless .*' "$logs/$label/stdout.txt" | grep -oE 'extent=[0-9]+x[0-9]+' | cut -d= -f2 | head -1)
    w=${ext%x*}; h=${ext#*x}
    bl_hist=":${w}x${h}x1:"; bl_g=":$((w / 2))x$((h / 2))x1:"; bl_s=":$((w / 4))x$((h / 4))x1:"
    if grep -q 'SMOKE scenario=afr_dep_bindless result=skip' "$logs/$label/stdout.txt"; then bad "$label: afr_dep_bindless skipped: $(grep -oE 'reason="[^"]*"' "$logs/$label/stdout.txt" | head -1)"; fi
  }
  dsync_bl_reads() {
    bl_case dsync-bl-reads reads
    [ "$(field "$dsync_tot" blind)" = 1 ] || bad "19.8: blind=$(field "$dsync_tot" blind): the recon must declare itself blind (bindless binds)"
    [ "$(field "$dsync_tot" rule)" = reads ] || bad "19.8: rule=$(field "$dsync_tot" rule) (forced reads)"
    ! grep -qE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*$bl_hist" "$dsync_log" || bad "19.8: a history image was promoted under rule=reads (the recon saw the read?)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -gt 0 ] || bad "19.8: B frames checked=$dsync_chk bad=$dsync_bad: the negative control must show wrong B frames"
    sub_note="px_bad=$dsync_bad/$dsync_chk blind=$(field "$dsync_tot" blind) blind_frame=$(field "$dsync_tot" blind_frame) promotions=$(field "$dsync_tot" promotions) syncs=$(field "$dsync_tot" syncs)"
  }
  dsync_bl_cons() {
    local nh
    bl_case dsync-bl-cons auto
    grep -q "AFR_DEP_INIT .*rule=$auto_rule rule_knob=auto" "$dsync_log" || bad "19.9: no AFR_DEP_INIT rule=$auto_rule rule_knob=auto (rulings 44 / 56: the default)"
    grep -q 'AFR_DEP_AUTO .*state=blind ' "$dsync_log" || bad "19.9: no AFR_DEP_AUTO state=blind (reported, no longer a condition)"
    [ "$(field "$dsync_tot" rule)" = "$auto_rule" ] && [ "$(field "$dsync_tot" blind)" = 1 ] || bad "19.9: $dsync_tot (expected rule=$auto_rule blind=1)"
    # The image the scenario copies to the swapchain image (usage 0x13; the history is blitted over all of it in every frame) is
    # dropped as always overwritten first (first=overwrite), before ruling 43's presented test would apply.
    ! grep -qE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*${bl_hist}[^ ]*:u0x13:" "$dsync_log" || bad "19.9: the presented image was promoted"
    grep -qE "AFR_DEP_AUTO .*state=dropped .*sig=[^ ]*${bl_hist}[^ ]*:u0x13:.* first=overwrite" "$dsync_log" || bad "19.9: no state=dropped first=overwrite for the presented image"
    nh=$(grep -cE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*$bl_hist.* rule=$auto_rule first=untouched" "$dsync_log")
    [ "$nh" = 2 ] || bad "19.9: $nh history images promoted by the conservative rule (expected 2)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.9: B frames checked=$dsync_chk bad=$dsync_bad"
    [ "$(field "$dsync_tot" fails)" = 0 ] || bad "19.9: fails=$(field "$dsync_tot" fails)"
    sub_note="px=$dsync_chk/$dsync_bad promotions=$(field "$dsync_tot" promotions) sel_conservative=$(field "$dsync_tot" sel_conservative) sel_reads=$(field "$dsync_tot" sel_reads) blind_frame=$(field "$dsync_tot" blind_frame) syncs=$(field "$dsync_tot" syncs) bytes=$(field "$dsync_tot" bytes) us_avg=$(field "$dsync_tot" us_avg)"
  }
  dsync_bl_gbuf() {  # on 19.9's log
    [ -n "${dsync_log:-}" ] || { bad "19.10: no log from 19.9"; return; }
    ! grep -qE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*$bl_g" "$dsync_log" || bad "19.10: the G-buffer was promoted: $(grep -ohE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*$bl_g[^ ]*" "$dsync_log" | head -1)"
    grep -qE "AFR_DEP_AUTO .*state=dropped .*sig=[^ ]*$bl_g.* first=overwrite" "$dsync_log" || bad "19.10: no state=dropped first=overwrite for the G-buffer"
    sub_note="$(grep -ohE "AFR_DEP_AUTO .*state=dropped .*sig=[^ ]*$bl_g.*" "$dsync_log" | head -1 | grep -oE 'frame=[0-9]+|first=[a-z]+' | tr '\n' ' ')"
  }
  dsync_bl_static() {  # on 19.9's log
    local l s
    [ -n "${dsync_log:-}" ] || { bad "19.11: no log from 19.9"; return; }
    l=$(grep -ohE "AFR_DEP_AUTO_PROFILE .*sig=[^ ]*$bl_s.*" "$dsync_log" | head -1)
    s=$(printf '%s
' "$l" | grep -oE 'syncs=[0-9]+' | cut -d= -f2)
    [ "$s" = 1 ] || bad "19.11: the static image: '${l:-no AFR_DEP_AUTO_PROFILE line}' (expected promoted, syncs=1)"
    sub_note="static syncs=${s:-none}"
  }
  dsync_bl_measure() {
    local label=dsync-bl-measure f n tot ext g
    # WDB_SMOKE_SELFCHECK=0 as every dsync case: under afr_env's WDB_TEST_MEM=shadow_cached the application's own readback reads
    # zeros in mirror mode (afr_dep_pingpong and afr_dep_accum too; not this step's subject).
    afr_run "$label" afr_dep_bindless "${afr_env[@]}" WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto WDB_SMOKE_BINDLESS=1 WDB_SMOKE_SELFCHECK=0
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_dep_bindless
    ext=$(grep -ohE 'AFR_FORMAT scenario=afr_dep_bindless .*' "$logs/$label/stdout.txt" | grep -oE 'extent=[0-9]+x[0-9]+' | cut -d= -f2 | head -1)
    g=":$(( ${ext%x*} / 2 ))x$(( ${ext#*x} / 2 ))x1:"
    # The scenario's process (under fork isolation the parent's probe device logs AFR_DEP_INIT too, and may sort first).
    f=$(grep -l 'AFR_DEP_INIT .*measure=1' "$logs/$label"/layer-*.log 2>/dev/null | xargs -r ls -S 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "19.12: no AFR_DEP_INIT measure=1"; return; }
    grep -q 'AFR_DEP_INIT .*reason=mirror .*measure=1' "$f" || bad "19.12: AFR_DEP_INIT not reason=mirror measure=1"
    n=$(grep -cE "AFR_DEP_AUTO .*state=would_promote .*rule=$auto_rule" "$f")
    [ "$n" = 3 ] || bad "19.12: $n would_promote lines (expected 3: two histories and the static image)"
    ! grep -qE "AFR_DEP_AUTO .*state=would_promote .*sig=[^ ]*$g" "$f" || bad "19.12: the G-buffer would be promoted"
    ! grep -qE 'AFR_DEP_AUTO .*state=(promoted|learning)|AFR_DEP_SYNC ' "$f" || bad "19.12: a real promotion or transfer in measure-only mode"
    tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)
    [ "$(field "$tot" syncs)" = 0 ] && [ "$(field "$tot" would_syncs)" -ge $((afr_frames - 4)) ] 2>/dev/null ||
      bad "19.12: $tot (expected syncs=0, would_syncs >= frames - 4)"
    sub_note="would_syncs=$(field "$tot" would_syncs)/$(field "$tot" would_owner_changes) would_bytes=$(field "$tot" would_bytes) sel_conservative=$(field "$tot" sel_conservative) presented_bytes_saved=$(field "$tot" presented_bytes_saved)"
  }
  # Rulings 43 and 44: afr_dep_sampled (DXVK-style: the history sampled through a one-descriptor set, nothing else connects the
  # frames; three rotating back buffers copied to the swapchain image). sm_case <label> [VAR=value...]: dsync_case under auto.
  sm_case() {
    local label=$1; shift
    afr_env_save=("${afr_env[@]}")
    afr_env+=("$@")
    dsync_case "$label" afr_dep_sampled auto
    afr_env=("${afr_env_save[@]}")
    sm_ext=$(grep -ohE 'AFR_FORMAT scenario=afr_dep_sampled .*' "$logs/$label/stdout.txt" | grep -oE 'extent=[0-9]+x[0-9]+' | cut -d= -f2 | head -1)
  }
  dsync_sm_reads() {
    sm_case dsync-sm-reads WDB_TEST_DEPSYNC_RULE=reads
    [ "$(field "$dsync_tot" rule)" = reads ] && [ "$(field "$dsync_tot" blind)" = 0 ] || bad "19.13: $dsync_tot (expected rule=reads blind=0)"
    [ "$(field "$dsync_tot" promotions)" = 0 ] || bad "19.13: promotions=$(field "$dsync_tot" promotions) (rule=reads cannot see the sampled read)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -gt 0 ] || bad "19.13: B frames checked=$dsync_chk bad=$dsync_bad: the negative control must show wrong B frames"
    sub_note="px_bad=$dsync_bad/$dsync_chk blind=$(field "$dsync_tot" blind) promotions=$(field "$dsync_tot" promotions) syncs=$(field "$dsync_tot" syncs)"
  }
  dsync_sm_cons() {
    local nh np
    sm_case dsync-sm-cons
    [ "$(field "$dsync_tot" rule)" = "$auto_rule" ] && [ "$(field "$dsync_tot" blind)" = 0 ] || bad "19.14: $dsync_tot (expected rule=$auto_rule blind=0)"
    nh=$(grep -cE "AFR_DEP_AUTO .*state=promoted .* rule=$auto_rule first=untouched" "$dsync_log")
    [ "$nh" = 2 ] || bad "19.14: $nh images promoted first=untouched (expected the 2 histories)"
    [ "$(field "$dsync_tot" promotions)" = 2 ] || bad "19.14: promotions=$(field "$dsync_tot" promotions) (expected 2: no back buffer)"
    np=$(grep -cE 'AFR_DEP_AUTO .*state=presented ' "$dsync_log")
    [ "$np" = 3 ] && [ "$(field "$dsync_tot" presented_skipped)" = 3 ] || bad "19.14: $np state=presented, presented_skipped=$(field "$dsync_tot" presented_skipped) (expected the 3 back buffers)"
    [ "$(field "$dsync_tot" presented_bytes_saved)" -gt 0 ] 2>/dev/null || bad "19.14: presented_bytes_saved=$(field "$dsync_tot" presented_bytes_saved)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.14: B frames checked=$dsync_chk bad=$dsync_bad"
    [ "$(field "$dsync_tot" fails)" = 0 ] || bad "19.14: fails=$(field "$dsync_tot" fails)"
    sub_note="px=$dsync_chk/$dsync_bad promotions=$(field "$dsync_tot" promotions) learning=$(field "$dsync_tot" learning) dropped=$(field "$dsync_tot" dropped) syncs=$(field "$dsync_tot" syncs) images=$(field "$dsync_tot" images) bytes=$(field "$dsync_tot" bytes) presented_skipped=$(field "$dsync_tot" presented_skipped) presented_saved_syncs=$(field "$dsync_tot" presented_saved_syncs) presented_mb_saved=$(field "$dsync_tot" presented_mb_saved)"
  }
  dsync_sm_sync() {
    sm_case dsync-sm-sync WDB_AFR_DEPSYNC_PRESENTED=sync
    grep -q 'AFR_DEP_INIT .*presented=sync' "$dsync_log" || bad "19.15: no AFR_DEP_INIT presented=sync"
    [ "$(field "$dsync_tot" promotions)" = 5 ] && [ "$(field "$dsync_tot" presented_skipped)" = 0 ] ||
      bad "19.15: promotions=$(field "$dsync_tot" promotions) presented_skipped=$(field "$dsync_tot" presented_skipped) (expected 5, 0: the escape hatch selects the back buffers)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.15: B frames checked=$dsync_chk bad=$dsync_bad"
    sub_note="px=$dsync_chk/$dsync_bad promotions=$(field "$dsync_tot" promotions) syncs=$(field "$dsync_tot" syncs) bytes=$(field "$dsync_tot" bytes)"
  }
  # ---- ruling 56: the exact rule (WDB_TEST_DEPSYNC_RULE=exact; the proof of src/layer/mirror/afr_depsync_proof.h) ----------
  # ex_case <label> <scenario> <rule knob|auto> [VAR=value...]: dsync_case under auto with the rule forced; also sets ex_prof (the
  # AFR_DEP_AUTO_PROFILE lines at exit) and ex_aud (the AFR_AUDIT_STATS line when WDB_AFR_AUDIT is given).
  ex_case() {
    local label=$1 scen=$2 knob=$3; shift 3
    local -a rk=()
    [ "$knob" = auto ] || rk=(WDB_TEST_DEPSYNC_RULE="$knob")
    afr_env_save=("${afr_env[@]}")
    afr_env+=("${rk[@]}" "$@")
    dsync_case "$label" "$scen" auto
    afr_env=("${afr_env_save[@]}")
    ex_prof=0; ex_aud=""
    [ -n "$dsync_log" ] || return 0
    ex_prof=$(grep -c 'AFR_DEP_AUTO_PROFILE ' "$dsync_log" || true)
    ex_aud=$(grep -ohE 'AFR_AUDIT_STATS .*' "$dsync_log" | head -1)
    [ "$knob" = auto ] || [ "$(field "$dsync_tot" rule)" = "$knob" ] || bad "$label: rule=$(field "$dsync_tot" rule) (expected $knob)"
    # The profile written at exit agrees with what was done: one line per promoted image, none for an image the proof left out.
    [ "$ex_prof" = "$(field "$dsync_tot" promotions)" ] || bad "$label: $ex_prof AFR_DEP_AUTO_PROFILE lines against promotions=$(field "$dsync_tot" promotions)"
  }
  # gl_ex <label> <form a|b|c> <rule> <rt sampled|attachment> [VAR=value...]: afr_gamelike under exec=owner ab with the audit (every
  # 4th frame on both devices, candidates compared); B frames against AFR_EXPECT. a: no history; b: one history (ping-pong); c: b +
  # depth history + motion vectors + exposure (--gl-hist-extra 3).
  gl_ex() {
    local label=$1 form=$2 knob=$3 rt=$4; shift 4
    local -a fa=()
    case $form in a) fa=(--gl-history off) ;; b) fa=(--gl-history on) ;; c) fa=(--gl-history on --gl-hist-extra 3) ;; esac
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_owner_args[@]}" "${fa[@]}" --gl-rt-layout "$rt") res
    ex_case "$label" afr_gamelike "$knob" WDB_AFR_AUDIT=4 "$@"
    res=$(gl_owner_px "$label" | tail -1)
    ex_bad=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2); ex_bad=${ex_bad:-x}
    ex_chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); ex_chk=${ex_chk:-0}
    [ "$ex_chk" -gt 0 ] && [ "$ex_bad" = 0 ] || bad "$label: B frames $res (expected checked>0 bad=0)"
    [ -n "$ex_aud" ] && [ "$(field "$ex_aud" mismatch)" = 0 ] || bad "$label: audit '$ex_aud' (expected mismatch=0)"
    # Selected per change of owner after the learning windows (images of the AFR_DEP_SYNC lines after the last promotion).
    ex_ips=$(awk '/AFR_DEP_SYNC dev=/ { for (i = 1; i <= NF; i++) { if ($i ~ /^frame=/) { split($i, a, "="); f = a[2] } if ($i ~ /^images=/) { split($i, b, "="); im = b[2] } } if (f >= 12) { n++; s += im } }
                END { if (n) printf "%.2f", s / n; else print "0" }' "$dsync_log")
  }
  # 19.16: afr_gamelike with its render targets resting in COLOR_ATTACHMENT between frames (--gl-rt-layout attachment, generic
  # access masks): the exact rule selects only what a later frame reads (a: nothing; b: the two history images, one per owner
  # change; c: b + depth history, motion vectors, exposure: 4 per change), stays bit-exact with the audit clean; the conservative
  # rule over-selects the G-buffer and the lighting target there (their barriers' MEMORY_READ is a declared read).
  dsync_ex_gl() {
    local form want_p want_ips cons note=""
    for form in a b c; do
      case $form in a) want_p=0; want_ips=0 ;; b) want_p=2; want_ips=1 ;; c) want_p=5; want_ips=4 ;; esac
      gl_ex "dsync-ex-gl-$form" "$form" exact attachment
      [ "$(field "$dsync_tot" promotions)" = "$want_p" ] || bad "19.16: $form: promotions=$(field "$dsync_tot" promotions) (expected $want_p)"
      awk -v x="$ex_ips" -v w="$want_ips" 'BEGIN { exit !(x + 0 >= w - 0.05 && x + 0 <= w + 0.05) }' || bad "19.16: $form: $ex_ips images per sync after the learning windows (expected $want_ips)"
      [ "$(field "$dsync_tot" proof_left)" -ge 2 ] 2>/dev/null || bad "19.16: $form: proof_left=$(field "$dsync_tot" proof_left) (expected the G-buffer and the lighting target at least)"
      [ "$(field "$dsync_tot" proof_promoted)" = 0 ] || bad "19.16: $form: proof_promoted=$(field "$dsync_tot" proof_promoted)"
      note="$note $form:promoted=$(field "$dsync_tot" promotions),per_sync=$ex_ips,left=$(field "$dsync_tot" proof_left),px_bad=$ex_bad,audit=$(field "$ex_aud" ok)/$(field "$ex_aud" audits)"
      gl_ex "dsync-ex-gl-cons-$form" "$form" conservative attachment
      cons=$(field "$dsync_tot" promotions)
      [ "$cons" = $((want_p + 2)) ] || bad "19.16: $form: conservative promotions=$cons (expected $((want_p + 2)): + G-buffer and lighting target)"
      note="$note cons:promoted=$cons,per_sync=$ex_ips"
    done
    sub_note="$note"
  }
  # 19.17: afr_gamelike as before (its render targets rest in SHADER_READ_ONLY, sampled): the proof cannot rule out a read before the
  # clear, so the exact rule selects what the conservative one does (a: 2, b: 4, c: 7 images), naming readable_layout.
  dsync_ex_gl_sampled() {
    local form want_p note=""
    for form in a b c; do
      case $form in a) want_p=2 ;; b) want_p=4 ;; c) want_p=7 ;; esac
      gl_ex "dsync-ex-gls-$form" "$form" exact sampled
      [ "$(field "$dsync_tot" promotions)" = "$want_p" ] || bad "19.17: $form: promotions=$(field "$dsync_tot" promotions) (expected $want_p)"
      [ "$(grep -cE 'AFR_DEP_AUTO .*state=promoted .*proof=readable_layout' "$dsync_log")" -ge 2 ] || bad "19.17: $form: G-buffer / lighting target not promoted with proof=readable_layout"
      note="$note $form:promoted=$(field "$dsync_tot" promotions),per_sync=$ex_ips,px_bad=$ex_bad"
    done
    sub_note="$note"
  }
  # 19.18: afr_dep_rtkeep (vkd3d-proton's shape: a render target resting in COLOR_ATTACHMENT, cleared at its first use each frame).
  # Generic masks (WDB_SMOKE_RT_ACCESS=memory): the conservative rule promotes it (first=read: the declared read), the exact rule
  # proves it (state=proved, nothing promoted, no transfer after the learning window); attachment masks: neither promotes it.
  dsync_ex_rtkeep() {
    local note=""
    ex_case dsync-ex-rt-mem-cons afr_dep_rtkeep conservative WDB_SMOKE_RT_ACCESS=memory
    [ "$(field "$dsync_tot" promotions)" = 1 ] || bad "19.18: memory masks, conservative: promotions=$(field "$dsync_tot" promotions) (expected 1, first=read)"
    note="$note mem/cons:promoted=$(field "$dsync_tot" promotions),syncs=$(field "$dsync_tot" syncs),px_bad=$dsync_bad"
    ex_case dsync-ex-rt-mem-exact afr_dep_rtkeep exact WDB_SMOKE_RT_ACCESS=memory
    [ "$(field "$dsync_tot" promotions)" = 0 ] && [ "$(field "$dsync_tot" proof_left)" = 1 ] || bad "19.18: memory masks, exact: $dsync_tot (expected promotions=0 proof_left=1)"
    grep -qE 'AFR_DEP_AUTO .*state=proved .*proof_ok=[3-9]' "$dsync_log" || bad "19.18: no AFR_DEP_AUTO state=proved"
    [ "$(field "$dsync_tot" syncs)" -le 9 ] 2>/dev/null || bad "19.18: syncs=$(field "$dsync_tot" syncs) (expected the learning window only)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.18: memory masks, exact: B frames checked=$dsync_chk bad=$dsync_bad"
    note="$note mem/exact:promoted=0,left=$(field "$dsync_tot" proof_left),syncs=$(field "$dsync_tot" syncs),px=$dsync_chk/$dsync_bad"
    ex_case dsync-ex-rt-att-exact afr_dep_rtkeep exact
    [ "$(field "$dsync_tot" promotions)" = 0 ] || bad "19.18: attachment masks, exact: promotions=$(field "$dsync_tot" promotions)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.18: attachment masks, exact: B frames checked=$dsync_chk bad=$dsync_bad"
    note="$note att/exact:promoted=0,left=$(field "$dsync_tot" proof_left)"
    ex_case dsync-ex-rt-att-cons afr_dep_rtkeep conservative
    note="$note att/cons:promoted=$(field "$dsync_tot" promotions)"
    sub_note="$note"
  }
  # 19.19: the negative control: afr_dep_rtkeep loads (LOAD) its target once at frame 15 (a B frame; frame 14 was A's) after 15
  # overwritten frames. The proof had left it out; frame 15 breaks it: that one B frame is stale (its pixels are frame 13's), the
  # image is promoted for good (first=proof_break, proof_promoted=1, its profile line written), every later B frame is right; the
  # audit (WDB_AFR_AUDIT=5: frame 15 runs on both devices) reports the mismatch.
  dsync_ex_break() {
    local stale first_bad
    # Without the audit: frame 15 is B's and shows frame 13's pixels (B's own last copy), once; every later B frame is right.
    ex_case dsync-ex-break afr_dep_rtkeep exact WDB_SMOKE_RT_ACCESS=memory WDB_SMOKE_PRESERVE_AT=15
    grep -q 'afr_dep_rtkeep: access=memory preserve_at=15' "$logs/dsync-ex-break/stdout.txt" || bad "19.19: the scenario did not preserve at frame 15"
    grep -qE 'AFR_DEP_AUTO .*state=proved ' "$dsync_log" || bad "19.19: the proof never left the image out"
    grep -qE 'AFR_DEP_AUTO .*state=promoted .*frame=15 .*first=proof_break proof=read ' "$dsync_log" || bad "19.19: no promotion at frame 15 first=proof_break proof=read"
    [ "$(field "$dsync_tot" proof_promoted)" = 1 ] && [ "$(field "$dsync_tot" promotions)" = 1 ] || bad "19.19: $dsync_tot (expected proof_promoted=1 promotions=1)"
    [ "$dsync_bad" = 1 ] || bad "19.19: B frames bad=$dsync_bad (expected exactly 1: frame 15)"
    first_bad=$(dsync_px "$dsync_log" "$logs/dsync-ex-break/stdout.txt" afr_dep_rtkeep 0 | grep -oE 'frame [0-9]+' | head -1)
    [ "$first_bad" = "frame 15" ] || bad "19.19: the stale B frame is '$first_bad' (expected frame 15)"
    stale=$(dsync_px "$dsync_log" "$logs/dsync-ex-break/stdout.txt" afr_dep_rtkeep 16 | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${stale:-x}" = 0 ] || bad "19.19: B frames after frame 15: bad=$stale (expected 0 once promoted)"
    sub_note="no audit: px_bad=$dsync_bad/$dsync_chk ($first_bad) after15_bad=$stale promoted=$(field "$dsync_tot" promotions);"
    # With the audit every 5th frame: frame 15 runs on both devices (A presents it), the audit finds the image stale_propagated.
    ex_case dsync-ex-break-audit afr_dep_rtkeep exact WDB_SMOKE_RT_ACCESS=memory WDB_SMOKE_PRESERVE_AT=15 WDB_AFR_AUDIT=5
    grep -qE 'WARN AFR_AUDIT_RES frame=15 .*class=stale_propagated' "$dsync_log" || bad "19.19: the audit did not report frame 15 stale_propagated"
    grep -qE 'WARN AFR_AUDIT frame=15 result=mismatch' "$dsync_log" || bad "19.19: no AFR_AUDIT frame=15 result=mismatch"
    [ "$(field "$ex_aud" mismatch)" = 1 ] || bad "19.19: audit '$ex_aud' (expected mismatch=1: frame 15 only)"
    [ "$dsync_bad" = 0 ] || bad "19.19: with the audit, B frames bad=$dsync_bad (frame 15 is the audit's, presented by A)"
    sub_note="$sub_note audit: mismatch=$(field "$ex_aud" mismatch)/$(field "$ex_aud" audits) $(grep -ohE 'WARN AFR_AUDIT_RES frame=15 [^"]*' "$dsync_log" | head -1 | cut -c1-40) class=stale_propagated"
    # Review F6: the proof breaks at frame 15 (B's) by a read (WDB_SMOKE_FREEZE_AT=15: frame 15 moves the target to TRANSFER_SRC and
    # copies it; no frame writes it again; the proof names readable_layout: frame 15 ends with it in TRANSFER_SRC), then 30 frames
    # read it on both devices. The contents are A's (frame 14): frame 15 is stale
    # once, every later B frame must be right. With the xfer variant (the default) A ran frame 15's barrier too: both devices' followed
    # layouts are TRANSFER_SRC (6) at the promotion. With WDB_AFR_XFER=off A did not: A holds the contents in COLOR_ATTACHMENT (2) and
    # the layer moves them to TRANSFER_SRC on A before frame 16 (layout_fixes=1), then sends them to B at frame 16's present.
    local afr_frames=46 fz xo want_la want_fix
    for xo in on off; do
      fz=dsync-ex-freeze; want_la=6; want_fix=0
      [ $xo = off ] && { fz=dsync-ex-freeze-noxfer; want_la=2; want_fix=1; }
      ex_case "$fz" afr_dep_rtkeep exact WDB_SMOKE_RT_ACCESS=memory WDB_SMOKE_FREEZE_AT=15 WDB_AFR_XFER=$xo
      grep -q 'afr_dep_rtkeep: access=memory preserve_at=0 freeze_at=15' "$logs/$fz/stdout.txt" || bad "19.19 ($fz): the scenario did not freeze at frame 15"
      grep -qE 'AFR_DEP_AUTO .*state=proved ' "$dsync_log" || bad "19.19 ($fz): the proof never left the image out"
      grep -qE "AFR_DEP_AUTO .*state=promoted .*frame=15 .*first=proof_break proof=readable_layout .*layout_a=$want_la layout_b=6( |\$)" "$dsync_log" \
        || bad "19.19 ($fz): no promotion at frame 15 first=proof_break proof=readable_layout layout_a=$want_la layout_b=6: $(grep -ohE 'AFR_DEP_AUTO .*state=promoted .*' "$dsync_log" | head -1)"
      [ "$(field "$dsync_tot" layout_fixes)" = "$want_fix" ] || bad "19.19 ($fz): layout_fixes=$(field "$dsync_tot" layout_fixes) (expected $want_fix)"
      [ "$(field "$dsync_tot" skip_layout)" = 0 ] || bad "19.19 ($fz): skip_layout=$(field "$dsync_tot" skip_layout)"
      [ "$(field "$dsync_tot" fails)" = 0 ] || bad "19.19 ($fz): fails=$(field "$dsync_tot" fails)"
      stale=$(dsync_px "$dsync_log" "$logs/$fz/stdout.txt" afr_dep_rtkeep 16 | tail -1)
      [ "$(printf '%s\n' "$stale" | grep -oE 'bad=[0-9]+' | cut -d= -f2)" = 0 ] && [ "$(printf '%s\n' "$stale" | grep -oE 'checked=[0-9]+' | cut -d= -f2)" = 15 ] \
        || bad "19.19 ($fz): B frames after frame 15: $stale (expected checked=15 bad=0)"
      [ "$dsync_bad" -le 1 ] || bad "19.19 ($fz): B frames bad=$dsync_bad (expected at most frame 15)"
      sub_note="$sub_note freeze/xfer=$xo: after15=$(printf '%s' "$stale" | tr -d '\n') fixes=$(field "$dsync_tot" layout_fixes) syncs=$(field "$dsync_tot" syncs);"
    done
  }
  # 19.20: a ping-pong history (two images swapping read and write roles) and the other dependency scenarios under the exact rule:
  # every image the conservative rule selects is selected (both histories, the accumulation, the static image), B frames right.
  dsync_ex_needed() {
    local scen want note=""
    for scen in afr_dep_pingpong afr_dep_accum afr_dep_accum_rp afr_dep_static afr_dep_sampled; do
      case $scen in afr_dep_pingpong|afr_dep_sampled) want=2 ;; *) want=1 ;; esac
      ex_case "dsync-ex-$scen" "$scen" exact
      [ "$(field "$dsync_tot" promotions)" = "$want" ] || bad "19.20: $scen: promotions=$(field "$dsync_tot" promotions) (expected $want)"
      [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.20: $scen: B frames checked=$dsync_chk bad=$dsync_bad"
      note="$note $scen:promoted=$(field "$dsync_tot" promotions),left=$(field "$dsync_tot" proof_left),px=$dsync_chk/$dsync_bad"
    done
    ex_case dsync-ex-bindless afr_dep_bindless exact WDB_SMOKE_BINDLESS=1
    [ "$(field "$dsync_tot" promotions)" = 3 ] || bad "19.20: afr_dep_bindless: promotions=$(field "$dsync_tot" promotions) (expected 3)"
    [ "$dsync_chk" -gt 0 ] && [ "$dsync_bad" -eq 0 ] || bad "19.20: afr_dep_bindless: B frames checked=$dsync_chk bad=$dsync_bad"
    note="$note afr_dep_bindless:promoted=$(field "$dsync_tot" promotions),px=$dsync_chk/$dsync_bad"
    sub_note="$note"
  }
  step19() {
    run_sub 19.1 "P6: the dependency scenarios are correct with the profile" dsync_on
    run_sub 19.2 "P6: negative control, no profile: stale B frames" dsync_off
    run_sub 19.3 "P6: a scenario with no dependency copies nothing" dsync_none
    run_sub 19.4 "P6 when=written: a static image is transferred once" dsync_static
    run_sub 19.5 "P6 auto: the dependency scenarios are correct with no profile" dsync_auto
    run_sub 19.6 "P6 auto: a scenario with no dependency promotes nothing" dsync_auto_none
    run_sub 19.7 "P6 auto: a static image is promoted and transferred once" dsync_auto_static
    run_sub 19.8 "ruling 41: blind recon, rule=reads forced: the history is missed (negative control)" dsync_bl_reads
    run_sub 19.9 "ruling 41: blind recon, conservative rule: both histories promoted, every B frame right" dsync_bl_cons
    run_sub 19.10 "ruling 41: a G-buffer cleared every frame is not promoted" dsync_bl_gbuf
    run_sub 19.11 "ruling 41: a static image is transferred once" dsync_bl_static
    run_sub 19.12 "ruling 41: measure only under WDB_MODE=mirror: what would be selected" dsync_bl_measure
    run_sub 19.13 "ruling 44: DXVK-style sampled history, rule=reads forced: missed (negative control)" dsync_sm_reads
    run_sub 19.14 "rulings 43/44: sampled history selected by default, back buffers presented and skipped" dsync_sm_cons
    run_sub 19.15 "ruling 43: WDB_AFR_DEPSYNC_PRESENTED=sync selects the back buffers too" dsync_sm_sync
    run_sub 19.16 "ruling 56: afr_gamelike, targets resting in an attachment layout: exact selects only what is read" dsync_ex_gl
    run_sub 19.17 "ruling 56: afr_gamelike, targets resting sampled: the proof cannot leave them out" dsync_ex_gl_sampled
    run_sub 19.18 "ruling 56: a vkd3d-shaped render target is proved, with generic and attachment masks" dsync_ex_rtkeep
    run_sub 19.19 "ruling 56: negative control, one preserved frame breaks the proof and promotes the image" dsync_ex_break
    run_sub 19.20 "ruling 56: ping-pong history and the other dependency scenarios stay selected under exact" dsync_ex_needed
  }

  # ---- step 20: Stage 2b P6, the dependency audit ------------------------------------------------------------------------
  # audit_case <label> <scenario> <profile 0|1> [VAR=value...]: one owner ab run with WDB_AFR_AUDIT=4; sets aud_log / aud_stats.
  audit_case() {
    local label=$1 scen=$2 on=$3 extra=()
    shift 3
    # Ruling 54: without a profile the audit's subject is the unsynchronised image, so off unless the caller gives a value
    # (a later assignment wins: "$@" comes after)
    if [ "$on" -eq 1 ]; then extra=(WDB_AFR_PROFILE="$dsync_prof"); else extra=(WDB_AFR_DEPSYNC=off); fi
    extra+=("$@")
    afr_run "$label" "$scen" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_AUDIT=4 "${extra[@]}"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    aud_stats=""
    aud_log=$(grep -l 'AFR_AUDIT_STATS ' "$logs/$label"/layer-*.log 2>/dev/null | xargs -r ls -S 2>/dev/null | head -1)
    [ -n "$aud_log" ] || { bad "$label: no layer log with AFR_AUDIT_STATS"; return; }
    aud_stats=$(grep -ohE 'AFR_AUDIT_STATS .*' "$aud_log" | head -1)
    grep -q 'AFR_AUDIT_INIT .*state=on' "$aud_log" || bad "$label: no AFR_AUDIT_INIT state=on"
    ! grep -qE 'AFR_AUDIT_FAIL |AFR_OFF ' "$aud_log" || bad "$label: $(grep -ohE 'AFR_AUDIT_FAIL .*|AFR_OFF .*' "$aud_log" | head -1)"
    [ "$(field "$aud_stats" audits)" -ge 3 ] 2>/dev/null || bad "$label: audits=$(field "$aud_stats" audits) (expected >= 3)"
  }
  audit_off() {
    local scen note=""
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      audit_case "audit-off-$scen" "$scen" 0
      [ -n "$aud_stats" ] || continue
      [ "$(field "$aud_stats" mismatch)" -ge 1 ] 2>/dev/null || bad "20.1: $scen: mismatch=$(field "$aud_stats" mismatch): the audit must find the unsynchronised image"
      grep -qE 'WARN AFR_AUDIT_RES .*class=stale_propagated' "$aud_log" || bad "20.1: $scen: no AFR_AUDIT_RES WARN class=stale_propagated"
      grep -qE 'AFR_PROFILE_SUGGEST image sig=[^ ]+ (ord=[0-9]+|name=[^ ]+) policy=transfer' "$aud_log" || bad "20.1: $scen: no AFR_PROFILE_SUGGEST policy=transfer"
      note="$note $scen:mismatch=$(field "$aud_stats" mismatch)/$(field "$aud_stats" audits),us=$(field "$aud_stats" audit_us_avg)"
    done
    sub_note="$note"
  }
  audit_on() {
    local scen note=""
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      audit_case "audit-on-$scen" "$scen" 1
      [ -n "$aud_stats" ] || continue
      [ "$(field "$aud_stats" mismatch)" = 0 ] && [ "$(field "$aud_stats" ok)" = "$(field "$aud_stats" audits)" ] ||
        bad "20.2: $scen: $aud_stats (expected every audit ok with the profile)"
      [ "$(field "$aud_stats" images_compared)" -ge 1 ] 2>/dev/null || bad "20.2: $scen: images_compared=0"
      ! grep -q 'AFR_PROFILE_SUGGEST ' "$aud_log" || bad "20.2: $scen: $(grep -ohE 'AFR_PROFILE_SUGGEST .*' "$aud_log" | head -1)"
      note="$note $scen:ok=$(field "$aud_stats" ok)/$(field "$aud_stats" audits),us=$(field "$aud_stats" audit_us_avg)"
    done
    sub_note="$note"
  }
  audit_clean() {
    local scen note=""
    for scen in afr_layout_rp afr_dep_mixed; do
      # afr_layout_rp reads T back on the CPU: the xfer scenarios' memory setting (xfer_env, addendum 1) is needed on lavapipe.
      if [ "$scen" = afr_layout_rp ]; then audit_case "audit-clean-$scen" "$scen" 0 WDB_TEST_MEM=shadow_cached,noncoherent
      else audit_case "audit-clean-$scen" "$scen" 0; fi
      [ -n "$aud_stats" ] || continue
      [ "$(field "$aud_stats" mismatch)" = 0 ] || bad "20.3: $scen: $aud_stats (expected clean)"
      note="$note $scen:ok=$(field "$aud_stats" ok)/$(field "$aud_stats" audits),images_compared=$(field "$aud_stats" images_compared)"
    done
    # The most any process compared: under fork isolation the parent's probe device also logs AFR_AUDIT_STATS (audits=0), and its
    # log can sort first.
    [ "$(grep -ohE 'AFR_AUDIT_STATS .*' "$logs"/audit-clean-afr_layout_rp/layer-*.log 2>/dev/null | grep -oE ' images_compared=[0-9]+' |
         cut -d= -f2 | sort -n | tail -1)" -ge 1 ] 2>/dev/null ||
      bad "20.3: afr_layout_rp: no image compared (its render target must be audited)"
    sub_note="$note"
  }
  audit_bl() {  # <rule knob|auto>
    local knob=$1 label w
    local -a rk=()
    [ "$knob" = auto ] || rk=(WDB_TEST_DEPSYNC_RULE="$knob")
    label=audit-bl-$knob
    audit_case "$label" afr_dep_bindless 0 WDB_SMOKE_BINDLESS=1 WDB_AFR_DEPSYNC=auto "${rk[@]}"
    [ -n "$aud_stats" ] || return
    w=$(grep -ohE 'AFR_FORMAT scenario=afr_dep_bindless .*' "$logs/$label/stdout.txt" | grep -oE 'extent=[0-9]+x[0-9]+' | cut -d= -f2 | head -1)
    if [ "$knob" = auto ]; then
      [ "$(field "$aud_stats" mismatch)" = 0 ] && [ "$(field "$aud_stats" images_compared)" -ge 1 ] 2>/dev/null ||
        bad "20.4: $aud_stats (expected clean with the conservative rule)"
      grep -q "AFR_DEP_INIT .*rule=$auto_rule" "$aud_log" || bad "20.4: no AFR_DEP_INIT rule=$auto_rule"
    else
      [ "$(field "$aud_stats" mismatch)" -ge 1 ] 2>/dev/null || bad "20.5: mismatch=$(field "$aud_stats" mismatch): the audit must find the missed history"
      grep -qE "WARN AFR_AUDIT_RES .*sig=[^ ]*:${w}x1:.*class=stale_propagated" "$aud_log" || bad "20.5: no AFR_AUDIT_RES class=stale_propagated naming a ${w} history image"
    fi
    sub_note="ok=$(field "$aud_stats" ok)/$(field "$aud_stats" audits) mismatch=$(field "$aud_stats" mismatch) images_compared=$(field "$aud_stats" images_compared)"
  }
  # The one known blind case (AFR.md 17.7): afr_dep_bindless WDB_SMOKE_INPLACE=1 samples its history through the array and fully
  # overwrites it in the same frame. The conservative rule cannot select it; the audit must name it and print the profile line.
  audit_inplace() {
    local label=audit-bl-inplace w sug
    audit_case "$label" afr_dep_bindless 0 WDB_SMOKE_BINDLESS=1 WDB_SMOKE_INPLACE=1 WDB_AFR_DEPSYNC=auto
    [ -n "$aud_stats" ] || return
    grep -q 'in-place history (WDB_SMOKE_INPLACE=1)' "$logs/$label/stdout.txt" || bad "20.6: the scenario did not run in place"
    w=$(grep -ohE 'AFR_FORMAT scenario=afr_dep_bindless .*' "$logs/$label/stdout.txt" | grep -oE 'extent=[0-9]+x[0-9]+' | cut -d= -f2 | head -1)
    [ "$(field "$aud_stats" mismatch)" -ge 1 ] 2>/dev/null || bad "20.6: mismatch=$(field "$aud_stats" mismatch): the audit must find the in-place history"
    grep -qE "WARN AFR_AUDIT_RES .*sig=[^ ]*:${w}x1:.*class=stale_propagated" "$aud_log" || bad "20.6: no AFR_AUDIT_RES class=stale_propagated naming a ${w} image"
    # The history is the 0th image of its signature (usage 0x17: the scenario's other ${w} images have their own usages).
    sug=$(grep -ohE "AFR_PROFILE_SUGGEST image sig=[^ ]*:${w}x1:[^ ]*:u0x17:[^ ]* ord=0 policy=transfer" "$aud_log" | head -1)
    [ -n "$sug" ] || bad "20.6: no AFR_PROFILE_SUGGEST policy=transfer for the ${w} history (ord=0, u0x17)"
    ! grep -qE "AFR_DEP_AUTO .*state=promoted .*sig=[^ ]*:${w}x1:" "$aud_log" || bad "20.6: the in-place history was promoted (expected: the conservative rule cannot see it)"
    sub_note="mismatch=$(field "$aud_stats" mismatch)/$(field "$aud_stats" audits) suggest='${sug}'"
  }
  step20() {
    run_sub 20.1 "P6 audit: without a profile it names the unsynchronised image" audit_off
    run_sub 20.2 "P6 audit: with the profile every audit is clean" audit_on
    run_sub 20.3 "P6 audit: scenarios without a dependency are clean" audit_clean
    run_sub 20.4 "ruling 41: afr_dep_bindless under the conservative rule audits clean" audit_bl auto
    run_sub 20.5 "ruling 41: with rule=reads forced the audit names the history images" audit_bl reads
    run_sub 20.6 "the one known blind case: an in-place rewrite is named by the audit, with its profile line" audit_inplace
  }

  # 11.x (--twin): a real driver error path on B, injected by the twin ICD on its device 1 (the layer's B), counted from B's 20th
  # queue submit (frame ~6 of afr_inflight). LOSE: B returns VK_ERROR_DEVICE_LOST from then on. HANG: B's submits are accepted
  # and never run, so the handover's fence wait hits WDB_WAIT_LIMIT_MS; B's idle probe then cannot finish either, so the teardown
  # may abandon B (MIRROR_B_ABANDONED is allowed here). Both under WDB_B_FAIL=degrade: never MIRROR_B_LOST.
  twin_fault() {  # <label> <ENV=VAL...>
    local label=$1 t0 t1 ms; shift
    t0=$(date +%s%N)
    afr_run "$label" afr_inflight "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 "$@"
    t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_inflight
    afr_assert "$label" afr_inflight stall 0
    grep -q 'MIRROR_B_DEGRADED ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_B_DEGRADED line"
    if grep -q 'MIRROR_B_LOST ' "$logs/$label"/layer-*.log 2>/dev/null; then bad "$label: MIRROR_B_LOST under WDB_B_FAIL=degrade"; fi
    [ "$ms" -le 60000 ] || bad "$label: took ${ms} ms, bound is 60000 ms"
    sub_note="${ms} ms $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$logs/$label"/layer-*.log 2>/dev/null | head -1); $(grep -ohE 'AFR_OFF [^ ]+ reason=[^ ]+ frame=[0-9]+' "$logs/$label"/layer-*.log 2>/dev/null | head -1)"
    if grep -q 'MIRROR_B_ABANDONED' "$logs/$label"/layer-*.log 2>/dev/null; then sub_note="$sub_note; B abandoned at teardown"; fi
  }
  twin_lose() { twin_fault afr-twin-lose WDBTWIN_LOSE_AFTER=20; }
  # 11.4: <label> <ENV=VAL...>: BDA address replay under afr (WDBTWIN_ADDR=1: each twin its own device addresses).
  twin_replay_one() {
    local label=$1 f last tp st n=0 l; shift
    # Not afr_env: its WDB_TEST_MEM=shadow_cached shadows the readback buffer, which then never sees the GPU's results.
    afr_run "$label" bda WDB_ENABLE=1 WDB_MODE=afr WDB_LOG_LEVEL=debug WDBTWIN_ADDR=1 WDB_SMOKE_BDA_PUSH_ONLY=1 "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" bda
    grep -q '^bda: push-constant addresses only' "$logs/$label/stdout.txt" || bad "$label: WDB_SMOKE_BDA_PUSH_ONLY not seen by wdb_smoke"
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$last" a_submits)" -gt 0 ] 2>/dev/null || continue
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      n=$((n + 1)); twin_check "$label" "$f"
      tp=$(grep -m1 'MIRROR_TOPOLOGY ' "$f"); st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      case "$(field "$tp" replay)" in yes/*) ;; *) bad "$label: ${f##*/}: MIRROR_TOPOLOGY replay=$(field "$tp" replay), expected yes" ;; esac
      grep -q 'AFR_INIT .*state=on' "$f" || bad "$label: ${f##*/}: no AFR_INIT state=on"
      [ "$(field "$st" frames_b)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: AFR_STATS frames_b=$(field "$st" frames_b), expected > 0"
      [ "$(field "$last" b_exec)" = full ] || bad "$label: ${f##*/}: final b_exec=$(field "$last" b_exec)"
      [ "$(field "$last" bda_replay_paired)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: bda_replay_paired=$(field "$last" bda_replay_paired)"
      [ "$(field "$last" bda_replay_refused)" = 0 ] || bad "$label: ${f##*/}: bda_replay_refused=$(field "$last" bda_replay_refused)"
      if grep -q 'AFR_OFF ' "$f"; then bad "$label: ${f##*/}: $(grep -m1 -oE 'AFR_OFF .{0,80}' "$f")"; fi
      sub_note="$sub_note $label: frames_b=$(field "$st" frames_b) paired=$(field "$last" bda_replay_paired)"
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log brought B up and submitted"
    l=$(grep -h '^WDBTWIN_ADDR twin=1 ' "$logs/$label/stderr.txt" 2>/dev/null | tail -1 || true)
    [ "$(field "$l" resolved)" -gt 0 ] 2>/dev/null || bad "$label: B's push constants named none of B's buffers ($l)"
    [ "$(field "$l" unresolved)" = 0 ] || bad "$label: B was handed address(es) it does not hold ($l)"
    sub_note="$sub_note resolved=$(field "$l" resolved);"
  }
  twin_replay_afr() {
    twin_replay_one afr-twin-replay-both WDB_AFR_EXEC=both
    twin_replay_one afr-twin-replay-owner WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
  }
  twin_hang() {
    twin_fault afr-twin-hang WDBTWIN_HANG_AFTER=20
    grep -qE 'MIRROR_B_DEGRADED reason=[a-z_]*timeout' "$logs/afr-twin-hang"/layer-*.log 2>/dev/null || bad "afr-twin-hang: the degrade reason is not a *_timeout"
  }
  # ---- step 14: the dependency recon (Stage 2b P5) ----------------------------------------------------------------------
  step14() {
    run_sub 14.1 "recon on and off: full mirror smoke list, same MIRROR_STATS" dep_onoff
    run_sub 14.2 "dep_history under mirror: DEP_EXPECT = AFR_DEP" dep_hist_case full
    run_sub 14.3 "dep_history, record-only B" dep_hist_case record_only
    run_sub 14.4 "dep_history under afr owner ab and exec=both" dep_hist_afr
    run_sub 14.5 "WDB_AFR_REPORT=2: AFR_DEP_RES" dep_res
    run_sub 14.6 "WDB_MODE=recon: AFR_DEP_INIT state=off reason=mode" dep_recon_mode
    run_sub 14.7 "WDB_AFR_REPORT=yes: one WARN, recon off" dep_bad_knob
    run_sub 14.8 "log2summary on 14.2's log" dep_summary
    run_sub 14.9 "mt_record / secondary / mt_submit with the recon on" dep_mt
    run_sub 14.10 "afr_dep scenarios: persistent images and none" dep_afr_scen
  }
  dep_env() {  # <b_exec> [ENV=VAL...] -> dep_env_out
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 "WDB_TEST_B_EXEC=$1" "${@:2}"
    dep_env_out=("${sdev_out[@]}")
  }
  # dep_lines <label> <regex>: the matching lines of the label's layer logs.
  dep_lines() { cat "$logs/$1"/layer-*.log 2>/dev/null | grep -E "$2" || true; }
  # dep_init_on <label>: one AFR_DEP_INIT state=on per process that made a device; no unresolved or dropped events at destroy.
  dep_init_on() {
    local label=$1 t
    [ -n "$(dep_lines "$label" ' AFR_DEP_INIT .*state=on ')" ] || bad "$label: no AFR_DEP_INIT state=on"
    while IFS= read -r t; do
      [ -n "$t" ] || continue
      [ "$(field "$t" unresolved)" = 0 ] || bad "$label: AFR_DEP_TOTAL unresolved=$(field "$t" unresolved)"
      [ "$(field "$t" dropped_ev)" = 0 ] || bad "$label: AFR_DEP_TOTAL dropped_ev=$(field "$t" dropped_ev)"
    done <<<"$(dep_lines "$label" ' AFR_DEP_TOTAL .*why=destroy')"
  }
  # dep_stats_sum <label> <key>: a key of each process's final MIRROR_STATS, summed.
  dep_stats_sum() {
    local f last v sum=0
    for f in "$logs/$1"/layer-*.log; do
      [ -f "$f" ] || continue
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -n "$last" ] || continue
      v=$(field "$last" "$2"); sum=$((sum + ${v:-0}))
    done
    echo "$sum"
  }
  dep_onoff() {
    dep_env full WDB_AFR_REPORT=1; local on=("${dep_env_out[@]}")
    dep_env full; local off=("${dep_env_out[@]}")
    smoke_run dep-on all "${on[@]}" --
    smoke_run dep-off all "${off[@]}" --
    local k a b note=""
    for k in a_submits b_submits b_submits_sync_only drops_total shadow_gpu_writes b_calls_after_degrade; do
      a=$(dep_stats_sum dep-on "$k"); b=$(dep_stats_sum dep-off "$k")
      [ "$a" = "$b" ] || bad "14.1: MIRROR_STATS $k=$a with the recon, $b without"
      note="$note $k=$a"
    done
    grep -qh 'MIRROR_LEAK ' "$logs"/dep-on/layer-*.log && bad "14.1: MIRROR_LEAK with the recon on"
    dep_init_on dep-on
    [ -z "$(dep_lines dep-off ' (INFO|WARN|DEBUG) AFR_DEP')" ] || bad "14.1: AFR_DEP lines without WDB_AFR_REPORT"
    sub_note="equal:$note"
  }
  # dep_hist_run <label> [ENV=VAL...]: dep_history in a window, then DEP_EXPECT against AFR_DEP and the destroy-time classes.
  dep_hist_run() {
    local label=$1; shift
    afr_run "$label" dep_history "$@" WDB_AFR_REPORT_PERIOD_S=0
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" dep_history
    dep_init_on "$label"
    local chk; chk=$(python3 tools/dep_expect_check.py "$logs/$label/stdout.txt" "$logs/$label"/layer-*.log 2>&1) || bad "$label: DEP_EXPECT differs from AFR_DEP"
    printf '%s\n' "$chk"
    local top n c
    top=$(dep_lines "$label" ' AFR_DEP_TOP .*why=destroy ')
    for n in dep_hist0:persistent dep_hist1:persistent dep_acc:persistent dep_partial:persistent dep_uav:uav dep_unknown:unknown dep_baked:cache; do
      c=$(printf '%s\n' "$top" | grep " name=\"${n%%:*}\" " | head -1)
      [ "$(field "$c" class)" = "${n##*:}" ] || bad "$label: AFR_DEP_TOP ${n%%:*} class=$(field "$c" class), expected ${n##*:}"
    done
    for n in dep_static dep_transient dep_rerender dep_scratch dep_scratch2; do
      c=$(printf '%s\n' "$top" | grep " name=\"$n\" " | head -1)
      [ -z "$c" ] || [ "$(field "$c" edge_bytes)" = 0 ] || bad "$label: AFR_DEP_TOP $n edge_bytes=$(field "$c" edge_bytes), expected none"
    done
    sub_note="$(printf '%s\n' "$chk" | tail -1)"
  }
  dep_hist_case() {  # <b_exec>
    dep_env "$1" WDB_AFR_REPORT=1
    dep_hist_run "dep-hist-$1" "${dep_env_out[@]}"
  }
  dep_hist_afr() {
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_AFR_REPORT=1
    dep_hist_run dep-hist-owner "${sdev_out[@]}"
    local n1=$sub_note
    [ -n "$(dep_lines dep-hist-owner ' AFR_INIT .*state=on ')" ] || bad "14.4: owner: no AFR_INIT state=on"
    # critique item 4: the recon's cb_both is AFR_STATS cbs_both's definition (render work Stage 2a runs on both devices)
    local sum stats
    sum=$(dep_lines dep-hist-owner ' AFR_DEP dev=' | grep -oE ' cb_both=[0-9]+' | cut -d= -f2 | awk '{s += $1} END {print s + 0}')
    stats=$(field "$(dep_lines dep-hist-owner ' AFR_STATS ' | tail -1)" cbs_both)
    [ "$sum" = "$stats" ] || bad "14.4: sum of AFR_DEP cb_both=$sum, AFR_STATS cbs_both=$stats"
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_AFR_REPORT=1
    dep_hist_run dep-hist-both "${sdev_out[@]}"
    [ -n "$(dep_lines dep-hist-both ' AFR_INIT .*state=on ')" ] || bad "14.4: both: no AFR_INIT state=on"
    sub_note="owner: $n1 cb_both=$sum=cbs_both; both: $sub_note"
  }
  dep_res() {
    dep_env full WDB_AFR_REPORT=2
    afr_run dep-res dep_history "${dep_env_out[@]}" WDB_AFR_REPORT_PERIOD_S=0
    assert_smoke dep-res "$logs/dep-res/stdout.txt" "$afr_rc" dep_history
    local res k bad_hist=0 bad_unk=0 l
    res=$(dep_lines dep-res ' AFR_DEP_RES ')
    for k in $(seq 4 $((afr_frames - 1))); do
      l=$(printf '%s\n' "$res" | grep " frame=$k kind=img " | grep ' name="dep_hist[01]" bucket=read ' | head -1)
      case "$l" in *" wq=3 rq=0 age=1"*) ;; *) bad_hist=$((bad_hist + 1)) ;; esac
      if [ $((k % 2)) -eq 1 ]; then
        printf '%s\n' "$res" | grep " frame=$k kind=img " | grep -q ' name="dep_unknown" bucket=unk ' || bad_unk=$((bad_unk + 1))
      fi
    done
    [ "$bad_hist" -eq 0 ] || bad "14.5: $bad_hist frames without AFR_DEP_RES dep_hist<i> bucket=read wq=3 rq=0 age=1"
    [ "$bad_unk" -eq 0 ] || bad "14.5: $bad_unk odd frames without AFR_DEP_RES dep_unknown bucket=unk"
    sub_note="$(printf '%s\n' "$res" | grep -c . ) AFR_DEP_RES lines"
  }
  dep_recon_mode() {
    afr_run dep-recon dep_history WDB_ENABLE=1 WDB_MODE=recon WDB_AFR_REPORT=1
    assert_smoke dep-recon "$logs/dep-recon/stdout.txt" "$afr_rc" dep_history
    local n; n=$(dep_lines dep-recon ' AFR_DEP_INIT dev=D[0-9]+ state=off reason=mode mode=recon$' | grep -c . || true)
    [ "$n" -ge 1 ] || bad "14.6: no AFR_DEP_INIT state=off reason=mode mode=recon"
    [ -z "$(dep_lines dep-recon ' (INFO|WARN|DEBUG) AFR_DEP' | grep -v ' AFR_DEP_INIT ')" ] || bad "14.6: AFR_DEP lines other than AFR_DEP_INIT under recon"
    sub_note="$n AFR_DEP_INIT state=off"
  }
  dep_bad_knob() {
    dep_env full WDB_AFR_REPORT=yes
    afr_run dep-yes dep_history "${dep_env_out[@]}"
    assert_smoke dep-yes "$logs/dep-yes/stdout.txt" "$afr_rc" dep_history
    [ -n "$(dep_lines dep-yes " WARN dep: WDB_AFR_REPORT='yes' is not 0\|1\|2; using 0")" ] || bad "14.7: no WARN naming WDB_AFR_REPORT"
    [ -z "$(dep_lines dep-yes ' (INFO|WARN|DEBUG) AFR_DEP')" ] || bad "14.7: AFR_DEP lines with a malformed knob"
  }
  dep_summary() {
    local out=$logs/dep-hist-full/summary.md rc=0
    python3 tools/log2summary.py "$logs"/dep-hist-full/layer-*.log -o "$out" || rc=$?
    [ "$rc" -eq 0 ] || bad "14.8: log2summary exited $rc"
    grep -q 'AFR dependency recon' "$out" || bad "14.8: no 'AFR dependency recon' section"
    grep -q 'Verdict' "$out" || bad "14.8: no Verdict line"
    sub_note="$(grep -m1 'Verdict' "$out" | cut -c1-120)"
  }
  dep_mt() {
    dep_env full WDB_AFR_REPORT=1
    smoke_run dep-mt "mt_record secondary mt_submit" "${dep_env_out[@]}" -- --scenario mt_record,secondary,mt_submit
    dep_init_on dep-mt
    [ -z "$(dep_lines dep-mt ' AFR_DEP dev=' | grep -v ' cb_unknown=0 ')" ] || bad "14.9: an AFR_DEP line with cb_unknown > 0"
  }
  # dep_persist <label> <scenario>: from frame 2 on every AFR_DEP has e_read_img = the bytes of an AFR_DEP_TOP class=persistent
  # image row (the scenario's inter-frame image; the accumulation resets every 32 frames, which 30 frames never reach).
  dep_persist() {
    local label=$1 scen=$2 rows bytes bad_n=0 l k
    dep_env full WDB_AFR_REPORT=1
    afr_run "$label" "$scen" "${dep_env_out[@]}" WDB_AFR_REPORT_PERIOD_S=0
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    dep_init_on "$label"
    rows=$(dep_lines "$label" ' AFR_DEP_TOP .*why=destroy .*kind=img .*class=persistent ')
    bytes=$(printf '%s\n' "$rows" | head -1 | grep -oE ' bytes=[0-9]+' | cut -d= -f2)
    [ -n "$bytes" ] || { bad "$label: no AFR_DEP_TOP image row with class=persistent"; return; }
    while IFS= read -r l; do
      k=$(field "$l" frame)
      [ -n "$k" ] && [ "$k" -ge 2 ] || continue
      [ "$(field "$l" e_read_img)" = "$bytes" ] || { bad_n=$((bad_n + 1)); [ "$bad_n" -le 3 ] && echo "  $label frame $k: e_read_img=$(field "$l" e_read_img), expected $bytes"; }
    done <<<"$(dep_lines "$label" ' AFR_DEP dev=')"
    [ "$bad_n" -eq 0 ] || bad "$label: $bad_n frames whose e_read_img is not the persistent image's $bytes bytes"
    dep_note="$dep_note $scen:persistent=$(printf '%s\n' "$rows" | grep -c .)x${bytes}B"
  }
  dep_afr_scen() {
    dep_note=""
    dep_persist dep-accum afr_dep_accum
    dep_persist dep-pingpong afr_dep_pingpong
    dep_persist dep-accum-rp afr_dep_accum_rp
    # afr_dep_mixed re-uploads its texture every frame: no image is read the frame after render wrote it.
    dep_env full WDB_AFR_REPORT=1
    afr_run dep-mixed afr_dep_mixed "${dep_env_out[@]}" WDB_AFR_REPORT_PERIOD_S=0
    assert_smoke dep-mixed "$logs/dep-mixed/stdout.txt" "$afr_rc" afr_dep_mixed
    dep_init_on dep-mixed
    local l nz=0
    while IFS= read -r l; do
      [ -n "$l" ] || continue
      [ "$(field "$l" e_read_img)" = 0 ] && [ "$(field "$l" e_rmw_img)" = 0 ] || nz=$((nz + 1))
    done <<<"$(dep_lines dep-mixed ' AFR_DEP dev=')"
    [ "$nz" -eq 0 ] || bad "14.10: afr_dep_mixed: $nz frames with observed image dependency bytes"
    [ -z "$(dep_lines dep-mixed ' AFR_DEP_TOP .*kind=img .*class=(persistent|cache) ')" ] || bad "14.10: afr_dep_mixed: a persistent / cache image row"
    sub_note="$dep_note afr_dep_mixed:none"
  }

  # 11.3 (--twin, chaos exec: docs/CHAOS_EXEC.md 5.3 item 3): twin 1 as a different card (WDBTWIN_HETERO=1, WDB_TEST_CHAOS=1), AFR
  # exec=both with WDB_AFR_VERIFY=1, pattern ab, afr_clear + afr_draw. --no-bda: wdb_smoke enables bufferDeviceAddress, which keeps a
  # chaos B record-only without address replay (H11; lavapipe has no capture/replay), and AFR needs an executing B. Asserts: hetero=1,
  # AFR_INIT state=on, handovers > 0, handover_fail=0, verify_mismatch=0, every AFR_VERIFY line tol=2 (auto under a chaos pair) and
  # exact=1 (lavapipe renders identically on both), no degrade. twin_check is not used: the twin's selection line reads match=ok
  # only for identical twins.
  twin_hetero_afr() {
    local label=afr-twin-hetero dir=$logs/afr-twin-hetero f init st n=0 nv=0 rc=0 runner=() l
    mkdir -p "$dir"
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    say "$label: wdb_smoke --no-bda --windowed --scenario afr_clear,afr_draw (WDBTWIN_HETERO=1, exec=both, verify)"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_CHAOS=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:02:00.0 \
      WDBTWIN_HETERO=1 WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab "${runner[@]}" "$smoke" \
      --no-bda --out "$dir" --timeout 120 --windowed --scenario afr_clear,afr_draw --frames "$afr_frames" --width "$afr_w" --height "$afr_h" \
      --surface-format "$afr_surface" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL)' "$dir/stdout.txt" | cut -c1-300 || true
    summary_files+=("$dir/stdout.txt")
    assert_smoke "$label" "$dir/stdout.txt" "$rc" afr_clear afr_draw
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      n=$((n + 1))
      grep -qE 'MIRROR_TOPOLOGY .* hetero=1( |$)' "$f" || bad "$label: ${f##*/}: MIRROR_TOPOLOGY lacks hetero=1"
      init=$(grep 'AFR_INIT ' "$f" | head -1 || true)
      [ "$(field "$init" state)" = on ] || bad "$label: ${f##*/}: AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason), expected on"
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$st" handovers)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: handovers=$(field "$st" handovers)"
      [ "$(field "$st" handover_fail)" = 0 ] || bad "$label: ${f##*/}: handover_fail=$(field "$st" handover_fail)"
      [ "$(field "$st" verify_mismatch)" = 0 ] || bad "$label: ${f##*/}: verify_mismatch=$(field "$st" verify_mismatch)"
      [ "$(field "$st" verify_ok)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: verify_ok=$(field "$st" verify_ok)"
      while IFS= read -r l; do
        [ -n "$l" ] || continue
        nv=$((nv + 1))
        [ "$(field "$l" tol)" = 2 ] && [ "$(field "$l" exact)" = 1 ] || bad "$label: ${f##*/}: $(printf '%s' "$l" | grep -oE 'AFR_VERIFY .*' | cut -c1-200)"
      done <<<"$(grep 'AFR_VERIFY ' "$f" || true)"
      if grep -qE 'MIRROR_B_DEGRADED|MIRROR_FALLBACK|AFR_OFF ' "$f"; then grep -hE 'MIRROR_B_DEGRADED|MIRROR_FALLBACK|AFR_OFF ' "$f" | cut -c1-200; bad "$label: ${f##*/}: degrade / fallback / AFR_OFF"; fi
    done
    [ "$n" -eq 2 ] || bad "$label: $n scenario processes with a swapchain, expected 2"
    sub_note="processes=$n verify_lines=$nv"
  }

  step11() {
    [ "$twin" -eq 1 ] || { sub_note="--twin only"; return 0; }
    run_sub 11.1 "twin: B returns DEVICE_LOST during AFR (afr_inflight)" twin_lose
    run_sub 11.2 "twin: B hangs during AFR (afr_inflight)" twin_hang
    run_sub 11.3 "twin hetero (chaos exec): AFR exec=both, verify with tol=2" twin_hetero_afr
    run_sub 11.4 "twin: BDA address replay under afr (both, owner ab)" twin_replay_afr
  }

  # ---- 13: device B abandoned at teardown (WDB_TEST_B_ABANDON) --------------------------------------------------------------
  # abandon_loop <label> <runs>: owner ab at depth 2 (the present thread, its ring entries, the transport's slots, xfer command
  # buffers and proxies all exist on B), then B is abandoned at vkDestroyDevice. Shapes, in turn: hold (B healthy until
  # vkDestroyDevice, then stalled for good on every queue before the present thread drains: the drain times out, B degrades,
  # the teardown wait times out: reason=teardown_idle_timeout) on afr_clear, afr_inflight and afr_mixed; handover+1 (the copy-out
  # stall, released at the degrade, then B abandoned at once while it may still run: reason=test) on afr_clear. Every run: no
  # crash, the scenario passes on A, no MIRROR_LEAK, b_calls_after_degrade=0, no MIRROR_B_LOST, MIRROR_B_ABANDONED with
  # pin_failed=0 and MIRROR_B_INSTANCE_KEPT in the scenario's process (under hold: in every process that brought B up).
  abandon_loop() {
    local label=$1 runs=$2 i shape scen dir f t0 t1 ms crashes=0 failures=0 ab=0 maxms=0 envs nab last
    for i in $(seq 1 "$runs"); do
      case $(( (i - 1) % 4 )) in
        0) shape=hold; scen=afr_clear; envs=(WDB_TEST_B_ABANDON=hold) ;;
        1) shape=hold; scen=afr_inflight; envs=(WDB_TEST_B_ABANDON=hold) ;;
        2) shape=hold; scen=afr_mixed; envs=(WDB_TEST_B_ABANDON=hold) ;;
        *) shape=handover+1; scen=afr_clear; envs=(WDB_TEST_B_ABANDON=1 WDB_TEST_B_STALL=handover) ;;
      esac
      t0=$(date +%s%N)
      local base=("${afr_env[@]}")
      [ "$scen" = afr_mixed ] && base=("${xfer_env[@]}")  # its upload and readback need the xfer scenarios' memory knobs
      afr_run "$label-$i" "$scen" "${base[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 "${envs[@]}"
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 )); [ "$ms" -gt "$maxms" ] && maxms=$ms
      dir=$logs/$label-$i
      if grep -qE 'crashed: SIG|SIGSEGV|SIGBUS|SIGABRT' "$dir/stdout.txt" "$dir/stderr.txt" 2>/dev/null || [ "$afr_rc" -gt 128 ]; then
        crashes=$((crashes + 1)); echo "run $i ($shape $scen): CRASH rc=$afr_rc $(grep -ohE 'crashed: [A-Z]+[^ ]*' "$dir/stdout.txt" | head -1)"
      fi
      [ "$afr_rc" -eq 0 ] || { failures=$((failures + 1)); echo "run $i ($shape $scen): rc=$afr_rc"; }
      grep -q "^SMOKE scenario=$scen result=pass " "$dir/stdout.txt" || { failures=$((failures + 1)); echo "run $i ($shape $scen): $(grep -E "^SMOKE scenario=$scen " "$dir/stdout.txt" | cut -c1-200)"; }
      nab=0
      for f in "$dir"/layer-*.log; do
        [ -f "$f" ] || continue
        if grep -qE 'MIRROR_LEAK |MIRROR_B_LOST ' "$f"; then failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: $(grep -ohE 'MIRROR_LEAK [^(]*|MIRROR_B_LOST [^ ]+' "$f" | head -1)"; fi
        grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
        twin_check "$label-$i" "$f"
        if grep -q 'MIRROR_B_ABANDONED ' "$f"; then
          nab=$((nab + 1))
          grep -q 'MIRROR_B_INSTANCE_KEPT ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: B abandoned but no MIRROR_B_INSTANCE_KEPT"; }
          if grep -qE 'MIRROR_B_ABANDONED .*pin_failed=[1-9]' "$f"; then failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: $(grep -oE 'pinned=[0-9]+ pin_failed=[0-9]+' "$f" | head -1)"; fi
          if [ "$shape" = hold ]; then
            grep -q 'MIRROR_B_ABANDONED reason=teardown_idle_timeout ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: not reason=teardown_idle_timeout"; }
          else
            grep -q 'MIRROR_B_ABANDONED reason=test ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: not reason=test"; }
          fi
        elif [ "$shape" = hold ]; then
          failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: B brought up but not abandoned under hold"
        fi
        last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
        case " $last " in *" b_calls_after_degrade=0 "*) ;; *) failures=$((failures + 1)); echo "run $i ($shape $scen): ${f##*/}: b_calls_after_degrade is not 0" ;; esac
      done
      f=$(grep -l 'AFR_SWAPCHAIN ' "$dir"/layer-*.log 2>/dev/null | head -1)
      if [ -z "$f" ] || ! grep -q 'MIRROR_B_ABANDONED ' "$f"; then failures=$((failures + 1)); echo "run $i ($shape $scen): the scenario's process did not abandon B"; fi
      ab=$((ab + nab))
      [ "$ms" -le 60000 ] || { failures=$((failures + 1)); echo "run $i ($shape $scen): took ${ms} ms"; }
    done
    echo "$label: runs=$runs crashes=$crashes failures=$failures abandoned=$ab max_ms=$maxms"
    [ "$crashes" -eq 0 ] || bad "$label: $crashes of $runs runs crashed"
    [ "$failures" -eq 0 ] || bad "$label: $failures failed check(s)"
    sub_note="runs=$runs crashes=$crashes failures=$failures abandoned=$ab max ${maxms} ms"
  }
  step13() {
    run_sub 13.1 "B abandoned at teardown, ${WDB_ABANDON_LOOPS:-8} runs, clean exit" abandon_loop afr-abandon "${WDB_ABANDON_LOOPS:-8}"
  }
  # ---- step 15: Stage 2b P4, results from the device that did the work ---------------------------------------------
  # res_run <label> <scenario> [ENV=VAL...]: an afr_dep_* scenario under afr exec=owner pattern ab without WDB_TEST_MEM (the extra
  # environment comes last and wins). Sets res_log (the scenario's layer log), res_st (its final AFR_STATS) and res_rs (its final
  # AFR_RESULTS, "" when none).
  res_px_check() {  # <layer log> <stdout> <scenario>: AFR_FRAME owner=b px0 / pxc against AFR_EXPECT (either byte order)
    awk -v scen="$3" '
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function same(got, want) { got = norm(got); return got == want || got == rev(want) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT / && kv($0, "scenario") == scen) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" { f = kv($0, "frame") + 0; checked++; if (!(f in e0) || !same(kv($0, "px0"), e0[f]) || !same(kv($0, "pxc"), ec[f])) bad++ }
      END { printf "checked=%d bad=%d\n", checked, bad }' "$2" "$1"
  }
  res_run() {
    local label=$1 scen=$2; shift 2
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug "$@"
    afr_run "$label" "$scen" "${sdev_out[@]}"
    res_log=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    [ -n "$res_log" ] || { bad "$label: no layer log of the scenario"; res_log=/dev/null; }
    res_st=$(grep 'AFR_STATS ' "$res_log" | tail -1 || true)
    res_rs=$(grep 'AFR_RESULTS why=' "$res_log" | tail -1 || true)
    res_init=$(grep 'AFR_RESULTS_INIT ' "$res_log" | head -1 || true)
    twin_check "$label" "$res_log"
    if grep -q 'MIRROR_LEAK ' "$res_log"; then bad "$label: MIRROR_LEAK"; fi
    if grep -q 'AFR_RESULTS_PLAN_ERROR' "$res_log"; then bad "$label: AFR_RESULTS_PLAN_ERROR"; fi
    case " $(grep 'MIRROR_STATS ' "$res_log" | tail -1) " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: b_calls_after_degrade is not 0" ;; esac
  }
  rv() { local v; v=$(field "$res_rs" "$1"); printf '%s' "${v:--1}"; }
  sv() { local v; v=$(field "$res_st" "$1"); printf '%s' "${v:--1}"; }
  # The common results assertions of a run with results tracking on and B healthy to the end.
  res_on_checks() {  # <label>
    local label=$1 k
    [ "$(field "$res_init" results)" = on ] || bad "$label: AFR_RESULTS_INIT results=$(field "$res_init" results) reason=$(field "$res_init" reason), expected on"
    [ -n "$res_rs" ] || { bad "$label: no AFR_RESULTS line"; return 0; }
    case "$res_rs" in *"why=destroy"*) ;; *) bad "$label: the last AFR_RESULTS line is not why=destroy" ;; esac
    [ "$(rv rb_lost)" = 0 ] || bad "$label: rb_lost=$(rv rb_lost)"
    [ "$(rv q_lost)" = 0 ] || bad "$label: q_lost=$(rv q_lost)"
    [ "$(rv rb_undelivered)" = 0 ] || bad "$label: rb_undelivered=$(rv rb_undelivered) at destroy"
    [ $(( $(rv rb_delivered) + $(rv rb_lost) )) -eq "$(rv rb_recs)" ] || bad "$label: rb_delivered=$(rv rb_delivered) + rb_lost=$(rv rb_lost) != rb_recs=$(rv rb_recs)"
    [ "$(rv pair_fail)" = 0 ] || bad "$label: pair_fail=$(rv pair_fail)"
    for k in rb_no_fence rb_fence_timeout res_no_slot both_rb_unpaired both_rb_shadow both_rb_unsized both_rec_full both_queue_overflow; do
      [ "$(rv $k)" = 0 ] || bad "$label: $k=$(rv $k)"
    done
    if grep -q 'MIRROR_B_DEGRADED ' "$res_log"; then bad "$label: MIRROR_B_DEGRADED"; fi
    [ "$(sv state)" = on ] || bad "$label: AFR_STATS state=$(sv state) off_reason=$(sv off_reason)"
    local px; px=$(res_px_check "$res_log" "$logs/$label/stdout.txt" "$2")
    [ "$(printf '%s' "$px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)" = 0 ] || bad "$label: handed-over frames differ from AFR_EXPECT ($px)"
    case $px in *"checked=0 "*) bad "$label: no AFR_FRAME owner=b line" ;; esac
  }
  res_readback() {  # 15.1
    res_run res-readback afr_dep_readback
    assert_smoke res-readback "$logs/res-readback/stdout.txt" "$afr_rc" afr_dep_readback
    res_on_checks res-readback afr_dep_readback
    [ "$(rv pairs)" -gt 0 ] || bad "res-readback: pairs=$(rv pairs)"
    [ "$(rv rb_recs)" -gt 0 ] || bad "res-readback: rb_recs=$(rv rb_recs)"
    [ "$(rv res_cbs_b)" -gt 0 ] || bad "res-readback: res_cbs_b=$(rv res_cbs_b)"
    [ "$(rv rb_flush_wait)" -gt 0 ] || bad "res-readback: rb_flush_wait=$(rv rb_flush_wait)"
    [ "$(sv cbs_both)" = 0 ] || bad "res-readback: cbs_both=$(sv cbs_both)"
    [ "$(sv a_cbs_skipped)" -gt 0 ] || bad "res-readback: a_cbs_skipped=$(sv a_cbs_skipped): the B frames' readback did not run on B alone"
    sub_note="pairs=$(rv pairs) rb_recs=$(rv rb_recs) delivered=$(rv rb_delivered) wait=$(rv rb_flush_wait) poll=$(rv rb_flush_poll) recopy=$(rv rb_recopy) copy_us_max=$(rv rb_copy_us_max)"
  }
  res_late() {  # 15.2
    res_run res-late afr_dep_readback WDB_AFR_PATTERN=ba WDB_TEST_AFR_RB_LATE=1
    assert_smoke res-late "$logs/res-late/stdout.txt" "$afr_rc" afr_dep_readback
    res_on_checks res-late afr_dep_readback
    [ "$(field "$res_init" late)" = 1 ] || bad "res-late: AFR_RESULTS_INIT late=$(field "$res_init" late)"
    [ "$(rv rb_flush_present)" = 0 ] && [ "$(rv rb_flush_poll)" = 0 ] || bad "res-late: rb_flush_present=$(rv rb_flush_present) rb_flush_poll=$(rv rb_flush_poll), expected 0"
    [ "$(rv rb_flush_wait)" -gt 0 ] || bad "res-late: rb_flush_wait=$(rv rb_flush_wait)"
    sub_note="rb_recs=$(rv rb_recs) wait=$(rv rb_flush_wait) idle=$(rv rb_flush_idle)"
  }
  res_noncoherent() {  # 15.3
    res_run res-noncoh afr_dep_readback WDB_TEST_MEM=noncoherent
    assert_smoke res-noncoh "$logs/res-noncoh/stdout.txt" "$afr_rc" afr_dep_readback
    res_on_checks res-noncoh afr_dep_readback
    [ "$(rv rb_recs)" -gt 0 ] || bad "res-noncoh: rb_recs=$(rv rb_recs)"
    sub_note="pairs=$(rv pairs) rb_recs=$(rv rb_recs) delivered=$(rv rb_delivered)"
  }
  res_off() {  # 15.4
    res_run res-off afr_dep_readback WDB_AFR_RESULTS=off
    assert_smoke res-off "$logs/res-off/stdout.txt" "$afr_rc" afr_dep_readback
    [ -z "$res_rs" ] || bad "res-off: an AFR_RESULTS line with WDB_AFR_RESULTS=off"
    [ "$(field "$res_init" reason)" = knob_off ] || bad "res-off: AFR_RESULTS_INIT reason=$(field "$res_init" reason), expected knob_off"
    [ "$(sv cbs_both)" -gt 0 ] || bad "res-off: cbs_both=$(sv cbs_both), Stage 2a runs the readback on both devices"
    sub_note="cbs_both=$(sv cbs_both) a_cbs_skipped=$(sv a_cbs_skipped)"
  }
  res_both() {  # 15.5
    res_run res-both afr_dep_readback WDB_AFR_EXEC=both WDB_AFR_VERIFY=1
    assert_smoke res-both "$logs/res-both/stdout.txt" "$afr_rc" afr_dep_readback
    [ -z "$res_rs" ] || bad "res-both: an AFR_RESULTS line under exec=both"
    [ "$(field "$res_init" reason)" = exec_both ] || bad "res-both: AFR_RESULTS_INIT reason=$(field "$res_init" reason), expected exec_both"
    [ "$(sv verify_mismatch)" = 0 ] || bad "res-both: verify_mismatch=$(sv verify_mismatch)"
    sub_note="verify_ok=$(sv verify_ok)"
  }
  res_occlusion() {  # 15.6
    res_run res-occl afr_dep_occlusion
    assert_smoke res-occl "$logs/res-occl/stdout.txt" "$afr_rc" afr_dep_occlusion
    res_on_checks res-occl afr_dep_occlusion
    [ "$(rv q_pools)" -ge 1 ] || bad "res-occl: q_pools=$(rv q_pools)"
    [ "$(rv q_get_b)" -gt 0 ] || bad "res-occl: q_get_b=$(rv q_get_b)"
    [ "$(rv q_ends_b)" -gt 0 ] || bad "res-occl: q_ends_b=$(rv q_ends_b)"
    [ "$(rv both_query_probation)" -gt 0 ] && [ "$(rv both_query_probation)" -le $((2 * $(rv q_pools))) ] || bad "res-occl: both_query_probation=$(rv both_query_probation) for q_pools=$(rv q_pools)"
    [ "$(sv cbs_both)" = "$(rv both_query_probation)" ] || bad "res-occl: cbs_both=$(sv cbs_both) != both_query_probation=$(rv both_query_probation): queries still force both after probation"
    [ "$(rv both_query_cross)" = 0 ] || bad "res-occl: both_query_cross=$(rv both_query_cross)"
    sub_note="q_get=$(rv q_get) q_get_b=$(rv q_get_b) q_ends_b=$(rv q_ends_b) probation=$(rv both_query_probation)"
  }
  # 15.12 (integration of P4 and P5): with the recon on, its cb_both / both_* (summed over the AFR_DEP lines of the scenario's
  # process) are P4's own submit decision: cb_both = AFR_STATS cbs_both and each reason group = the AFR_RESULTS both_* it maps
  # from (dep.cpp forced_of). P4 counts one per reason bit, the recon one per command buffer and group: equal while no command
  # buffer carries two reasons of one group, which holds for these scenarios.
  res_recon() {
    local scen label k v want notes=""
    for scen in afr_dep_occlusion afr_dep_occlusion_copy afr_dep_readback dep_history; do
      label=res-recon-${scen#afr_}
      res_run "$label" "$scen" WDB_AFR_REPORT=1
      assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
      [ -n "$res_rs" ] || { bad "$label: no AFR_RESULTS line"; continue; }
      rsum() { grep 'AFR_DEP dev=' "$res_log" | grep -oE " $1=[0-9]+" | cut -d= -f2 | awk '{s += $1} END {print s + 0}'; }
      [ "$(rsum cb_both)" = "$(sv cbs_both)" ] || bad "$label: recon cb_both=$(rsum cb_both), AFR_STATS cbs_both=$(sv cbs_both)"
      for k in "both_query:both_query_other both_query_probation both_query_cross" "both_ts:both_timestamp" "both_event:both_event" \
               "both_readback:both_rb_unpaired both_rb_shadow both_rb_unsized both_rb_storage both_rb_gpu_read" \
               "both_other:both_rec_full both_ring_full both_other both_queue_overflow"; do
        want=0
        for v in ${k#*:}; do want=$((want + $(rv "$v"))); done
        [ "$(rsum "${k%%:*}")" = "$want" ] || bad "$label: recon ${k%%:*}=$(rsum "${k%%:*}"), AFR_RESULTS ${k#*:} sum to $want"
      done
      notes="$notes ${scen#afr_}:cb_both=$(rsum cb_both)"
    done
    sub_note="${notes# }"
  }
  res_occlusion_copy() {  # 15.7
    res_run res-occl-copy afr_dep_occlusion_copy
    assert_smoke res-occl-copy "$logs/res-occl-copy/stdout.txt" "$afr_rc" afr_dep_occlusion_copy
    res_on_checks res-occl-copy afr_dep_occlusion_copy
    [ "$(rv q_get_b)" -gt 0 ] || bad "res-occl-copy: q_get_b=$(rv q_get_b)"
    [ "$(rv rb_recs)" -gt 0 ] || bad "res-occl-copy: rb_recs=$(rv rb_recs)"
    [ "$(rv rb_bytes)" -gt 0 ] || bad "res-occl-copy: rb_bytes=$(rv rb_bytes): the query copy into readback memory was not recorded"
    [ "$(sv cbs_both)" = "$(rv both_query_probation)" ] || bad "res-occl-copy: cbs_both=$(sv cbs_both) != both_query_probation=$(rv both_query_probation)"
    sub_note="q_get_b=$(rv q_get_b) rb_recs=$(rv rb_recs) rb_bytes=$(rv rb_bytes)"
  }
  res_timestamps() {  # 15.8
    res_run res-ts afr_dep_timestamps
    assert_smoke res-ts "$logs/res-ts/stdout.txt" "$afr_rc" afr_dep_timestamps
    res_on_checks res-ts afr_dep_timestamps
    [ "$(rv q_pools)" = 0 ] || bad "res-ts: q_pools=$(rv q_pools): a timestamp pool is covered without WDB_AFR_TS=raw"
    [ "$(rv q_get)" = 0 ] || bad "res-ts: q_get=$(rv q_get)"
    sub_note="both_timestamp=$(rv both_timestamp) cbs_both=$(sv cbs_both)"
  }
  res_ts_raw() {  # 15.9
    res_run res-ts-raw afr_dep_timestamps WDB_AFR_TS=raw
    assert_smoke res-ts-raw "$logs/res-ts-raw/stdout.txt" "$afr_rc" afr_dep_timestamps
    res_on_checks res-ts-raw afr_dep_timestamps
    [ "$(field "$res_init" ts)" = raw ] || bad "res-ts-raw: AFR_RESULTS_INIT ts=$(field "$res_init" ts)"
    [ "$(rv q_pools)" -ge 1 ] || bad "res-ts-raw: q_pools=$(rv q_pools)"
    [ "$(rv q_get)" -gt 0 ] || bad "res-ts-raw: q_get=$(rv q_get)"
    [ "$(rv both_timestamp)" = 0 ] || bad "res-ts-raw: both_timestamp=$(rv both_timestamp)"
    sub_note="q_pools=$(rv q_pools) q_get=$(rv q_get) q_get_b=$(rv q_get_b)"
  }
  res_ring() {  # 15.10
    res_run res-ring afr_dep_readback WDB_TEST_AFR_RING=1 WDB_TEST_AFR_RB_LATE=1
    assert_smoke res-ring "$logs/res-ring/stdout.txt" "$afr_rc" afr_dep_readback
    res_on_checks res-ring afr_dep_readback
    [ "$(field "$res_init" ring_recs)" = 1 ] || bad "res-ring: AFR_RESULTS_INIT ring_recs=$(field "$res_init" ring_recs)"
    sub_note="rb_recs=$(rv rb_recs) both_ring_full=$(rv both_ring_full) cbs_both=$(sv cbs_both)"
  }
  res_stall() {  # 15.11: B stops at the handover; the records of its frames are lost (one bad frame each), never leaked or hung on
    local label=res-stall t0 t1 ms bad_frames
    t0=$(date +%s%N)
    res_run $label afr_dep_readback WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_B_LAG_MS=2000 WDB_WAIT_LIMIT_MS=2000
    t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
    [ "$ms" -le 60000 ] || bad "$label: took ${ms} ms"
    [ "$afr_rc" -ne 124 ] && [ "$afr_rc" -ne 137 ] || bad "$label: wdb_smoke timed out"
    grep -q 'MIRROR_TEST_B_STALL injected' "$res_log" || bad "$label: the stall was not injected"
    grep -q 'AFR_OFF ' "$res_log" || bad "$label: no AFR_OFF"
    grep -q 'MIRROR_B_DEGRADED ' "$res_log" || bad "$label: no MIRROR_B_DEGRADED"
    [ -n "$res_rs" ] || bad "$label: no AFR_RESULTS line"
    [ "$(rv rb_undelivered)" = 0 ] || bad "$label: rb_undelivered=$(rv rb_undelivered) at destroy"
    [ $(( $(rv rb_delivered) + $(rv rb_lost) )) -eq "$(rv rb_recs)" ] || bad "$label: rb_delivered=$(rv rb_delivered) + rb_lost=$(rv rb_lost) != rb_recs=$(rv rb_recs)"
    bad_frames=$(field "$(grep '^AFR_SELFCHECK ' "$logs/$label/stdout.txt" | head -1)" bad); bad_frames=${bad_frames:-0}
    [ "$bad_frames" -le 2 ] || bad "$label: $bad_frames frames read stale bytes (at most 2: the frames in flight when B stopped)"
    sub_note="${ms} ms rb_recs=$(rv rb_recs) delivered=$(rv rb_delivered) lost=$(rv rb_lost) self_bad=$bad_frames"
  }
  step15() {
    run_sub 15.1 "results: afr_dep_readback, owner ab" res_readback
    run_sub 15.2 "results: readback, pattern ba, mandatory points only" res_late
    run_sub 15.3 "results: readback, non-coherent sides" res_noncoherent
    run_sub 15.4 "results: WDB_AFR_RESULTS=off is Stage 2a" res_off
    run_sub 15.5 "results: exec=both + verify has no results tracking" res_both
    run_sub 15.6 "results: afr_dep_occlusion, queries answered by B" res_occlusion
    run_sub 15.7 "results: afr_dep_occlusion_copy, query copy into readback" res_occlusion_copy
    run_sub 15.8 "results: afr_dep_timestamps stay on both devices" res_timestamps
    run_sub 15.9 "results: WDB_AFR_TS=raw covers the timestamp pool" res_ts_raw
    run_sub 15.10 "results: record ring of 1, mandatory points only" res_ring
    run_sub 15.11 "results: B stall at the handover (degrade)" res_stall
    run_sub 15.12 "results and the recon agree on what ran on both devices" res_recon
  }

  # ---- Stage 2b P10 -------------------------------------------------------------------------------------------------
  # p10_mem <label> <min cached_ranges|0>: the scenario's layer log (the one with the most cached_ranges: wdb_smoke's diagnostics
  # child has a device too): MIRROR_MEM_INIT cached_src=1, MIRROR_MEM_TOTAL figures (min 0: cached_ranges must be 0).
  p10_mem() {
    local label=$1 min=$2 f="" g ini tot r best=-1 v
    for g in "$logs/$label"/layer-*.log; do
      [ -f "$g" ] || continue
      v=$(field "$(grep 'MIRROR_MEM_TOTAL ' "$g" | tail -1 || true)" cached_ranges); v=${v:--1}
      [ "$v" -gt "$best" ] && { best=$v; f=$g; }
    done
    [ -n "$f" ] || { bad "$label: no layer log with MIRROR_MEM_TOTAL"; return 0; }
    ini=$(grep 'MIRROR_MEM_INIT ' "$f" | head -1 || true); tot=$(grep 'MIRROR_MEM_TOTAL ' "$f" | tail -1 || true)
    r=$(field "$tot" cached_ranges); r=${r:--1}
    if [ "$min" -gt 0 ]; then
      [ "$(field "$ini" cached_src)" = 1 ] || bad "$label: MIRROR_MEM_INIT cached_src=$(field "$ini" cached_src), expected 1"
      [ "$r" -ge "$min" ] || bad "$label: MIRROR_MEM_TOTAL cached_ranges=$r, expected >= $min"
    else
      [ "$r" = 0 ] || bad "$label: MIRROR_MEM_TOTAL cached_ranges=$r, expected 0"
    fi
    [ "$(field "$tot" cached_lost)" = 0 ] || bad "$label: cached_lost=$(field "$tot" cached_lost)"
    sub_note="$sub_note cached_cbs=$(field "$tot" cached_cbs) cached_ranges=$r cached_bytes=$(field "$tot" cached_bytes) cached_overflows=$(field "$tot" cached_overflows) copy_us=$(field "$tot" cached_copy_us)"
  }
  p10_base=(WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug)
  p10_case() {  # <label> <scenario> <kind> <verify 0|1> [ENV=VAL...]
    local label=$1 scen=$2 kind=$3 verify=$4; shift 4
    sdev "${p10_base[@]}" "$@"
    afr_run "$label" "$scen" "${sdev_out[@]}"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
    afr_assert "$label" "$scen" "$kind" "$verify"
    p10_mem "$label" "$((afr_frames / 3))"
  }
  p10_mirror() {
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug
    afr_plain_run p10-mirror afr_cached_upload "${sdev_out[@]}"
    p10_mem p10-mirror "$afr_frames"
  }
  p10_xfer() {
    local s notes=""
    for s in afr_mixed afr_secondary; do
      sub_note=""
      p10_case "p10-$s" "$s" ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
      notes="$notes $s:[$sub_note]"
    done
    sub_note=${notes# }
  }
  p10_off() {
    local label=p10-off res chk bd f
    sdev "${p10_base[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_CACHED_SRC=off
    afr_run "$label" afr_cached_upload "${sdev_out[@]}"
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "$label: no layer log of the scenario"; return 0; }
    res=$(afr_px_check "$f" "$logs/$label/stdout.txt" afr_cached_upload 0)
    chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); bd=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${chk:-0}" -gt 0 ] || bad "$label: no AFR_FRAME owner=b line"
    [ "${bd:-0}" -gt 0 ] || bad "$label: every B frame is right with WDB_CACHED_SRC=off: 16.3 proves nothing"
    p10_mem "$label" 0
    sub_note="px_checked=$chk px_bad=$bd$sub_note"
  }
  step16() {
    run_sub 16.1 "P10: afr_cached_upload, mirror b_exec=full" p10_mirror
    run_sub 16.2 "P10: afr_cached_upload, exec=both + verify" p10_case p10-both afr_cached_upload both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1
    run_sub 16.3 "P10: afr_cached_upload, owner ab" p10_case p10-owner afr_cached_upload ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    run_sub 16.4 "P10: afr_cached_upload, owner pattern b" p10_case p10-b afr_cached_upload b 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b
    run_sub 16.5 "P10: afr_cached_upload, non-coherent sides" p10_case p10-noncoh afr_cached_upload ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_MEM=noncoherent
    run_sub 16.6 "P10: afr_mixed, afr_secondary without the token" p10_xfer
    run_sub 16.7 "P10: negative control, WDB_CACHED_SRC=off" p10_off
  }

  # ---- step 21: the WDB_LIVE switch (docs/MEAT3.md "The switch") ----------------------------------------------------
  # live_case <label> <scenario> <flip_back 0|1> [ENV=VAL...]: WDB_CONFIG holds WDB_LIVE=on; 0.2 s after the scenario's
  # swapchain exists the file is rewritten to WDB_LIVE=off (and, with flip_back, back to on 0.4 s later). The scenario must
  # pass with every frame (AFR_EXPECT count), AFR must turn off with reason=live_off mid-run, every B frame must still be
  # presented (presents_deferred_b = frames_b), no handover failure, no present error, the final statistics live=off.
  live_case() {
    local label=$1 scen=$2 back=$3; shift 3
    local dir=$logs/$label cfgd=/tmp/wdb-live-conf cfg w f ff fb pdb st
    cfg=$cfgd/$label.conf
    install -d -m 0755 "$cfgd"; printf 'WDB_LIVE=on\n' >"$cfg"; chmod 0644 "$cfg"
    mkdir -p "$dir"; rm -f "$dir"/layer-*.log
    ( for _ in $(seq 1 1200); do grep -qs ' AFR_SWAPCHAIN sc=0x' "$dir"/layer-*.log && break; sleep 0.05; done
      sleep 0.2; printf 'WDB_LIVE=off\n' >"$cfg"
      if [ "$back" -eq 1 ]; then sleep 0.4; printf 'WDB_LIVE=on\n' >"$cfg"; fi ) &
    w=$!
    # LIVE_RESULTS (21.7 / 21.8): step 15's environment (no WDB_TEST_MEM=shadow_cached: under it the readback memory is a
    # shadow, MIRROR_ASSERT shadow_gpu_write, and B never owes a result: pairs=0)
    local -a envs=("${afr_env[@]}")
    if [ -n "${LIVE_RESULTS:-}" ]; then
      sdev WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug
      envs=("${sdev_out[@]}")
    fi
    afr_run "$label" "$scen" "${envs[@]}" WDB_CONFIG="$cfg" "$@"
    wait "$w" || true
    assert_smoke "$label" "$dir/stdout.txt" "$afr_rc" "$scen"
    local n; n=$(grep -c "^AFR_EXPECT scenario=$scen " "$dir/stdout.txt" || true)
    [ "$n" -eq "$afr_frames" ] || bad "$label: $n AFR_EXPECT lines, expected $afr_frames (a frame lost)"
    grep -h ' LIVE_\| AFR_OFF ' "$dir"/layer-*.log | sed -E 's/^.* (LIVE_|AFR_OFF)/\1/' | cut -c1-200 || true
    grep -qh ' LIVE_OFF requested source=reload' "$dir"/layer-*.log || bad "$label: no LIVE_OFF requested line"
    f=$(grep -ohE ' AFR_OFF dev=D[0-9]+ reason=live_off frame=[0-9]+' "$dir"/layer-*.log | head -1 | grep -oE '[0-9]+$' || true)
    [ -n "$f" ] || bad "$label: no AFR_OFF reason=live_off"
    if grep -qhE ' AFR_OFF .*reason=(handover|internal|b_degraded|b_incomplete)' "$dir"/layer-*.log; then bad "$label: AFR turned off for another reason too"; fi
    local L; L=$(grep -l ' AFR_SWAPCHAIN sc=0x' "$dir"/layer-*.log | head -1 || true)
    [ -n "$L" ] || { bad "$label: no layer log with a swapchain"; return 0; }
    st=$(grep -h ' AFR_STATS why=destroy' "$L" | tail -1)
    ff=$(printf '%s' "$st" | grep -oE ' frames=[0-9]+' | cut -d= -f2); fb=$(printf '%s' "$st" | grep -oE ' frames_b=[0-9]+' | cut -d= -f2)
    pdb=$(printf '%s' "$st" | grep -oE ' presents_deferred_b=[0-9]+' | cut -d= -f2)
    [ "${ff:-0}" -eq "$afr_frames" ] || bad "$label: AFR_STATS frames=$ff, expected $afr_frames"
    [ -n "$f" ] && { [ "$f" -gt 0 ] && [ "$f" -lt "$afr_frames" ] || bad "$label: the switch acted at frame $f, not mid-run (0..$afr_frames)"; }
    [ "${fb:-0}" -gt 0 ] || bad "$label: frames_b=0: B rendered nothing before the switch"
    printf '%s' "$st" | grep -q ' handover_fail=0 ' || bad "$label: handover_fail is not 0"
    printf '%s' "$st" | grep -q ' pt_present_errors=0 ' || bad "$label: pt_present_errors is not 0"
    if printf '%s' "$st" | grep -q ' depth=[1-9]'; then [ "${pdb:-x}" = "$fb" ] || bad "$label: presents_deferred_b=$pdb != frames_b=$fb (a queued B frame dropped)"; fi
    if [ "$back" -eq 1 ]; then
      printf '%s' "$st" | grep -qE ' live=off_restart_needed( |$)' || bad "$label: the final AFR_STATS is not live=off_restart_needed"
      [ "$(grep -c ' LIVE_ON_RESTART_NEEDED ' "$L")" -eq 1 ] || bad "$label: expected exactly one LIVE_ON_RESTART_NEEDED"
    else
      printf '%s' "$st" | grep -qE ' live=off( |$)' || bad "$label: the final AFR_STATS is not live=off"
    fi
    grep -h ' MIRROR_STATS why=destroy' "$L" | tail -1 | grep -q ' b_calls_after_degrade=0 ' || bad "$label: b_calls_after_degrade is not 0"
    # "Off" means B is idle: after the AFR_OFF line, B is put to rest (MIRROR_B_DEGRADED reason=live_off ... waited_presents=)
    # once nothing it owes is outstanding; B's submit counter is frozen from then on (every later MIRROR_STATS line).
    local dl ol wp bs bad_bs
    ol=$(grep -nE ' AFR_OFF dev=D[0-9]+ reason=live_off' "$L" | head -1 | cut -d: -f1)
    dl=$(grep -nE ' MIRROR_B_DEGRADED reason=live_off .* waited_presents=[0-9]+' "$L" | head -1 | cut -d: -f1)
    [ -n "$dl" ] || bad "$label: no MIRROR_B_DEGRADED reason=live_off ... waited_presents= (B not put to rest)"
    [ -n "$dl" ] && [ -n "$ol" ] && { [ "$dl" -gt "$ol" ] || bad "$label: B degraded before the AFR_OFF line"; }
    wp=$(grep -ohE ' MIRROR_B_DEGRADED reason=live_off .* waited_presents=[0-9]+' "$L" | head -1 | grep -oE '[0-9]+$' || true)
    grep -h ' MIRROR_STATS why=destroy' "$L" | tail -1 | grep -q ' b_state=degraded ' || bad "$label: the final MIRROR_STATS is not b_state=degraded"
    if grep -hE ' MIRROR_B_(DEGRADED|LOST) ' "$L" | grep -qv ' reason=live_off '; then bad "$label: B degraded or lost for another reason"; fi
    bs=$(grep -h ' MIRROR_STATS why=destroy' "$L" | tail -1 | grep -oE ' b_submits=[0-9]+' | cut -d= -f2)
    if [ -n "$dl" ]; then
      bad_bs=$(tail -n "+$dl" "$L" | grep ' MIRROR_STATS ' | grep -oE ' b_submits=[0-9]+' | cut -d= -f2 | grep -vx "${bs:-x}" | head -1 || true)
      [ -z "$bad_bs" ] || bad "$label: B's submit counter moved after the degrade (b_submits=$bad_bs, final $bs)"
    fi
    if [ -n "${LIVE_RESULTS:-}" ]; then  # the scenario owes results from B (LIVE_RESULTS names the counter): none lost
      local rr rv; rr=$(grep -h ' AFR_RESULTS why=destroy' "$L" | tail -1)
      [ -n "$rr" ] || bad "$label: no AFR_RESULTS line"
      rv=$(printf '%s' "$rr" | grep -oE " $LIVE_RESULTS=[0-9]+" | cut -d= -f2)
      [ "${rv:-0}" -gt 0 ] || bad "$label: AFR_RESULTS $LIVE_RESULTS=${rv:-?}: B never delivered a result before the flip"
      printf '%s' "$rr" | grep -qE ' q_lost=0( |$)' || bad "$label: a query result was lost (q_lost)"
      printf '%s' "$rr" | grep -qE ' rb_lost=0( |$)' || bad "$label: a readback was lost (rb_lost)"
      printf '%s' "$rr" | grep -qE ' rb_undelivered=0( |$)' || bad "$label: a readback was left undelivered"
    fi
    sub_note="off at frame $f of $afr_frames, frames_b=$fb presents_deferred_b=$pdb, B at rest after ${wp:-?} presents, b_submits=$bs"
  }
  live_mode_off() {  # 21.4: WDB_MODE=off is a pass-through: no AFR_INIT, no wdb-live thread, the scenario passes
    local label=live-mode-off
    afr_run "$label" afr_draw WDB_ENABLE=1 WDB_MODE=off WDB_CONFIG=/tmp/wdb-live-conf/none.conf
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_draw
    grep -qh ' WDB_OFF mode=off' "$logs/$label"/layer-*.log || bad "$label: no WDB_OFF line"
    if grep -qhE ' (AFR_INIT|LIVE_INIT|MIRROR_ICD) ' "$logs/$label"/layer-*.log; then bad "$label: the layer did more than pass through"; fi
    sub_note="WDB_OFF, pass-through"
  }
  step21() {
    local afr_frames=${WDB_LIVE_FRAMES:-3000}  # lavapipe presents 600-1000 frames a second here: the flips need the run to last
    run_sub 21.1 "WDB_LIVE off mid-run: afr_draw, owner, depth 2" live_case live-draw afr_draw 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2
    run_sub 21.2 "WDB_LIVE off mid-run: afr_deep, owner, depth 2" live_case live-deep afr_deep 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2
    run_sub 21.3 "WDB_LIVE off then on: restart needed, once" live_case live-back afr_draw 1 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2
    run_sub 21.4 "WDB_MODE=off: pass-through" live_mode_off
    run_sub 21.5 "WDB_LIVE off mid-run, B at rest: afr_draw, owner, depth 0" live_case live-draw-d0 afr_draw 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=0
    run_sub 21.6 "WDB_LIVE off mid-run, B at rest: afr_deep, owner, depth 0" live_case live-deep-d0 afr_deep 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=0
    LIVE_RESULTS=q_get_b run_sub 21.7 "WDB_LIVE off mid-run with query results owed by B: afr_dep_occlusion, depth 2" live_case live-occl afr_dep_occlusion 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2
    LIVE_RESULTS=rb_delivered run_sub 21.8 "WDB_LIVE off mid-run with readback owed by B: afr_dep_readback, depth 2" live_case live-rb afr_dep_readback 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2
  }

  # ---- Step 22: afr_gamelike, the game-like tuning workload (tools/wdb_smoke/sc_afr_gamelike.cpp) at a tiny size ------------
  # Its image is lit + a history term that reads last frame's target, so under exec=owner a device that did not render the
  # previous frame shows a wrong pixel unless the dependency is synchronised (P6's profile).
  gl_args=(--gl-draws 64 --gl-threads 2 --gl-upload-mb 1 --gl-upload-every 3 --gl-passes 2)
  gl_line() {  # <label>: the AFR_GAMELIKE line exists and the application's own self-check (when on) found no bad frame
    local out=$logs/$1/stdout.txt
    grep -q '^AFR_GAMELIKE ' "$out" || bad "$1: no AFR_GAMELIKE line"
    if grep -q '^AFR_SELFCHECK ' "$out"; then grep -q '^AFR_SELFCHECK scenario=afr_gamelike .* bad=0 ' "$out" || bad "$1: $(grep -h '^AFR_SELFCHECK ' "$out")"; fi
    grep -h '^AFR_GAMELIKE ' "$out" | cut -c1-300 || true
  }
  gl_plain() {  # 22.1
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_args[@]}")
    afr_plain_run gl-plain afr_gamelike; gl_line gl-plain
    afr_smoke_extra=("${gl_args[@]}" --gl-history off --gl-threads 1 --gl-queries off)
    afr_plain_run gl-plain-nohist afr_gamelike; gl_line gl-plain-nohist
  }
  gl_mirror() {  # 22.2
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_args[@]}")
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
    afr_plain_run gl-mirror afr_gamelike "${sdev_out[@]}"; gl_line gl-mirror; assert_mirror gl-mirror full
  }
  gl_both() {  # 22.3
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_args[@]}")
    # The application's readback is off here: on lavapipe under WDB_TEST_MEM=shadow_cached it reads zeros with exec=both (an open
    # finding; on the RTX 5080 it reads the right words); the layer's verification and AFR_FRAME against AFR_EXPECT are the oracle.
    afr_case gl-both afr_gamelike both 1 WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_SMOKE_SELFCHECK=0; gl_line gl-both
  }
  # 22.4 / 22.5: exec=owner ab, the application's readback, queries, the device-local draw buffer and the upload off: each would run
  # every frame on both devices on lavapipe (its only memory type is host-visible, so any GPU buffer write is readback class).
  gl_owner_args=(--gl-draws 64 --gl-threads 2 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0)
  gl_owner_px() {  # <label>: prints the AFR_FRAME owner=b check of the scenario's process as "checked=<n> bad=<n>"
    local f
    for f in "$logs/$1"/layer-*.log; do
      grep -q 'AFR_SWAPCHAIN ' "$f" 2>/dev/null || continue
      afr_px_check "$f" "$logs/$1/stdout.txt" afr_gamelike 1 | tail -1
    done
  }
  gl_owner_nosync() {  # 22.4: the negative control: no dependency synchronisation, the history is wrong on B's frames
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_owner_args[@]}") res bd
    afr_run gl-owner-nosync afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_DEPSYNC=off
    assert_smoke gl-owner-nosync "$logs/gl-owner-nosync/stdout.txt" "$afr_rc" afr_gamelike
    res=$(gl_owner_px gl-owner-nosync); echo "gl-owner-nosync: $res"
    bd=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2); bd=${bd:-0}
    [ "$bd" -gt 0 ] || bad "gl-owner-nosync: every B frame equals AFR_EXPECT without dependency synchronisation ($res): the history term does not reach B's pixels"
    local cb; cb=$(grep -h ' AFR_STATS ' "$logs"/gl-owner-nosync/layer-*.log | grep -v ' frames=0 ' | tail -1 | grep -oE 'cbs_both=[0-9]+' || true)
    sub_note="$res (bad > 0 expected) $cb"
  }
  gl_owner_sync() {  # 22.5: with P6's profile: every B frame right
    grep -q 'WDB_AFR_PROFILE' "$B/libVkLayer_wdb_afr.so" || { bad "gl-owner-sync: the layer does not know WDB_AFR_PROFILE"; return 0; }
    local prof=$logs/gl-owner-sync.profile
    mkdir -p "$logs"; printf 'version 1\nimage format=R8G8B8A8_UNORM usage_has=color_attachment,sampled policy=transfer\n' >"$prof"
    local afr_w=128 afr_h=72 afr_smoke_extra=("${gl_owner_args[@]}")
    afr_case gl-owner-sync afr_gamelike ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_PROFILE="$prof"
  }
  step22() {
    run_sub 22.1 "afr_gamelike without the layer (self-check, history on and off)" gl_plain
    run_sub 22.2 "afr_gamelike under mirror" gl_mirror
    run_sub 22.3 "afr_gamelike exec=both + verify" gl_both
    run_sub 22.4 "afr_gamelike exec=owner ab without dependency sync: B frames WRONG" gl_owner_nosync
    run_sub 22.5 "afr_gamelike exec=owner ab with the dependency profile: B frames right" gl_owner_sync
  }

  # ---- Step 23: WDB_VSYNC (ruling 55): the present mode the layer creates A's swapchain with ----------------------------------
  # vs_line <label>: the MIRROR_VSYNC line of the process that created the swapchain (the first with sc=0x...).
  vs_line() { grep -h ' MIRROR_VSYNC sc=0x' "$logs/$1"/layer-*.log 2>/dev/null | head -1 || true; }
  # vs_case <label> <wdb_smoke present mode> <knob> <mirror|afr>: one windowed afr_clear under validation, then the checks.
  vs_case() {
    local label=$1 pm=$2 knob=$3 mode=$4 l sup used why want_used want_why f last
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      bad "vulkan-validationlayers is not installed in the image (step 23 needs it)"; return 0
    fi
    local env=() afr_smoke_extra=(--present-mode "$pm")
    # afr: WDB_AFR_DEPTH=0 as in 5.8: at the default depth 2 the validation layer below WDB sees the real present on the present
    # thread after the application's next acquire and reports MissingAcquireWait with or without WDB_VSYNC (23.8 counts it)
    if [ "$mode" = mirror ]; then sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full; env=("${sdev_out[@]}")
    else env=("${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=0); fi
    afr_run "$label" afr_clear "${env[@]}" WDB_VSYNC="$knob" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_clear
    vvl_check "$label"
    l=$(vs_line "$label"); echo "$label: ${l#* MIRROR_VSYNC }"
    [ -n "$l" ] || { bad "$label: no MIRROR_VSYNC sc=0x... line"; return 0; }
    sup=$(field "$l" supported); used=$(field "$l" used); why=$(field "$l" why)
    [ "$(field "$l" knob)" = "$knob" ] || bad "$label: knob=$(field "$l" knob), expected $knob"
    [ "$(field "$l" requested)" = "$pm" ] || bad "$label: requested=$(field "$l" requested), expected $pm"
    if [ "$knob" = on ]; then want_used=fifo; want_why=forced
    else
      case ",$sup," in
        *,immediate,*) want_used=immediate; want_why=forced ;;
        *,mailbox,*) want_used=mailbox; want_why=unsupported_fallback_mailbox ;;
        *) want_used=$pm; want_why=unsupported_kept_app ;;
      esac
    fi
    [ "$used" = "$want_used" ] && [ "$why" = "$want_why" ] || bad "$label: used=$used why=$why, expected used=$want_used why=$want_why (supported=$sup)"
    if [ "$want_why" = unsupported_kept_app ]; then grep -q ' WARN MIRROR_VSYNC ' "$logs/$label"/layer-*.log || bad "$label: kept the program's mode without a WARN"; fi
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      last=$(grep ' MIRROR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$last" vsync)" = "$knob" ] || bad "$label: ${f##*/}: final MIRROR_STATS vsync=$(field "$last" vsync), expected $knob"
      [ "$(field "$last" vsync_present_rewrites)" = 0 ] || bad "$label: ${f##*/}: vsync_present_rewrites=$(field "$last" vsync_present_rewrites), expected 0"
      if [ "$mode" = afr ]; then
        grep -q 'AFR_INIT .*state=on' "$f" || bad "$label: ${f##*/}: no AFR_INIT state=on"
        if grep -qE ' (AFR_OFF|MIRROR_B_DEGRADED) ' "$f"; then bad "$label: ${f##*/}: AFR_OFF or MIRROR_B_DEGRADED"; fi
      fi
    done
    sub_note="supported=$sup used=$used why=$why"
  }
  vs_app() {  # 23.5: unset: the program's mode, nothing queried
    local afr_smoke_extra=(--present-mode immediate) l
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
    afr_plain_run vs-app afr_clear "${sdev_out[@]}"
    l=$(vs_line vs-app); echo "vs-app: ${l#* MIRROR_VSYNC }"
    case "$l" in *" knob=app requested=immediate used=immediate why=app supported=- list=none"*) ;; *) bad "vs-app: expected knob=app requested=immediate used=immediate why=app supported=- list=none, got: ${l#* MIRROR_VSYNC }" ;; esac
    sub_note="${l#* MIRROR_VSYNC }"
  }
  vs_malformed() {  # 23.6
    local afr_smoke_extra=(--present-mode fifo) l
    sdev WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
    afr_plain_run vs-bad afr_clear "${sdev_out[@]}" WDB_VSYNC=maybe
    grep -q "WDB_VSYNC='maybe' is not app|off|on; using app" "$logs"/vs-bad/layer-*.log || bad "vs-bad: no warning about WDB_VSYNC=maybe"
    l=$(vs_line vs-bad)
    case "$l" in *" knob=app requested=fifo used=fifo why=app "*) ;; *) bad "vs-bad: expected knob=app ... why=app, got: ${l#* MIRROR_VSYNC }" ;; esac
    sub_note="${l#* MIRROR_VSYNC }"
  }
  vs_recon() {  # 23.7
    local afr_smoke_extra=(--present-mode fifo) n
    afr_plain_run vs-recon afr_clear WDB_ENABLE=1 WDB_MODE=recon WDB_VSYNC=off
    n=$(grep -h ' MIRROR_VSYNC ' "$logs"/vs-recon/layer-*.log 2>/dev/null | grep -c 'why=not_applied_recon' || true)
    [ "$n" -ge 1 ] || bad "vs-recon: no MIRROR_VSYNC why=not_applied_recon"
    if grep -h ' MIRROR_VSYNC sc=0x' "$logs"/vs-recon/layer-*.log 2>/dev/null | grep -q .; then bad "vs-recon: a swapchain MIRROR_VSYNC line in recon mode"; fi
    grep -q 'present_mode=FIFO' "$logs"/vs-recon/layer-*.log || bad "vs-recon: the recon's SWAPCHAIN_CREATE does not show present_mode=FIFO"
    sub_note="not_applied_recon lines=$n"
  }
  vs_depth2_control() {  # 23.8: the same afr run at depth 2 without WDB_VSYNC: the MissingAcquireWait count (a note, not a check)
    local afr_smoke_extra=(--present-mode immediate) n=0 r
    for r in 1 2 3; do
      afr_run vs-d2-ctl-$r afr_clear "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
      n=$((n + $(grep -c 'MissingAcquireWait' "$logs/vs-d2-ctl-$r/stdout.txt" || true)))
    done
    sub_note="WDB_VSYNC unset, depth 2, immediate, 3 runs: $n MissingAcquireWait message(s) (the deferred present under validation, not the knob)"
  }
  step23() {
    run_sub 23.1 "WDB_VSYNC=off, mirror, the program asks for fifo" vs_case vs-mirror-off fifo off mirror
    run_sub 23.2 "WDB_VSYNC=on, mirror, the program asks for immediate" vs_case vs-mirror-on immediate on mirror
    run_sub 23.3 "WDB_VSYNC=off, afr owner ab, the program asks for fifo" vs_case vs-afr-off fifo off afr
    run_sub 23.4 "WDB_VSYNC=on, afr owner ab, the program asks for immediate" vs_case vs-afr-on immediate on afr
    run_sub 23.5 "WDB_VSYNC unset: the program's mode, nothing queried" vs_app
    run_sub 23.6 "WDB_VSYNC=maybe: a warning, then app" vs_malformed
    run_sub 23.7 "WDB_MODE=recon WDB_VSYNC=off: not applied, one line" vs_recon
    run_sub 23.8 "control: afr depth 2 under validation without WDB_VSYNC (note only)" vs_depth2_control
  }

  # ---- Step 24: ruling 57, the overlapped history copy (WDB_AFR_DEPSYNC_WAIT=gpu; docs/AFR.md 17.10) -------------------------
  # Steps 19-22 run again with the knob (ids 24:19.x ... 24:22.x, logs under $logs/overlap): the same pixel, audit and selection
  # checks. Then: every transferring device ran gpu and every sync was overlapped; the selections equal the cpu runs of steps
  # 19-22 in this invocation (when they ran); the failure paths; a late copy; idle calls with a copy in flight; teardown.
  ov_logs() { find "$logs/overlap" -name 'layer-*.log' 2>/dev/null; }
  ov_all_overlapped() {
    local f init tot syncs ov n=0 bad_n=0
    while IFS= read -r f; do
      [ -n "$f" ] || continue
      case $f in */ov-fail*|*/ov-stall*|*/ov-cpu*) continue ;; esac  # the failure cases and their cpu twins are judged on their own
      init=$(grep -ohE 'AFR_DEP_INIT .*transfers=1 .*' "$f" | head -1)
      [ -n "$init" ] || continue
      n=$((n + 1))
      case "$init" in *" wait=gpu "*"wait_knob=gpu wait_why=none"*) ;; *) bad "24.1: ${f#$logs/}: $init (expected wait=gpu ... wait_knob=gpu wait_why=none)"; bad_n=$((bad_n + 1)) ;; esac
      ! grep -q 'AFR_DEP_OVERLAP .*state=fallback' "$f" || bad "24.1: ${f#$logs/}: $(grep -ohE 'AFR_DEP_OVERLAP .*' "$f" | head -1)"
      tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)
      [ -n "$tot" ] || continue
      syncs=$(field "$tot" syncs); ov=$(field "$tot" overlapped)
      [ "$syncs" = "$ov" ] && [ "$(field "$tot" wait)" = gpu ] || { bad "24.1: ${f#$logs/}: syncs=$syncs overlapped=$ov wait=$(field "$tot" wait)"; bad_n=$((bad_n + 1)); }
    done < <(ov_logs)
    [ "$n" -gt 0 ] || bad "24.1: no transferring device in the overlap runs"
    sub_note="devices=$n wrong=$bad_n"
  }
  # The selection of a run: tracked promotions syncs images bytes skip_layout skip_current syncs_none proof_left, per device.
  ov_sel() { grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$@" 2>/dev/null | while IFS= read -r t; do
      printf 'tracked=%s promotions=%s syncs=%s images=%s bytes=%s skip_layout=%s skip_current=%s syncs_none=%s proof_left=%s\n' \
        "$(field "$t" tracked)" "$(field "$t" promotions)" "$(field "$t" syncs)" "$(field "$t" images)" "$(field "$t" bytes)" \
        "$(field "$t" skip_layout)" "$(field "$t" skip_current)" "$(field "$t" syncs_none)" "$(field "$t" proof_left)"; done | sort; }
  ov_aud() { grep -ohE 'AFR_AUDIT_STATS .*' "$@" 2>/dev/null | while IFS= read -r t; do
      printf 'audits=%s ok=%s mismatch=%s\n' "$(field "$t" audits)" "$(field "$t" ok)" "$(field "$t" mismatch)"; done | sort; }
  ov_same_as_cpu() {
    local d label same=0 diff=0 a b
    for d in "$logs"/overlap/*/; do
      label=$(basename "$d")
      [ -d "$logs/$label" ] || continue
      case $label in live-*) continue ;; esac  # step 21 flips AFR off at a wall-clock moment: its syncs differ run to run
      a=$(ov_sel "$logs/$label"/layer-*.log; ov_aud "$logs/$label"/layer-*.log)
      b=$(ov_sel "$d"layer-*.log; ov_aud "$d"layer-*.log)
      [ -n "$a$b" ] || continue
      if [ "$a" = "$b" ]; then same=$((same + 1)); else diff=$((diff + 1)); bad "24.2: $label: cpu [$(printf '%s' "$a" | tr '\n' ';')] gpu [$(printf '%s' "$b" | tr '\n' ';')]"; fi
    done
    [ $((same + diff)) -gt 0 ] || { sub_warn=1; bad "24.2: no run of steps 19-22 in this invocation to compare with (run --steps 19,20,21,22,24)"; }
    sub_note="runs compared=$((same + diff)) equal=$same different=$diff"
  }
  # ov_case <label> <scenario> [ENV=VAL...]: one owner ab run under gpu (B frames against AFR_EXPECT); sets ov_f, ov_tot, ov_chk, ov_bad.
  ov_case() {
    local label=$1 scen=$2 res; shift 2
    afr_run "$label" "$scen" "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_DEPSYNC=auto "$@"
    ov_rc=$afr_rc
    ov_f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    ov_tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$ov_f" 2>/dev/null | head -1)
    res=$(dsync_px "$ov_f" "$logs/$label/stdout.txt" "$scen" 0 2>/dev/null)
    ov_chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); ov_bad=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    ov_chk=${ov_chk:-0}; ov_bad=${ov_bad:-0}
  }
  ov_late() {  # a copy held 30 ms on the helper: the next frame's work is submitted first and waits on the GPU; every B frame right
    local scen note=""
    for scen in afr_dep_accum afr_dep_pingpong; do
      ov_case "ov-late-$scen" "$scen" WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_HOLD_MS=30
      assert_smoke "ov-late-$scen" "$logs/ov-late-$scen/stdout.txt" "$ov_rc" "$scen"
      [ -n "$ov_tot" ] || { bad "24.3: $scen: no AFR_DEP_SYNC_TOTAL"; continue; }
      [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || bad "24.3: $scen: B frames checked=$ov_chk bad=$ov_bad"
      [ "$(field "$ov_tot" fails)" = 0 ] && [ "$(field "$ov_tot" overlapped)" = "$(field "$ov_tot" syncs)" ] || bad "24.3: $scen: fails=$(field "$ov_tot" fails) overlapped=$(field "$ov_tot" overlapped) syncs=$(field "$ov_tot" syncs)"
      # The application's next submits on the reader's queue were made before the copy-in could start (ahead_n): they were held on
      # the GPU, behind the copy, and the B frames are still right.
      [ "$(field "$ov_tot" ahead_n)" -gt 0 ] 2>/dev/null || bad "24.3: $scen: ahead_n=$(field "$ov_tot" ahead_n) (no submit was made ahead of a held copy)"
      ! grep -qE 'AFR_DEP_FAIL |AFR_OFF ' "$ov_f" || bad "24.3: $scen: $(grep -ohE 'AFR_DEP_FAIL .*|AFR_OFF .*' "$ov_f" | head -1)"
      note="$note $scen:px=$ov_chk/$ov_bad,syncs=$(field "$ov_tot" syncs),backpressure=$(field "$ov_tot" backpressure),ahead_n=$(field "$ov_tot" ahead_n),ahead_us_avg=$(field "$ov_tot" ahead_us_avg)"
    done
    sub_note="$note"
  }
  ov_idle() {  # vkQueueWaitIdle / vkDeviceWaitIdle right after every present, with the copy held: drained, exact, no hang
    ov_case ov-idle afr_dep_pingpong WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_HOLD_MS=10 WDB_SMOKE_IDLE_EVERY=1
    assert_smoke ov-idle "$logs/ov-idle/stdout.txt" "$ov_rc" afr_dep_pingpong
    [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || bad "24.4: B frames checked=$ov_chk bad=$ov_bad"
    # About half the idle calls find a copy in flight (afr_frames / 2). The count is not exact: join-j saw 14 and 15 with the same
    # settings (--twin and plain, alone and under load, hold 10 and 40 ms), so the bound keeps a margin of two; the B frames, fails=0
    # and the run ending are what show the drains are right.
    [ "$(field "$ov_tot" drains)" -ge $((afr_frames / 2 - 2)) ] 2>/dev/null || bad "24.4: drains=$(field "$ov_tot" drains) (expected about one per idle call with a copy in flight)"
    [ "$(field "$ov_tot" fails)" = 0 ] || bad "24.4: fails=$(field "$ov_tot" fails)"
    sub_note="px=$ov_chk/$ov_bad syncs=$(field "$ov_tot" syncs) drains=$(field "$ov_tot" drains) drain_us=$(field "$ov_tot" drain_us)"
  }
  # 24.9 (open item of ruling 57): vkDestroyDevice with no idle call before it and nothing destroyed (WDB_SMOKE_EXIT_NO_IDLE=1: the
  # program's frame fences have signalled, then it leaves everything to the device), the copy of the last owner change held 300 ms on
  # the helper (gpu) so it is in flight at the destroy: the destroy waits for it and returns; the same under cpu (nothing in flight).
  # WDB_LOG_LEVEL=debug: the job lines show the copy finishing after the program called vkDestroyDevice.
  ov_exit_no_idle() {
    # 31 frames: the last one is A's, so its copy (A to B) is not behind the last present on A's queue; nothing the program waits for
    # (its frame fences, the deferred present of frame 30) waits for that copy, and it is still held on the helper at the destroy.
    local w t0 t1 ms note="" afr_frames=31
    for w in cpu gpu; do
      t0=$(date +%s)
      ov_case "ov-exitnoidle-$w" afr_dep_accum WDB_AFR_DEPSYNC_WAIT=$w WDB_TEST_DSYNC_HOLD_MS=300 WDB_SMOKE_EXIT_NO_IDLE=1 WDB_LOG_LEVEL=debug
      t1=$(date +%s)
      assert_smoke "ov-exitnoidle-$w" "$logs/ov-exitnoidle-$w/stdout.txt" "$ov_rc" afr_dep_accum
      grep -q 'afr_dep_accum: exit_no_idle=1' "$logs/ov-exitnoidle-$w/stdout.txt" || bad "24.9: $w: the scenario did not leave without idling"
      ms=$(grep -ohE 'SMOKE_EXIT_NO_IDLE destroy_device_ms=[0-9]+' "$logs/ov-exitnoidle-$w/stdout.txt" | head -1 | cut -d= -f2)
      [ -n "$ms" ] || bad "24.9: $w: no SMOKE_EXIT_NO_IDLE line (vkDestroyDevice did not return)"
      [ -n "$ov_tot" ] || { bad "24.9: $w: no AFR_DEP_SYNC_TOTAL"; continue; }
      [ "$(field "$ov_tot" wait)" = "$w" ] || bad "24.9: $w: wait=$(field "$ov_tot" wait)"
      [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || bad "24.9: $w: B frames checked=$ov_chk bad=$ov_bad"
      [ "$(field "$ov_tot" fails)" = 0 ] || bad "24.9: $w: fails=$(field "$ov_tot" fails)"
      # Under gpu the last copy is still held on the helper at the destroy: vkDestroyDevice waits for it (the present thread's drain
      # or the job drain), so it takes a good part of the 300 ms hold.
      # gpu: the last copy (frame 30, A to B) was still held when the program called vkDestroyDevice, which waited for it (the
      # deferred present's drain or the job drain, whichever comes first) and returned; the copy completed (its AFR_DEP_SYNC line).
      [ $w = cpu ] || { [ "${ms:-0}" -ge 100 ] && grep -qE 'AFR_DEP_SYNC dev=D0 frame=30 from=a to=b .*wait=gpu' "$ov_f"; } \
        || bad "24.9: gpu: vkDestroyDevice took ${ms:-?} ms, frame 30's copy: '$(grep -ohE 'AFR_DEP_SYNC dev=D0 frame=30 .*' "$ov_f" | cut -c1-80)' (expected it to wait for the held copy, completed)"
      ! grep -hE 'AFR_DEP_OVERLAP .*drain_timeout|AFR_DEP_FAIL ' "$logs/ov-exitnoidle-$w"/layer-*.log | head -3 | grep . || bad "24.9: $w: a drain timeout or a failed copy (above)"
      [ $((t1 - t0)) -lt 120 ] || bad "24.9: $w: the run took $((t1 - t0)) s"
      note="$note $w:px=$ov_chk/$ov_bad,syncs=$(field "$ov_tot" syncs),drains=$(field "$ov_tot" drains),drain_us=$(field "$ov_tot" drain_us),destroy_ms=$ms,s=$((t1 - t0))"
    done
    sub_note="$note"
  }
  # 24.10 (open item of ruling 57): WDB_TEST_DSYNC_RING=3|4, more copies in flight with two transport slots per image and direction:
  # every B frame right, ring=<n> in the totals, no failure; with a 10 ms hold the deeper ring lets presents run further ahead
  # (back-pressure no higher than with 2).
  ov_ring() {
    local rn scen note="" bp2=""
    for scen in afr_dep_pingpong afr_dep_accum; do
      for rn in 2 3 4; do
        ov_case "ov-ring$rn-$scen" "$scen" WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_RING=$rn WDB_TEST_DSYNC_HOLD_MS=10
        assert_smoke "ov-ring$rn-$scen" "$logs/ov-ring$rn-$scen/stdout.txt" "$ov_rc" "$scen"
        [ -n "$ov_tot" ] || { bad "24.10: $scen ring $rn: no AFR_DEP_SYNC_TOTAL"; continue; }
        [ "$(field "$ov_tot" ring)" = "$rn" ] || bad "24.10: $scen: ring=$(field "$ov_tot" ring) (expected $rn)"
        [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || bad "24.10: $scen ring $rn: B frames checked=$ov_chk bad=$ov_bad"
        [ "$(field "$ov_tot" fails)" = 0 ] && [ "$(field "$ov_tot" overlapped)" = "$(field "$ov_tot" syncs)" ] \
          || bad "24.10: $scen ring $rn: fails=$(field "$ov_tot" fails) overlapped=$(field "$ov_tot" overlapped) syncs=$(field "$ov_tot" syncs)"
        ! grep -qE 'AFR_DEP_FAIL |AFR_OFF |AFR_XFER_MISUSE' "$ov_f" || bad "24.10: $scen ring $rn: $(grep -ohE 'AFR_DEP_FAIL .*|AFR_OFF .*|AFR_XFER_MISUSE.*' "$ov_f" | head -1)"
        [ "$rn" = 2 ] && bp2=$(field "$ov_tot" backpressure)
        [ "$rn" = 2 ] || [ "$(field "$ov_tot" backpressure)" -le "${bp2:-0}" ] 2>/dev/null || bad "24.10: $scen ring $rn: backpressure=$(field "$ov_tot" backpressure) above ring 2's $bp2"
        note="$note $scen/r$rn:px=$ov_chk/$ov_bad,bp=$(field "$ov_tot" backpressure),bp_us=$(field "$ov_tot" backpressure_us)"
      done
    done
    sub_note="$note"
  }
  ov_teardown() {  # a 300 ms copy in flight when the program ends: resolved before the device goes, no leak, no hang
    local t0 t1
    t0=$(date +%s)
    ov_case ov-teardown afr_dep_accum WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_HOLD_MS=300
    t1=$(date +%s)
    assert_smoke ov-teardown "$logs/ov-teardown/stdout.txt" "$ov_rc" afr_dep_accum
    [ "$ov_bad" -eq 0 ] || bad "24.5: B frames bad=$ov_bad"
    [ "$(field "$ov_tot" fails)" = 0 ] || bad "24.5: fails=$(field "$ov_tot" fails)"
    ! grep -hE 'MIRROR_LEAK|AFR_XFER_LEAK|AFR_DEP_OVERLAP .*drain_timeout' "$logs/ov-teardown"/layer-*.log | head -3 | grep . || bad "24.5: a leak or a drain timeout (above)"
    [ $((t1 - t0)) -lt 120 ] || bad "24.5: the run took $((t1 - t0)) s"
    sub_note="px=$ov_chk/$ov_bad syncs=$(field "$ov_tot" syncs) backpressure=$(field "$ov_tot" backpressure) drains=$(field "$ov_tot" drains) s=$((t1 - t0))"
  }
  ov_fail() {  # WDB_TEST_DSYNC_FAIL=5: the fifth job's host step fails: AFR_DEP_FAIL step=host_step, AFR_OFF reason=dep_transfer, the run ends
    ov_case ov-fail afr_dep_accum WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_FAIL=5
    assert_smoke ov-fail "$logs/ov-fail/stdout.txt" "$ov_rc" afr_dep_accum
    grep -q 'AFR_DEP_FAIL .*step=host_step' "$ov_f" || bad "24.6: no AFR_DEP_FAIL step=host_step"
    grep -q 'AFR_OFF .*reason=dep_transfer' "$ov_f" || bad "24.6: no AFR_OFF reason=dep_transfer"
    [ "$(field "$ov_tot" fails)" = 1 ] || bad "24.6: fails=$(field "$ov_tot" fails) (expected 1)"
    ! grep -hE 'AFR_XFER_MISUSE|AFR_DEP_OVERLAP .*drain_timeout' "$logs/ov-fail"/layer-*.log | head -3 | grep . || bad "24.6: misuse or drain timeout (above)"
    # Review F4: the helper found the failure in the middle of the next frame; AFR goes off at that frame's end, so no frame is
    # split between the devices (no stale present of A's image).
    local pl ol stl
    pl=$(grep -nE ' AFR_OFF_PENDING .*reason=dep_transfer' "$ov_f" | head -1 | cut -d: -f1); ol=$(grep -nE ' AFR_OFF .*reason=dep_transfer' "$ov_f" | head -1 | cut -d: -f1)
    [ -n "$pl" ] && [ -n "$ol" ] && [ "$pl" -lt "$ol" ] || bad "24.6: no AFR_OFF_PENDING reason=dep_transfer before the AFR_OFF line (lines ${pl:-none} / ${ol:-none})"
    stl=$(grep -h ' AFR_STATS why=destroy' "$ov_f" | tail -1)
    [ "$(field "$stl" presents_stale)" = 0 ] || bad "24.6: presents_stale=$(field "$stl" presents_stale) (a frame split by the turn-off)"
    sub_note="$(grep -ohE 'AFR_DEP_FAIL .*' "$ov_f" | head -1 | cut -c1-120); $(grep -ohE 'AFR_OFF .*' "$ov_f" | head -1); presents_stale=$(field "$stl" presents_stale)"
  }
  ov_throw() {  # review F6: the helper throws inside the fifth job: the job is still resolved (value signalled, slots aborted, entry free)
    local t0 t1
    t0=$(date +%s)
    ov_case ov-throw afr_dep_accum WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_FAIL=throw:5
    t1=$(date +%s)
    assert_smoke ov-throw "$logs/ov-throw/stdout.txt" "$ov_rc" afr_dep_accum
    grep -q 'AFR_DEP_FAIL .*step=helper_exception' "$ov_f" || bad "24.12: no AFR_DEP_FAIL step=helper_exception"
    grep -q 'AFR_OFF .*reason=dep_transfer' "$ov_f" || bad "24.12: no AFR_OFF reason=dep_transfer"
    ! grep -hE 'AFR_XFER_MISUSE|AFR_DEP_OVERLAP .*drain_timeout|MIRROR_B_(DEGRADED|LOST)' "$logs/ov-throw"/layer-*.log | head -3 | grep . || bad "24.12: misuse, drain timeout or B lost (above)"
    [ $((t1 - t0)) -lt 60 ] || bad "24.12: the run took $((t1 - t0)) s (a job left unresolved)"
    sub_note="$(grep -ohE 'AFR_DEP_FAIL .*' "$ov_f" | head -1 | cut -c1-120); s=$((t1 - t0))"
  }
  # Review F1: WDB_LIVE=off while copies are in flight (a 20 ms hold on every job): B is put to rest only after the last one is
  # resolved, so no copy is abandoned on a B put to rest (no AFR_DEP_FAIL), with every check of step 21.
  # Four runs (patterns ab and ba). On lavapipe these runs passed with the rule disabled too: the deferred queue or A's next frame
  # waited for the copy, so B's rest came after it anyway. The rule itself is unit-tested (test_live.cpp); these runs check that
  # B still goes to rest with copies in flight and that no copy fails.
  ov_live() {
    local afr_frames=300 i f note=""  # depth 2: the present does not wait for a B frame's handover
    local pat
    for i in 1 2 3 4; do
      pat=ab; [ "$i" -gt 2 ] && pat=ba
      live_case "ov-live-$i" afr_dep_accum 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$pat WDB_AFR_DEPTH=2 WDB_AFR_DEPSYNC=auto WDB_SMOKE_SELFCHECK=0 \
        WDB_AFR_DEPSYNC_WAIT=gpu WDB_TEST_DSYNC_HOLD_MS=20
      f=$(grep -l ' AFR_SWAPCHAIN sc=0x' "$logs/ov-live-$i"/layer-*.log | head -1)
      ! grep -hE 'AFR_DEP_FAIL ' "$f" | head -3 | grep . || bad "24.11: run $i: a copy failed (above): B was put to rest with a copy in flight"
      [ "$(field "$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)" overlapped)" -gt 0 ] 2>/dev/null || bad "24.11: run $i: no overlapped copy before the switch"
      note="$note | $i: $sub_note;$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1 | grep -oE ' (syncs|fails)=[0-9]+' | tr -d '\n')"
    done
    sub_note="$note"
  }
  # B stalls at the handover (WDB_TEST_B_STALL=handover, as 8.1) with copies in flight: B degrades, AFR turns off, no hang, in both
  # forms. Which bounded wait notices the stalled B first (the handover's or a dependency copy's) is a race in both forms, so AFR_OFF
  # says reason=handover or reason=dep_transfer (with AFR_DEP_FAIL step=wait); MIRROR_B_DEGRADED reason=handover_timeout in both.
  ov_stall() {
    local w out="" sig ff of rs
    for w in cpu gpu; do
      ov_case "ov-stall-$w" afr_dep_accum WDB_AFR_DEPSYNC_WAIT=$w WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade
      assert_smoke "ov-stall-$w" "$logs/ov-stall-$w/stdout.txt" "$ov_rc" afr_dep_accum
      grep -qh 'MIRROR_TEST_B_STALL injected' "$logs/ov-stall-$w"/layer-*.log || bad "24.7: $w: the stall was not injected"
      sig="$(grep -ohE 'AFR_OFF .*' "$logs/ov-stall-$w"/layer-*.log | head -1) | $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$logs/ov-stall-$w"/layer-*.log | head -1)"
      rs=$(grep -ohE 'AFR_OFF .*' "$logs/ov-stall-$w"/layer-*.log | head -1 | grep -oE 'reason=[a-z_]+')
      case "$rs" in reason=handover|reason=dep_transfer) ;; *) bad "24.7: $w: AFR_OFF $rs (expected reason=handover or dep_transfer)" ;; esac
      case "$sig" in *"MIRROR_B_DEGRADED reason=handover_timeout"*) ;; *) bad "24.7: $w: $sig (expected MIRROR_B_DEGRADED reason=handover_timeout)" ;; esac
      ff=$(grep -ohE 'AFR_DEP_FAIL .*' "$logs/ov-stall-$w"/layer-*.log | head -1 | grep -oE 'frame=[0-9]+' | cut -d= -f2)
      of=$(grep -ohE 'AFR_OFF .*' "$logs/ov-stall-$w"/layer-*.log | head -1 | grep -oE 'frame=[0-9]+' | cut -d= -f2)
      if [ -n "$ff" ]; then
        grep -qE 'AFR_DEP_FAIL .*step=(wait|b_out_of_use) ' "$logs/ov-stall-$w"/layer-*.log || bad "24.7: $w: $(grep -ohE 'AFR_DEP_FAIL .*' "$logs/ov-stall-$w"/layer-*.log | head -1)"
        [ "$ff" -ge "${of:-0}" ] || bad "24.7: $w: AFR_DEP_FAIL at frame $ff before AFR_OFF at frame ${of:-?}"
      fi
      out="$out $w:[$sig${ff:+ | AFR_DEP_FAIL frame=$ff $(grep -ohE 'AFR_DEP_FAIL .*' "$logs/ov-stall-$w"/layer-*.log | head -1 | grep -oE 'step=[a-z_]+')}]"
    done
    sub_note="$out"
  }
  # VVL 1.4.309's synchronisation validation reports present hazards on swapchain images run to run in both forms (VX2, and
  # SYNC-HAZARD-PRESENT-AFTER-WRITE seen once with gpu, docs/AFR.md 17.10): the pixels are the hard check here; a message outside
  # the documented exceptions makes the sub-check a WARN with the message named, never a silent pass.
  ov_vvl() {  # the validation layer (synchronisation validation) on A: gpu against cpu, the same scenario, depth 2 and depth 0
    local scen w dep note="" l px_ok=1 vv_bad=""
    have_vvl || { sub_warn=1; bad "24.8: no validation layer in the image"; return; }
    for scen in afr_dep_pingpong afr_dep_accum_rp; do
      for dep in 2 0; do
        for w in cpu gpu; do
          l="ov-vvl-$w-d$dep-$scen"
          vvl_env "$l"
          ov_case "$l" "$scen" WDB_AFR_DEPSYNC_WAIT=$w WDB_AFR_DEPTH=$dep WDB_AFR_DEPSYNC=auto "${venv[@]}"
          [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || { px_ok=0; bad "24.8: $l: B frames checked=$ov_chk bad=$ov_bad"; }
          grep -q '^DIAG vvl_loaded=1' "$logs/$l/stdout.txt" || { px_ok=0; bad "24.8: $l: the validation layer is not loaded"; }
          if ! python3 scripts/sanitize/vvl_check.py --vvl "$logs/$l/vvl.txt" --trace "$logs/$l/sync-trace.txt" --layer-logs "$logs/$l" \
                 --exceptions scripts/sanitize/vvl-exceptions.tsv --label "$l" >"$logs/$l/vvl_check.txt" 2>&1; then
            vv_bad="$vv_bad $l:$(grep -oE 'id=[^ ]+ n=[0-9]+ class=unexplained' "$logs/$l/vvl_check.txt" | cut -d' ' -f1,2 | tr ' \n' ',;')"
          fi
          note="$note $l:px=$ov_chk/$ov_bad"
        done
      done
    done
    if [ -n "$vv_bad" ]; then
      bad "24.8: validation messages outside the documented exceptions:$vv_bad"
      [ "$px_ok" -eq 1 ] && sub_warn=1
    fi
    sub_note="$note vvl_unexplained=[${vv_bad:-none}]"
  }
  step24() {
    local saved=$logs
    logs=$saved/overlap; mkdir -p "$logs"
    ov_env=(WDB_AFR_DEPSYNC_WAIT=gpu)
    sub_prefix=24
    step19; step20; step21; step22
    sub_prefix=""; ov_env=()
    logs=$saved
    run_sub 24.1 "gpu: every transferring device ran wait=gpu and every sync was overlapped" ov_all_overlapped
    run_sub 24.2 "gpu: the same selections and audit results as the cpu runs of steps 19-22" ov_same_as_cpu
    logs=$saved/overlap
    run_sub 24.3 "gpu: a late copy (30 ms on the helper): the next frame waits on the GPU, every B frame right" ov_late
    run_sub 24.4 "gpu: vkQueueWaitIdle / vkDeviceWaitIdle after every present with a copy in flight" ov_idle
    run_sub 24.5 "gpu: teardown with a copy in flight" ov_teardown
    run_sub 24.6 "gpu: a failed copy (WDB_TEST_DSYNC_FAIL): AFR_DEP_FAIL, AFR off, no hang" ov_fail
    run_sub 24.7 "gpu: B stalls with a copy in flight: AFR off and B degraded as under cpu, no hang" ov_stall
    run_sub 24.8 "gpu: validation layer (sync validation) on A" ov_vvl
    run_sub 24.9 "cpu and gpu: vkDestroyDevice without an idle call, a copy in flight: drained, returns" ov_exit_no_idle
    run_sub 24.10 "gpu: WDB_TEST_DSYNC_RING=3 or 4 (deeper ring, two slots per direction): exact, no more back-pressure" ov_ring
    run_sub 24.11 "gpu: WDB_LIVE=off with copies in flight: B rests only after the last copy (review F1)" ov_live
    run_sub 24.12 "gpu: the helper throws inside a job: resolved, AFR off, no hang (review F6)" ov_throw
    logs=$saved
  }

  # ---- step 26: ruling 60, GPU buffer writes run on both devices (WDB_AFR_BUFWRITE; docs/AFR.md 5.4, REALAPPS.md R1) -----------
  # No WDB_TEST_MEM (as REALAPPS' -dl cases); under --twin WDBTWIN_DEVLOCAL=1 gives the twins a discrete card's memory types, so
  # afr_bufstate's state buffer is DEVICE_LOCAL only. On plain lavapipe every type is HOST_CACHED: the buffer is readback memory and
  # its command buffers run on both devices for rb_storage whatever the knob, so the negative controls are --twin only.
  sdev WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug
  bw_env=("${sdev_out[@]}")
  [ "$twin" -eq 1 ] && bw_env+=(WDBTWIN_DEVLOCAL=1)
  # bw_case <label> <split 0|1> [ENV=VAL...]: afr_bufstate owner ab without the self-check; sets bw_chk / bw_bad (B frames against
  # AFR_EXPECT, exact), bw_log, bw_stats (the last AFR_BUFW line), bw_init (AFR_INIT).
  bw_case() {
    local label=$1 split=$2 f res; shift 2
    afr_run "$label" afr_bufstate "${bw_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_SMOKE_BUFSTATE_SPLIT="$split" "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_bufstate
    f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    bw_chk=0; bw_bad=0; bw_log=$f; bw_stats=""; bw_init=""
    [ -n "$f" ] || { bad "$label: no layer log with AFR_FRAME lines"; return; }
    res=$(awk -v scen=afr_bufstate '
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function same(got, want) { got = norm(got); return got == want || got == rev(want) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT / && kv($0, "scenario") == scen) { k = kv($0, "frame") + 0; e0[k] = norm(kv($0, "px0")); ec[k] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        k = kv($0, "frame") + 0; checked++
        if (!(k in e0) || !same(kv($0, "px0"), e0[k]) || !same(kv($0, "pxc"), ec[k])) { nbad++; if (shown++ < 3) print "  px mismatch: frame " k ": px0=" kv($0, "px0") " expected " e0[k] }
      }
      END { printf "checked=%d bad=%d\n", checked, nbad }' "$logs/$label/stdout.txt" "$f")
    printf '%s\n' "$res" | grep -v '^checked=' || true
    bw_chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); bw_bad=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    bw_stats=$(grep -ohE 'AFR_BUFW .*' "$f" | tail -1)
    bw_init=$(grep -ohE 'AFR_INIT .*' "$f" | head -1)
    [ -n "$bw_stats" ] || bad "$label: no AFR_BUFW line"
    ! grep -qE 'AFR_OFF ' "$f" || bad "$label: $(grep -ohE 'AFR_OFF .*' "$f" | head -1)"
    if [ "$twin" -eq 1 ]; then
      grep -q '^afr_bufstate: state buffer memory type=0 flags=0x1 ' "$logs/$label/stdout.txt" \
        || bad "$label: the state buffer is not in the twin's DEVICE_LOCAL-only type 0 ($(grep -h '^afr_bufstate: state buffer' "$logs/$label/stdout.txt"))"
    fi
  }
  bw_default() {  # 26.1: the default (both): every B frame right, the reason logged and counted
    bw_case bw-default 0
    [ "$bw_chk" -gt 0 ] && [ "$bw_bad" -eq 0 ] || bad "26.1: B frames checked=$bw_chk bad=$bw_bad (expected checked>0 bad=0)"
    [ "$(field "$bw_init" bufwrite)" = both ] || bad "26.1: AFR_INIT bufwrite=$(field "$bw_init" bufwrite), expected both"
    # the rule itself, in both configurations (review F6: on plain lavapipe rb_storage alone would make the B frames right)
    grep -q 'AFR_BOTH_REASON .*reason=buf_storage cmd=vkCmdDispatch' "$bw_log" || bad "26.1: no AFR_BOTH_REASON reason=buf_storage cmd=vkCmdDispatch"
    [ "$(field "$bw_stats" bufw_both)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "26.1: $bw_stats (expected bufw_both >= frames - 2)"
    if [ "$twin" -eq 1 ]; then
      [ "$(field "$bw_stats" bufw_only)" = "$(field "$bw_stats" bufw_both)" ] || bad "26.1: bufw_only != bufw_both: $bw_stats"
      grep -qE 'AFR_RESULTS .* both_buf_storage=[1-9]' "$bw_log" || bad "26.1: AFR_RESULTS both_buf_storage=0"
    fi
    sub_note="px=$bw_chk/$bw_bad $(printf '%s' "$bw_stats" | grep -oE '(cbs_render|cbs_owner_only|bufw_both|bufw_only|owner_only_pct)=[^ ]*' | tr '\n' ' ')"
  }
  bw_owner() {  # 26.2 (--twin): the negative control, WDB_AFR_BUFWRITE=owner: B frames show the half-speed state
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only (lavapipe's HOST_CACHED memory makes it rb_storage)"; return 0; }
    bw_case bw-owner 0 WDB_AFR_BUFWRITE=owner
    [ "$bw_chk" -gt 0 ] && [ "$bw_bad" -gt 0 ] || bad "26.2: checked=$bw_chk bad=$bw_bad: the negative control must show stale B frames"
    [ "$(field "$bw_init" bufwrite)" = owner ] || bad "26.2: AFR_INIT bufwrite=$(field "$bw_init" bufwrite), expected owner"
    [ "$(field "$bw_stats" bufw_both)" = 0 ] || bad "26.2: bufw_both=$(field "$bw_stats" bufw_both) with the knob owner"
    ! grep -q 'AFR_BOTH_REASON .*reason=buf_' "$bw_log" || bad "26.2: a buf_ reason with the knob owner"
    sub_note="bad=$bw_bad/$bw_chk (negative control) $(printf '%s' "$bw_stats" | grep -oE '(cbs_owner_only|owner_only_pct)=[^ ]*' | tr '\n' ' ')"
  }
  bw_split() {  # 26.3: the step in its own command buffer: it runs on both, the draw's stays on the owner; B frames right
    bw_case bw-split 1
    [ "$bw_chk" -gt 0 ] && [ "$bw_bad" -eq 0 ] || bad "26.3: B frames checked=$bw_chk bad=$bw_bad (expected checked>0 bad=0)"
    [ "$(field "$bw_stats" bufw_both)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "26.3: $bw_stats (expected bufw_both >= frames - 2)"
    if [ "$twin" -eq 1 ]; then
      [ "$(field "$bw_stats" cbs_owner_only)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "26.3: $bw_stats (the draws' command buffers must stay on the owner)"
    fi
    sub_note="px=$bw_chk/$bw_bad $(printf '%s' "$bw_stats" | grep -oE '(cbs_render|cbs_owner_only|bufw_both|owner_only_pct)=[^ ]*' | tr '\n' ' ')"
  }
  bw_split_owner() {  # 26.4 (--twin): the split form with the knob owner is wrong too
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only"; return 0; }
    bw_case bw-split-owner 1 WDB_AFR_BUFWRITE=owner
    [ "$bw_chk" -gt 0 ] && [ "$bw_bad" -gt 0 ] || bad "26.4: checked=$bw_chk bad=$bw_bad: the negative control must show stale B frames"
    sub_note="bad=$bw_bad/$bw_chk (negative control)"
  }
  bw_both_exec() {  # 26.5: exec=both + verify: the oracle (AFR_INIT bufwrite=inactive)
    local label=bw-exec-both f
    afr_run "$label" afr_bufstate "${bw_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_bufstate
    # the process that ran the scenario (wdb_smoke forks: the parent's log has AFR_STATS with nothing run)
    f=$(grep -l 'AFR_STATS .* frames_b=[1-9]' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "$label: no AFR_STATS with frames_b > 0"; return; }
    local st; st=$(grep -ohE 'AFR_STATS .*' "$f" | tail -1)
    [ "$(field "$st" verify_mismatch)" = 0 ] && [ "$(field "$st" verify_ok)" -gt 0 ] 2>/dev/null || bad "$label: verify_ok=$(field "$st" verify_ok) verify_mismatch=$(field "$st" verify_mismatch)"
    grep -q 'AFR_INIT .*bufwrite=inactive' "$f" || bad "$label: AFR_INIT bufwrite is not inactive under exec=both"
    sub_note="verify_ok=$(field "$st" verify_ok)"
  }
  bw_bad_knob() {  # 26.6: a malformed value: one WARN, the default
    bw_case bw-bad-knob 0 WDB_AFR_BUFWRITE=maybe
    grep -q "WDB_AFR_BUFWRITE='maybe' is not both|owner; using both" "$bw_log" || bad "26.6: no WARN for WDB_AFR_BUFWRITE=maybe"
    [ "$(field "$bw_init" bufwrite)" = both ] || bad "26.6: AFR_INIT bufwrite=$(field "$bw_init" bufwrite), expected both"
    [ "$bw_bad" -eq 0 ] || bad "26.6: B frames bad=$bw_bad"
  }
  bw_u3() {  # 26.7 (--twin): REALAPPS U3, gpu_upload_state in upload-class memory: no layer, mirror, afr owner ab: the CPU reads the GPU's words
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only (lavapipe has no upload-class memory type without WDBTWIN_DEVLOCAL)"; return 0; }
    local label mode f note=""
    for mode in none mirror owner; do
      label=bw-u3-$mode
      case $mode in
        none) afr_run "$label" gpu_upload_state WDBTWIN_DEVLOCAL=1 ;;
        mirror) afr_run "$label" gpu_upload_state "${bw_env[@]}" WDB_MODE=mirror ;;
        owner) afr_run "$label" gpu_upload_state "${bw_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab ;;
      esac
      assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" gpu_upload_state
      grep -q '^gpu_upload_state: state buffer in .*flags=0x6' "$logs/$label/stdout.txt" \
        || bad "$label: the state buffer is not HOST_VISIBLE|HOST_COHERENT only ($(grep -h '^gpu_upload_state: state buffer' "$logs/$label/stdout.txt"))"
      [ "$mode" = none ] && continue
      f=$(grep -l 'MIRROR_SHADOW_GPU_READBACK ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
      [ -n "$f" ] || { bad "$label: no MIRROR_SHADOW_GPU_READBACK line"; continue; }
      ! grep -q 'MIRROR_ASSERT shadow_gpu_write' "$f" || bad "$label: MIRROR_ASSERT shadow_gpu_write"
      grep -qE 'MIRROR_SHADOW_GPU_READBACK_TOTAL allocs=[1-9][0-9]* merges=[1-9]' "$f" || bad "$label: no merges ($(grep -ohE 'MIRROR_SHADOW_GPU_READBACK_TOTAL .*' "$f"))"
      note="$note $mode:$(grep -ohE 'MIRROR_SHADOW_GPU_READBACK_TOTAL .*' "$f" | grep -oE 'merges=[0-9]+')"
    done
    # the negative control: the reclassification off, the CPU reads the shadow (zeros where the GPU wrote)
    label=bw-u3-off
    afr_run "$label" gpu_upload_state "${bw_env[@]}" WDB_MODE=mirror WDB_TEST_MEM=no_gpu_readback
    grep -qE '^SMOKE scenario=gpu_upload_state result=fail' "$logs/$label/stdout.txt" || bad "$label: gpu_upload_state passed with WDB_TEST_MEM=no_gpu_readback (the negative control must fail)"
    grep -q 'MIRROR_SHADOW_UAV_BIND ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_SHADOW_UAV_BIND (the detector) with the reclassification off"
    ! grep -q 'MIRROR_SHADOW_GPU_READBACK ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: MIRROR_SHADOW_GPU_READBACK with the reclassification off"
    sub_note="$note off:fails"
  }
  bw_audit() {  # 26.8: the audit compares the written storage buffers: equal by default; with the knob owner (--twin) they differ
    local st note
    bw_case bw-audit 0 WDB_AFR_AUDIT=4
    st=$(grep -ohE 'AFR_AUDIT_STATS .*' "$bw_log" | tail -1)
    [ -n "$st" ] || { bad "26.8: no AFR_AUDIT_STATS"; return; }
    grep -q 'AFR_AUDIT_INIT .*buf_mb=64' "$bw_log" || bad "26.8: AFR_AUDIT_INIT lacks buf_mb=64"
    if [ "$twin" -eq 1 ]; then
      [ "$(field "$st" buffers_compared)" -ge 1 ] 2>/dev/null || bad "26.8: default: $st (expected buffers_compared >= 1)"
    fi
    [ "$(field "$st" buf_mismatch)" = 0 ] && [ "$(field "$st" mismatch)" = 0 ] || bad "26.8: default: $st (expected buf_mismatch=0 mismatch=0)"
    [ "$bw_bad" -eq 0 ] || bad "26.8: default: B frames bad=$bw_bad"
    note="default: audits=$(field "$st" audits) buffers_compared=$(field "$st" buffers_compared) buf_mismatch=$(field "$st" buf_mismatch)"
    [ "$twin" -eq 1 ] || note="$note; knob owner half not run (--twin only)"
    if [ "$twin" -eq 1 ]; then
      bw_case bw-audit-owner 0 WDB_AFR_AUDIT=4 WDB_AFR_BUFWRITE=owner
      st=$(grep -ohE 'AFR_AUDIT_STATS .*' "$bw_log" | tail -1)
      [ "$(field "$st" buf_mismatch)" -ge 1 ] 2>/dev/null && [ "$(field "$st" mismatch)" -ge 1 ] 2>/dev/null \
        || bad "26.8: knob owner: $st (expected buf_mismatch >= 1 and mismatch >= 1)"
      grep -qE 'AFR_AUDIT_BUF .*size=16 how=storage_(rw|unknown) result=differ' "$bw_log" || bad "26.8: knob owner: no AFR_AUDIT_BUF ... size=16 ... result=differ"
      note="$note; owner: buf_mismatch=$(field "$st" buf_mismatch) mismatch=$(field "$st" mismatch)"
      # review F7: a written storage buffer without TRANSFER_SRC is never copied by the audit (counted as buf_no_src)
      bw_case bw-audit-nosrc 0 WDB_AFR_AUDIT=4 WDB_SMOKE_BUFSTATE_NOSRC=1
      st=$(grep -ohE 'AFR_AUDIT_STATS .*' "$bw_log" | tail -1)
      [ "$(field "$st" buffers_compared)" = 0 ] && [ "$(field "$st" buf_no_src)" -ge 1 ] 2>/dev/null \
        || bad "26.8: no TRANSFER_SRC: $st (expected buffers_compared=0 buf_no_src>=1)"
      note="$note; nosrc: buffers_compared=$(field "$st" buffers_compared) buf_no_src=$(field "$st" buf_no_src)"
    fi
    sub_note="$note"
  }
  bw_report() {  # 26.9 (--twin): WDB_AFR_REPORT=1 names the written storage buffer (AFR_BUFW_BUF) and counts the reason (both_bufw)
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only"; return 0; }
    bw_case bw-report 0 WDB_AFR_REPORT=1
    grep -qE 'AFR_BUFW_BUF dev=D[0-9]+ rank=1 id=[0-9]+ buf=0x[0-9a-f]+ size=16 how=storage_(rw|unknown) memory=device_local state=(live|freed)' "$bw_log" \
      || bad "26.9: no AFR_BUFW_BUF rank=1 ... size=16 ... memory=device_local ($(grep -ohE 'AFR_BUFW_BUF .*' "$bw_log" | head -2 | tr '\n' ' '))"
    grep -qE 'AFR_DEP_TOTAL .* both_bufw=[1-9]' "$bw_log" || bad "26.9: AFR_DEP_TOTAL both_bufw=0"
    sub_note="$(grep -ohE 'AFR_BUFW_BUFS .*' "$bw_log" | head -1 | cut -c1-160)"
  }
  # ---- step 28: review F3 (round o): GPU writes into shadowed upload memory only on evidence, per submit; Wrapped::reserved -------
  # upload_storage_ro: the Cyberpunk 2077 shape (a 24 MiB upload buffer bound as a storage buffer through a pipeline that only reads
  # it, the descriptor written before the pipeline, constants from a second thread, five completion points per frame): nothing is
  # merged. upload_partial: a dispatch writes 16 bytes in the middle of it, read back every frame: exactly those bytes are merged
  # once per frame, and the CPU's constants elsewhere still reach the GPU. Upload-class memory needs --twin (WDBTWIN_DEVLOCAL=1).
  f3_merged() {  # <label>: "merges bytes" of the last MIRROR_SHADOW_GPU_READBACK_TOTAL (0 0 without one)
    local t; t=$(grep -ohE 'MIRROR_SHADOW_GPU_READBACK_TOTAL .*' "$logs/$1"/layer-*.log 2>/dev/null | tail -1)
    echo "$(field "$t" merges | sed 's/^$/0/') $(field "$t" bytes | sed 's/^$/0/')"
  }
  f3_modes() {  # <scenario> <label prefix> [ENV=VAL...]: none, mirror, afr both + verify, afr owner ab; sets f3_note
    local scen=$1 pre=$2 mode label; shift 2
    f3_note=""
    for mode in none mirror both owner; do
      label=$pre-$mode
      case $mode in
        none) afr_run "$label" "$scen" WDBTWIN_DEVLOCAL=1 "$@" ;;
        mirror) afr_run "$label" "$scen" "${bw_env[@]}" WDB_MODE=mirror "$@" ;;
        both) afr_run "$label" "$scen" "${bw_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 "$@" ;;
        owner) afr_run "$label" "$scen" "${bw_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "$@" ;;
      esac
      assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" "$scen"
      f3_note="$f3_note $mode:$(grep -ohE "^$scen: mb=.*" "$logs/$label/stdout.txt" | grep -oE 'frame_us_avg=[0-9]+' | cut -d= -f2)us"
    done
  }
  f3_ro() {  # 28.1
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only (lavapipe has no upload-class memory type without WDBTWIN_DEVLOCAL)"; return 0; }
    local mode label m
    f3_modes upload_storage_ro f3-ro
    for mode in mirror both owner; do
      label=f3-ro-$mode
      grep -q '^upload_storage_ro: 24 MiB upload buffer in .*(flags=0x6)' "$logs/$label/stdout.txt" || bad "$label: the upload buffer is not HOST_VISIBLE|HOST_COHERENT only"
      ! grep -q 'MIRROR_SHADOW_GPU_READBACK ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: $(grep -ohE 'MIRROR_SHADOW_GPU_READBACK .*' "$logs/$label"/layer-*.log | head -1 | cut -c1-200)"
      grep -q 'MIRROR_GPU_WRITTEN ' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_GPU_WRITTEN line"
      m=$(grep -ohE 'MIRROR_GPU_WRITTEN .*' "$logs/$label"/layer-*.log 2>/dev/null | grep -vE ' submits=0 merges=0 merged_bytes=0 ' | head -1)
      [ -z "$m" ] || bad "$label: something was merged: $m"
    done
    # the size does not matter to the merge (MIRROR_GPU_WRITTEN merged_bytes=0 at 1 MiB as at 24 MiB; the frame time also depends
    # on the dirty backend, fullcopy in a container, which scans the whole shadow at every submit: reported, not checked)
    afr_run f3-ro-mirror-1mb upload_storage_ro "${bw_env[@]}" WDB_MODE=mirror WDB_SMOKE_UPLOAD_MB=1
    assert_smoke f3-ro-mirror-1mb "$logs/f3-ro-mirror-1mb/stdout.txt" "$afr_rc" upload_storage_ro
    m=$(grep -ohE 'MIRROR_GPU_WRITTEN .*' "$logs/f3-ro-mirror-1mb"/layer-*.log 2>/dev/null | grep -vE ' submits=0 merges=0 merged_bytes=0 ' | head -1)
    [ -z "$m" ] || bad "f3-ro-mirror-1mb: something was merged: $m"
    sub_note="merged=0;$f3_note 1MiB-mirror:$(grep -ohE '^upload_storage_ro: mb=.*' "$logs/f3-ro-mirror-1mb/stdout.txt" | grep -oE 'frame_us_avg=[0-9]+' | cut -d= -f2)us dirty=$(grep -ohE 'MIRROR_DIRTY backend=[a-z_]+' "$logs/f3-ro-mirror"/layer-*.log 2>/dev/null | head -1 | cut -d= -f2)"
  }
  f3_partial() {  # 28.2
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only (lavapipe has no upload-class memory type without WDBTWIN_DEVLOCAL)"; return 0; }
    local mode label mb fr note=""
    f3_modes upload_partial f3-part
    fr=$((afr_frames < 4 ? 4 : afr_frames))
    for mode in mirror both owner; do
      label=f3-part-$mode
      read -r mg by <<<"$(f3_merged "$label")"
      [ "$mg" -ge "$fr" ] 2>/dev/null && [ "$by" -ge $((16 * fr)) ] 2>/dev/null && [ "$by" -le $((32 * fr)) ] 2>/dev/null ||
        bad "$label: merges=$mg bytes=$by (expected the 16 written bytes per frame, $fr frames)"
      ! grep -q 'MIRROR_ASSERT shadow_gpu_write' "$logs/$label"/layer-*.log 2>/dev/null || bad "$label: MIRROR_ASSERT shadow_gpu_write"
      # the per-frame fields the lead reads in a game's log (AFR.md 5.4); headless: no present, so "-"
      grep -qE 'MIRROR_GPU_WRITTEN .* presents=[0-9]+ merges_per_frame=(-|[0-9.]+) merged_bytes_per_frame=(-|[0-9.]+) resolve_locked=[0-9]+' "$logs/$label"/layer-*.log 2>/dev/null ||
        bad "$label: MIRROR_GPU_WRITTEN without the per-frame fields"
      note="$note $mode:merges=$mg,bytes=$by"
    done
    sub_note="$note;$f3_note"
  }
  f3_off() {  # 28.3
    [ "$twin" -eq 1 ] || { sub_skip=1; sub_note="--twin only"; return 0; }
    afr_run f3-part-off upload_partial "${bw_env[@]}" WDB_MODE=mirror WDB_TEST_MEM=no_gpu_readback
    grep -qE '^SMOKE scenario=upload_partial result=fail' "$logs/f3-part-off/stdout.txt" || bad "f3-part-off: upload_partial passed with WDB_TEST_MEM=no_gpu_readback (the negative control must fail)"
    grep -qE '^  mismatch: frame [0-9]+ v\[0\] \(GPU\)' "$logs/f3-part-off/stdout.txt" || bad "f3-part-off: no GPU-word mismatch"
    ! grep -qE '^  mismatch: .*constant' "$logs/f3-part-off/stdout.txt" || bad "f3-part-off: the CPU's constants went wrong too"
    ! grep -q 'MIRROR_SHADOW_GPU_READBACK ' "$logs/f3-part-off"/layer-*.log 2>/dev/null || bad "f3-part-off: MIRROR_SHADOW_GPU_READBACK with the merge off"
    sub_note="fails as expected: $(grep -cE '^  mismatch' "$logs/f3-part-off/stdout.txt") mismatch lines"
  }
  f3_format() {  # 28.4: Wrapped::reserved kept an image's format and kResPresent in the same bits (fixed 2026-11-20)
    # afr_dep_mixed under exec=owner without WDB_TEST_MEM: B's frames read back through a copy from the swapchain image, whose format
    # read back as 1 (one byte per texel): every B frame of the self-check was wrong on the twin ICD before the fix.
    afr_run f3-format afr_dep_mixed "${sdev_out_owner[@]}"
    assert_smoke f3-format "$logs/f3-format/stdout.txt" "$afr_rc" afr_dep_mixed
    grep -q '^afr_dep_mixed: .*self-check ok' "$logs/f3-format/stdout.txt" || bad "f3-format: no 'self-check ok' line"
    sub_note="$(grep -ohE '^afr_dep_mixed: [0-9]+ frames presented \(self-check [a-z]+\)' "$logs/f3-format/stdout.txt")"
  }
  step28() {
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    sdev_out_owner=("${sdev_out[@]}")
    sdev WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug
    bw_env=("${sdev_out[@]}")
    [ "$twin" -eq 1 ] && bw_env+=(WDBTWIN_DEVLOCAL=1)
    run_sub 28.1 "upload_storage_ro (the Cyberpunk shape: read-only binding, 24 MiB): nothing merged in mirror, both + verify, owner" f3_ro
    run_sub 28.2 "upload_partial: a dispatch writes 16 bytes of a 24 MiB upload buffer read back every frame: those bytes merged per frame" f3_partial
    run_sub 28.3 "upload_partial with WDB_TEST_MEM=no_gpu_readback: the GPU's words are wrong (negative control)" f3_off
    run_sub 28.4 "afr_dep_mixed owner ab without WDB_TEST_MEM: B frames right (an image's format and kResPresent in separate bits)" f3_format
  }
  step26() {
    run_sub 26.1 "afr_bufstate owner ab, default WDB_AFR_BUFWRITE=both: B frames right, reason buf_storage" bw_default
    run_sub 26.2 "afr_bufstate owner ab, WDB_AFR_BUFWRITE=owner: stale B frames (negative control)" bw_owner
    run_sub 26.3 "afr_bufstate split (the step in its own command buffer), default: B frames right, draws on the owner" bw_split
    run_sub 26.4 "afr_bufstate split, WDB_AFR_BUFWRITE=owner: stale B frames (negative control)" bw_split_owner
    run_sub 26.5 "afr_bufstate exec=both + verify (bufwrite=inactive)" bw_both_exec
    run_sub 26.6 "WDB_AFR_BUFWRITE=maybe: one WARN, the default" bw_bad_knob
    run_sub 26.7 "REALAPPS U3: GPU-written upload memory read by the CPU (gpu_upload_state): none, mirror, owner" bw_u3
    run_sub 26.8 "the audit compares written storage buffers (WDB_AFR_AUDIT=4): equal by default, different with the knob owner" bw_audit
    run_sub 26.9 "WDB_AFR_REPORT=1 names the written storage buffers (AFR_BUFW_BUF)" bw_report
  }

  # ---- step 27: ruling 61, sparse resources mirrored on both devices (wdb_smoke sparse) -------------------------------------
  # sp_case <label> <shown 0|1> <pass|skip> [ENV=VAL...]: one windowed run of wdb_smoke sparse under WDB_MODE=afr; sets sp_log (the
  # scenario's layer log: the one with an AFR_SWAPCHAIN line), sp_ms (its final MIRROR_STATS), sp_chk / sp_bad (AFR_FRAME owner=b
  # against AFR_EXPECT) and sp_st (its final AFR_STATS).
  sp_case() {
    local label=$1 shown=$2 want=$3 f res; shift 3
    afr_run "$label" sparse "${afr_env[@]}" "$@"
    grep -qE "^SMOKE scenario=sparse result=$want " "$logs/$label/stdout.txt" || bad "$label: scenario sparse did not $want"
    [ "$afr_rc" -eq 0 ] || bad "$label: wdb_smoke exited $afr_rc"
    sp_log=""; sp_ms=""; sp_st=""; sp_chk=0; sp_bad=0
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_INIT ' "$f" || continue
      grep -qE "MIRROR_SPARSE_DEVICE shown=$shown " "$f" || bad "$label: ${f##*/}: no MIRROR_SPARSE_DEVICE shown=$shown"
      if grep -qE 'MIRROR_LEAK |MIRROR_ASSERT |MIRROR_B_DEGRADED ' "$f"; then grep -hE 'MIRROR_LEAK |MIRROR_ASSERT |MIRROR_B_DEGRADED ' "$f" | head -3 | cut -c1-200; bad "$label: ${f##*/}: LEAK / ASSERT / B_DEGRADED"; fi
      twin_check "$label" "$f"
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      sp_log=$f
      sp_ms=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      sp_st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
    done
    [ "$want" = skip ] && return 0
    [ -n "$sp_log" ] || { bad "$label: no layer log with AFR_SWAPCHAIN"; return 0; }
    res=$(dsync_px "$sp_log" "$logs/$label/stdout.txt" sparse 0)
    printf '%s\n' "$res" | grep -v '^checked=' || true
    sp_chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); sp_bad=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${sp_bad:-0}" -eq 0 ] || bad "$label: $sp_bad B frame(s) differ from AFR_EXPECT"
    [ "$(field "$sp_st" state)" = on ] || bad "$label: final AFR_STATS state=$(field "$sp_st" state) off_reason=$(field "$sp_st" off_reason)"
    [ "$(field "$sp_st" frames_b)" -gt 0 ] 2>/dev/null || bad "$label: frames_b=$(field "$sp_st" frames_b)"
    [ "$(field "$sp_st" handover_fail)" = 0 ] || bad "$label: handover_fail=$(field "$sp_st" handover_fail)"
    local a b u k
    a=$(field "$sp_ms" sparse_binds_a); b=$(field "$sp_ms" sparse_binds_b); u=$(field "$sp_ms" sparse_unbinds_b)
    [ "$(field "$sp_ms" sparse)" = shown ] || bad "$label: MIRROR_STATS sparse=$(field "$sp_ms" sparse)"
    [ "${a:-0}" -gt 0 ] && [ "$b" = "$a" ] || bad "$label: sparse_binds_a=$a sparse_binds_b=$b (every bind on both devices)"
    [ "${u:-0}" -gt 0 ] || bad "$label: sparse_unbinds_b=$u"
    for k in sparse_refused_shared_memory sparse_refused_queue_family sparse_missing_on_b sparse_b_failures sparse_a_failures sparse_reqs_differ sparse_skipped_b_out_of_use; do
      [ "$(field "$sp_ms" $k)" = 0 ] || bad "$label: $k=$(field "$sp_ms" $k)"
    done
    sub_note="px=$sp_chk/$sp_bad frames_b=$(field "$sp_st" frames_b) binds_a=$a binds_b=$b unbinds_b=$u excluded=$(field "$sp_ms" sparse_excluded_transfer)"
  }
  sp_both() {  # 27.1
    sp_case afr-sparse-both 1 pass WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab
    [ "$(field "$sp_st" verify_mismatch)" = 0 ] || bad "27.1: verify_mismatch=$(field "$sp_st" verify_mismatch)"
    [ "$(field "$sp_st" verify_ok)" -gt 0 ] 2>/dev/null || bad "27.1: verify_ok=$(field "$sp_st" verify_ok)"
    sub_note="$sub_note verify_ok=$(field "$sp_st" verify_ok)"
  }
  sp_owner() {  # 27.2: the application's own readback of every frame (B's frames' bytes come from B)
    sp_case afr-sparse-owner 1 pass WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    grep -q '^AFR_SELFCHECK scenario=sparse frames=[1-9][0-9]* bad=0 ' "$logs/afr-sparse-owner/stdout.txt" || bad "27.2: $(grep -h '^AFR_SELFCHECK ' "$logs/afr-sparse-owner/stdout.txt")"
  }
  sp_owner_render() {  # 27.3: no self-check: each frame is render work for its owner only; the handed-over pixels are the check
    sp_case afr-sparse-owner-render 1 pass WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0
    [ "${sp_chk:-0}" -gt 0 ] || bad "27.3: no AFR_FRAME owner=b line checked"
    [ "$(field "$sp_st" a_cbs_skipped)" -gt 0 ] 2>/dev/null || bad "27.3: a_cbs_skipped=$(field "$sp_st" a_cbs_skipped): no frame was B's alone"
  }
  sp_owner_dsync() {  # 27.4: dependency synchronisation and the audit on: the sparse image is never a candidate (counted)
    sp_case afr-sparse-dsync 1 pass WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_DEPSYNC=auto WDB_AFR_AUDIT=4 WDB_AFR_REPORT=1
    [ "$(field "$sp_ms" sparse_excluded_transfer)" -gt 0 ] 2>/dev/null || bad "27.4: sparse_excluded_transfer=$(field "$sp_ms" sparse_excluded_transfer)"
    ! grep -qE 'AFR_AUDIT_FAIL ' "$sp_log" || bad "27.4: AFR_AUDIT_FAIL"
  }
  sp_vvl() {  # 27.5: the validation layer below WDB (what the layer itself calls on A), exec=both
    have_vvl || { sub_note="validation layer not installed"; return 0; }
    vvl_env afr-sparse-vvl
    sp_case afr-sparse-vvl 1 pass WDB_AFR_EXEC=both WDB_AFR_PATTERN=ab "${venv[@]}"
    local n; n=$(grep -cE 'Validation Error' "$logs/afr-sparse-vvl/vvl.txt" 2>/dev/null || true)
    [ "${n:-0}" -eq 0 ] || { grep -m3 'Validation Error' "$logs/afr-sparse-vvl/vvl.txt" | cut -c1-300; bad "27.5: $n validation error(s)"; }
    sub_note="$sub_note vvl_errors=${n:-0}"
  }
  sp_hide() {  # 27.6: WDB_SPARSE=hide: no sparse feature, the scenario skips, AFR unaffected
    sp_case afr-sparse-hide 0 skip WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SPARSE=hide
    grep -q 'MIRROR_SPARSE knob=hide shown=0 reason=knob_hide' "$logs"/afr-sparse-hide/layer-*.log || bad "27.6: no MIRROR_SPARSE ... reason=knob_hide"
  }
  sp_negative() {  # 27.7: B gets the semaphores but no binds (as if binds were owner-only): 27.3's check must see wrong B frames
    afr_run afr-sparse-neg sparse "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_TEST_SPARSE_B_SKIP=1
    local f res chk bd
    f=$(grep -l 'AFR_SWAPCHAIN ' "$logs/afr-sparse-neg"/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "27.7: no layer log with AFR_SWAPCHAIN"; return 0; }
    res=$(dsync_px "$f" "$logs/afr-sparse-neg/stdout.txt" sparse 0)
    chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2); bd=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${chk:-0}" -gt 0 ] && [ "${bd:-0}" -gt 0 ] || bad "27.7: checked=$chk bad=$bd: the negative control must show wrong B frames"
    grep 'MIRROR_STATS ' "$f" | tail -1 | grep -q ' sparse_binds_b=0 ' || bad "27.7: sparse_binds_b is not 0 with WDB_TEST_SPARSE_B_SKIP=1"
    sub_note="bad=$bd/$chk (negative control)"
  }
  step27() {
    run_sub 27.1 "sparse: exec=both + verify, binds on both devices" sp_both
    run_sub 27.2 "sparse: owner ab with the application's readback (B frames' bytes from B)" sp_owner
    run_sub 27.3 "sparse: owner ab, render-only frames, AFR_FRAME owner=b against AFR_EXPECT" sp_owner_render
    run_sub 27.4 "sparse: owner ab with depsync=auto and the audit: the sparse image is never a transfer candidate" sp_owner_dsync
    run_sub 27.5 "sparse: exec=both with the validation layer below WDB" sp_vvl
    run_sub 27.6 "sparse: WDB_SPARSE=hide: the scenario skips, AFR unaffected" sp_hide
    run_sub 27.7 "sparse: negative control, WDB_TEST_SPARSE_B_SKIP=1: B binds nothing, its frames are wrong" sp_negative
  }

  # ---- step 25: ruling 58, packed transfers (WDB_AFR_XFER_PACK) -----------------------------------------------------------
  pk_field_sum() {  # <field> <logs...>: the sum of a field over the last AFR_XFER_PACK_STATS line of each log
    local f=$1 t n=0 v; shift
    for t in "$@"; do
      v=$(grep -ohE 'AFR_XFER_PACK_STATS .*' "$t" 2>/dev/null | tail -1 | grep -oE " $f=[0-9]+" | cut -d= -f2)
      n=$((n + ${v:-0}))
    done
    echo "$n"
  }
  pk_all() {  # 25.1: every device that brought B up in the pack runs: self-test ok; packed transfers were made; no failure reason
    local f n=0 st_bad=0 ho dep
    for f in "$logs"/*/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_XFER dev=.* rung=hostptr' "$f" || continue
      n=$((n + 1))
      grep -q 'AFR_XFER_PACK_SELFTEST .*result=ok' "$f" || { st_bad=$((st_bad + 1)); bad "25.1: ${f#"$logs"/}: $(grep -ohE 'AFR_XFER_PACK_SELFTEST .*' "$f" | head -1 | cut -c1-200)"; }
      ! grep -qE 'AFR_XFER_PACK .*pipelines=fail|raw_why=[^ ]*(pipeline|memory|storage|selftest|range)' "$f" || bad "25.1: ${f#"$logs"/}: $(grep -ohE 'pipelines=fail|raw_why=[^ ]+' "$f" | head -1)"
    done
    [ "$n" -gt 0 ] || bad "25.1: no pack run on the hostptr rung"
    ho=$(pk_field_sum pack_handover_packed "$logs"/*/layer-*.log)
    dep=$(pk_field_sum pack_dep_packed "$logs"/*/layer-*.log)
    [ "$ho" -gt 0 ] || bad "25.1: no packed handover"
    [ "$dep" -gt 0 ] || bad "25.1: no packed dependency transfer"
    sub_note="devices=$n selftest_bad=$st_bad handovers_packed=$ho dep_packed=$dep"
  }
  pk_same_as_off() {  # 25.2: the selections and audit results equal the off runs of steps 19-22
    local d label same=0 diff=0 a b
    for d in "$logs"/pack/*/; do
      label=$(basename "$d")
      [ -d "$logs/$label" ] || continue
      case $label in live-*) continue ;; esac
      a=$(ov_sel "$logs/$label"/layer-*.log; ov_aud "$logs/$label"/layer-*.log)
      b=$(ov_sel "$d"layer-*.log; ov_aud "$d"layer-*.log)
      [ -n "$a$b" ] || continue
      if [ "$a" = "$b" ]; then same=$((same + 1)); else diff=$((diff + 1)); bad "25.2: $label: off [$(printf '%s' "$a" | tr '\n' ';')] pack [$(printf '%s' "$b" | tr '\n' ';')]"; fi
    done
    [ $((same + diff)) -gt 0 ] || { sub_warn=1; bad "25.2: no run of steps 19-22 in this invocation to compare with (run --steps 19,20,22,25)"; }
    sub_note="runs compared=$((same + diff)) equal=$same different=$diff"
  }
  pk_drop() {  # 25.3: step 1 only (drop) on the handover scenarios, owner ab: pixels right, every handover packed in drop mode
    local s notes=""
    for s in $afr_scenarios; do
      afr_case "pk-drop-$s" "$s" ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_XFER_PACK=drop
      grep -qh 'AFR_XFER_PACK_CHANNEL .*client=handover .*mode=drop' "$logs/pk-drop-$s"/layer-*.log || bad "25.3: $s: no handover channel in drop mode"
      notes="$notes $s:[$sub_note] packed=$(pk_field_sum pack_handover_packed "$logs/pk-drop-$s"/layer-*.log)"
    done
    sub_note=${notes# }
  }
  pk_overlap() {  # 25.4: packing under the overlapped copy: the dependency scenarios' B frames right
    local scen note=""
    for scen in afr_dep_accum afr_dep_pingpong afr_dep_accum_rp; do
      ov_case "pk-ov-$scen" "$scen" WDB_AFR_DEPSYNC_WAIT=gpu WDB_AFR_XFER_PACK=auto
      assert_smoke "pk-ov-$scen" "$logs/pk-ov-$scen/stdout.txt" "$ov_rc" "$scen"
      [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || bad "25.4: $scen: B frames checked=$ov_chk bad=$ov_bad"
      [ "$(field "$ov_tot" overlapped)" = "$(field "$ov_tot" syncs)" ] || bad "25.4: $scen: overlapped=$(field "$ov_tot" overlapped) syncs=$(field "$ov_tot" syncs)"
      [ "$(pk_field_sum pack_dep_packed "$ov_f")" -gt 0 ] || bad "25.4: $scen: no packed dependency transfer"
      note="$note $scen:px=$ov_chk/$ov_bad,syncs=$(field "$ov_tot" syncs),packed=$(pk_field_sum pack_dep_packed "$ov_f")"
    done
    sub_note="$note"
  }
  pk_vvl() {  # 25.5: the validation layer (synchronisation validation) on A with packing
    local scen dep note="" l px_ok=1 vv_bad=""
    have_vvl || { sub_warn=1; bad "25.5: no validation layer in the image"; return; }
    for scen in afr_dep_pingpong afr_dep_accum_rp afr_draw; do
      for dep in 2 0; do
        l="pk-vvl-d$dep-$scen"
        vvl_env "$l"
        ov_case "$l" "$scen" WDB_AFR_XFER_PACK=auto WDB_AFR_DEPTH=$dep "${venv[@]}"
        if [ "$scen" = afr_draw ]; then
          local r; r=$(afr_px_check "$ov_f" "$logs/$l/stdout.txt" afr_draw 1 2>/dev/null | tail -1)
          ov_chk=$(printf '%s' "$r" | grep -oE 'checked=[0-9]+' | cut -d= -f2); ov_bad=$(printf '%s' "$r" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
          ov_chk=${ov_chk:-0}; ov_bad=${ov_bad:-0}
        fi
        [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || { px_ok=0; bad "25.5: $l: B frames checked=$ov_chk bad=$ov_bad"; }
        grep -q '^DIAG vvl_loaded=1' "$logs/$l/stdout.txt" || { px_ok=0; bad "25.5: $l: the validation layer is not loaded"; }
        if ! python3 scripts/sanitize/vvl_check.py --vvl "$logs/$l/vvl.txt" --trace "$logs/$l/sync-trace.txt" --layer-logs "$logs/$l" \
               --exceptions scripts/sanitize/vvl-exceptions.tsv --label "$l" >"$logs/$l/vvl_check.txt" 2>&1; then
          vv_bad="$vv_bad $l:$(grep -oE 'id=[^ ]+ n=[0-9]+ class=unexplained' "$logs/$l/vvl_check.txt" | cut -d' ' -f1,2 | tr ' \n' ',;')"
        fi
        note="$note $l:px=$ov_chk/$ov_bad"
      done
    done
    # Ruling 67a (review 4 N3): under --twin, the gpu form once (asked by name: auto is cpu on the twin), depth 2 with packing,
    # judged against the main list plus VX4 / VX5 (scripts/sanitize/vvl-exceptions-gpu-wait.tsv, docs/AFR.md 17.10): the
    # application's binary semaphore waits behind the layer's host-signalled timeline value. Listed so the problem stays visible.
    local gx=""
    if [ "$twin" -eq 1 ]; then
      l="pk-vvl-gpu-d2-afr_dep_pingpong"
      vvl_env "$l"
      ov_case "$l" afr_dep_pingpong WDB_AFR_XFER_PACK=auto WDB_AFR_DEPTH=2 WDB_AFR_DEPSYNC_WAIT=gpu "${venv[@]}"
      [ "$ov_chk" -gt 0 ] && [ "$ov_bad" -eq 0 ] || { px_ok=0; bad "25.5: $l: B frames checked=$ov_chk bad=$ov_bad"; }
      grep -q '^DIAG vvl_loaded=1' "$logs/$l/stdout.txt" || { px_ok=0; bad "25.5: $l: the validation layer is not loaded"; }
      grep -hq 'AFR_DEP_INIT .* wait=gpu ' "$logs/$l"/layer-*.log 2>/dev/null || { px_ok=0; bad "25.5: $l: the gpu form is not in use"; }
      if ! python3 scripts/sanitize/vvl_check.py --vvl "$logs/$l/vvl.txt" --trace "$logs/$l/sync-trace.txt" --layer-logs "$logs/$l" \
             --exceptions scripts/sanitize/vvl-exceptions-gpu-wait.tsv --label "$l" >"$logs/$l/vvl_check.txt" 2>&1; then
        vv_bad="$vv_bad $l:$(grep -oE 'id=[^ ]+ n=[0-9]+ class=unexplained' "$logs/$l/vvl_check.txt" | cut -d' ' -f1,2 | tr ' \n' ',;')"
      fi
      gx=" gpu_twin_excepted=[$(grep -oE 'id=[^ ]+ n=[0-9]+ class=exception:VX[45]' "$logs/$l/vvl_check.txt" | cut -d' ' -f1,2,3 | tr ' \n' ',;')]"
      note="$note $l:px=$ov_chk/$ov_bad"
    fi
    if [ -n "$vv_bad" ]; then
      bad "25.5: validation messages outside the documented exceptions:$vv_bad"
      [ "$px_ok" -eq 1 ] && sub_warn=1
    fi
    sub_note="$note vvl_unexplained=[${vv_bad:-none}]$gx"
  }
  pk_bench() {  # 25.6: WDB_TEST_XFER_BENCH with packing: every variant's first transfer checked byte for byte
    local f n bad_n
    afr_run pk-bench afr_clear "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_XFER_PACK=auto WDB_TEST_XFER_BENCH=96x64,67x33
    assert_smoke pk-bench "$logs/pk-bench/stdout.txt" "$afr_rc" afr_clear
    f=$(grep -l 'AFR_XFER_PACK_BENCH' "$logs/pk-bench"/layer-*.log 2>/dev/null | head -1)
    n=$(grep -c 'AFR_XFER_PACK_BENCH .*check=ok' "$f" 2>/dev/null || true)
    bad_n=$(grep -cE 'AFR_XFER_PACK_BENCH .*(check=mismatch|result=fail)' "$f" 2>/dev/null || true)
    [ "${n:-0}" -ge 28 ] && [ "${bad_n:-0}" -eq 0 ] || bad "25.6: AFR_XFER_PACK_BENCH ok=${n:-0} bad=${bad_n:-0} (expected 2 extents x 2 formats x 7 variants ok)"
    sub_note="ok=${n:-0} bad=${bad_n:-0} $(grep -ohE 'AFR_XFER_PACK_BENCH .*extent=96x64 format=VK_FORMAT_B8G8R8A8_UNORM variant=auto opaque=1 content=scene.*' "$f" 2>/dev/null | grep -oE 'ratio=[0-9.]+' | head -1)"
  }
  pk_off_quiet() {  # 25.7: with the knob unset nothing of packing appears in the other steps' runs
    local n
    n=$(grep -lE ' AFR_XFER_PACK(_[A-Z]+)? (dev|why)=' $(ls -d "$logs"/*/ 2>/dev/null | grep -vE "/(pack|overlap)/$" | sed 's|$|layer-*.log|') 2>/dev/null | wc -l | tr -d ' ')
    [ "${n:-0}" -eq 0 ] || bad "25.7: $n logs of runs without the knob have AFR_XFER_PACK lines"
    sub_note="logs with pack lines outside step 25: ${n:-0}"
  }
  pk_content() {  # 25.8: wdb_smoke --content: the GPU draws what the CPU twin expects (no layer, self-check), and owner ab with packing
    local m notes="" r
    for m in noise gradient scene; do
      afr_smoke_extra=(--content "$m")
      afr_plain_run "pk-content-plain-$m" afr_draw
      afr_case "pk-content-$m" afr_draw ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_XFER_PACK=auto
      afr_smoke_extra=()
      r=$(grep -ohE 'AFR_XFER_PACK_STATS .*' "$logs/pk-content-$m"/layer-*.log 2>/dev/null | tail -1 | grep -oE 'pack_handover_ratio=[0-9.]+')
      notes="$notes $m:[$sub_note ${r:-no ratio}]"
    done
    sub_note=${notes# }
  }
  step25() {
    local saved=$logs
    logs=$saved/pack; mkdir -p "$logs"
    ov_env=(WDB_AFR_XFER_PACK=auto)
    sub_prefix=25; sub_tag=pack
    step5; step7; step19; step20; step22
    sub_prefix=""; sub_tag=""; ov_env=()
    run_sub 25.1 "pack: every device passed the pack self-test; packed handovers and dependency transfers" pk_all
    logs=$saved
    run_sub 25.2 "pack: the same selections and audit results as the off runs of steps 19-22" pk_same_as_off
    run_sub 25.7 "pack: the knob off changes nothing (no pack line in the other steps)" pk_off_quiet
    logs=$saved/pack
    run_sub 25.3 "pack drop (step 1 only): handover scenarios, owner ab" pk_drop
    run_sub 25.4 "pack under the overlapped copy (WDB_AFR_DEPSYNC_WAIT=gpu)" pk_overlap
    run_sub 25.5 "pack: validation layer (sync validation) on A, depths 2 and 0" pk_vvl
    run_sub 25.6 "pack: WDB_TEST_XFER_BENCH variants, checked" pk_bench
    run_sub 25.8 "wdb_smoke --content noise / gradient / scene: no layer (self-check) and owner ab packed" pk_content
    logs=$saved
  }

  # ---- Step 29: ruling 63, the learning run (WDB_AFR_LEARN; docs/AFR.md 17.14) ----------------------------------------------------
  # afr_gamelike c with --gl-load load: the lighting target and the history being written are drawn over in full WITHOUT a clear
  # (LOAD, as Direct3D 12 and OpenGL engines bind a target); the G-buffer is cleared; the depth history, motion vectors and exposure
  # are read by a copy that nothing uses and then cleared. The truth the scenario knows: only the two history images (R8G8B8A8_UNORM
  # 128x72, creation ordinals 2 and 3 of that signature: G-buffer 0, lighting target 1, histories 2 and 3) carry what a later frame
  # shows. The learning run (exec=both, verify, every frame of B compared) must find exactly those, in both render-target layouts and
  # in both search forms (one at a time, halving groups); owner mode with the learned profile must give every B frame right with the
  # audit clean and copy less than the default selection; a profile that wrongly leaves a history out must show wrong B frames and
  # the audit must promote that image.
  # --gl-hist-extra 3 in the learning runs; 0 in owner mode (the extras' one-texel copies go to a device buffer, which on lavapipe is
  # readback memory: every such frame would run on both devices and nothing would be split).
  ln_args=(--gl-draws 64 --gl-threads 2 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0 --gl-history on --gl-load load)
  ln_sig_re='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x[0-9a-f]+:f0x0:t0 ord=[23]'
  # ln_learn <label> <rt sampled|attachment> <group> <hist-extra 0|3>: one learning run; sets ln_prof (the profile written) and
  # ln_sum (AFR_LEARN_SUMMARY).
  ln_learn() {
    local label=$1 rt=$2 grp=$3 ex=$4 f n_tr n_disc
    local afr_w=128 afr_h=72 afr_frames=420 afr_smoke_extra=("${ln_args[@]}" --gl-hist-extra "$ex" --gl-rt-layout "$rt")
    ln_prof=$logs/$label/learned.profile
    mkdir -p "$logs/$label"
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_SMOKE_SELFCHECK=0 WDB_AFR_LEARN=1 WDB_AFR_LEARN_FRAMES=8 \
      WDB_AFR_LEARN_SETTLE=4 WDB_AFR_LEARN_BASELINE=12 WDB_AFR_LEARN_GROUP="$grp" WDB_AFR_LEARN_OUT="$ln_prof"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    f=$(grep -l 'AFR_LEARN_INIT ' "$logs/$label"/layer-*.log 2>/dev/null | xargs grep -l 'AFR_SWAPCHAIN ' 2>/dev/null | head -1)
    ln_sum=""
    [ -n "$f" ] || { bad "$label: no layer log with AFR_LEARN_INIT and a swapchain"; return 0; }
    grep -q 'AFR_LEARN_INIT .*state=on reason=ok' "$f" || bad "$label: $(grep -ohE 'AFR_LEARN_INIT .*' "$f" | head -1) (expected state=on)"
    grep -q 'AFR_LEARN state=baseline .*exact=1 ' "$f" || bad "$label: the baseline was not exact: $(grep -ohE 'AFR_LEARN state=baseline .*' "$f" | head -1)"
    grep -q 'AFR_LEARN state=idle ' "$f" || bad "$label: the search did not finish within $afr_frames frames"
    ln_sum=$(grep -ohE 'AFR_LEARN_SUMMARY .*why=exit .*' "$f" | tail -1)
    [ -n "$ln_sum" ] || { bad "$label: no AFR_LEARN_SUMMARY why=exit"; return 0; }
    grep -ohE 'AFR_LEARN_TABLE .*' "$f" | tail -"$(field "$ln_sum" candidates)" | cut -c1-200
    [ -s "$ln_prof" ] || { bad "$label: no profile written at $ln_prof"; return 0; }
    # the truth: exactly the two histories are needed; everything else the selection chose is not needed; nothing uncertain
    n_tr=$(grep -c ' policy=transfer ' "$ln_prof" || true); n_disc=$(grep -c ' policy=discard' "$ln_prof" || true)
    [ "$(field "$ln_sum" needed)" = 2 ] && [ "$(field "$ln_sum" uncertain)" = 0 ] && [ "$(field "$ln_sum" untested)" = 0 ] && [ "$(field "$ln_sum" not_learnable)" = 0 ] \
      || bad "$label: $ln_sum (expected needed=2 uncertain=0 untested=0 not_learnable=0)"
    [ "$n_tr" = 2 ] || bad "$label: $n_tr policy=transfer lines (expected 2)"
    [ "$(grep ' policy=transfer ' "$ln_prof" | grep -cE "$ln_sig_re")" = 2 ] || bad "$label: the needed images are not the two histories: $(grep ' policy=transfer ' "$ln_prof" | cut -c1-120)"
    [ "$n_disc" = $(( $(field "$ln_sum" candidates) - 2 )) ] || bad "$label: $n_disc policy=discard lines for $(field "$ln_sum" candidates) candidates"
    ! grep -qE 'AFR_LEARN_FAIL |AFR_OFF |MIRROR_B_DEGRADED ' "$f" || bad "$label: $(grep -ohE 'AFR_LEARN_FAIL .*|AFR_OFF .*|MIRROR_B_DEGRADED .*' "$f" | head -1)"
    # no spoiled frame was shown: every differing frame was replaced by A's (shown=a), none logged as an ERROR mismatch
    ! grep -q 'ERROR AFR_VERIFY ' "$f" || bad "$label: an AFR_VERIFY ERROR line during learning"
    sub_note="candidates=$(field "$ln_sum" candidates) needed=$(field "$ln_sum" needed) not_needed=$(field "$ln_sum" not_needed) trials=$(field "$ln_sum" trials) frame=$(field "$ln_sum" frame) shown_a=$(grep -c 'shown=a' "$f")"
  }
  ln_learn_all() {  # 29.1
    local rt grp note=""
    for rt in sampled attachment; do
      for grp in 8 1; do
        ln_learn "ln-learn-$rt-g$grp-x3" "$rt" "$grp" 3
        note="$note $rt/g$grp/extra3:[$sub_note]"
      done
      ln_learn "ln-learn-$rt-g8-x0" "$rt" 8 0
      note="$note $rt/g8/extra0:[$sub_note]"
      cp "$logs/ln-learn-$rt-g8-x0/learned.profile" "$logs/ln-$rt.profile" 2>/dev/null || true
    done
    sub_note=${note# }
  }
  # ln_owner <label> <rt> [VAR=value...]: owner ab with the audit; sets ln_tot (AFR_DEP_SYNC_TOTAL), ln_aud (AFR_AUDIT_STATS), ln_px.
  ln_owner() {
    local label=$1 rt=$2 f; shift 2
    # an odd audit period: frames f % 5 == 0 fall on both owners' frames under ab (with an even one every audit frame is A's, and
    # a stale read in B's frames is never seen by the audit)
    local afr_w=128 afr_h=72 afr_frames=80 afr_smoke_extra=("${ln_args[@]}" --gl-hist-extra 0 --gl-rt-layout "$rt")
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_AUDIT=5 "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    ln_tot=""; ln_aud=""; ln_px=""; ln_log=$f
    [ -n "$f" ] || { bad "$label: no layer log with AFR_FRAME lines"; return 0; }
    ln_tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)
    ln_aud=$(grep -ohE 'AFR_AUDIT_STATS .*' "$f" | head -1)
    ln_px=$(gl_owner_px "$label" | tail -1)
  }
  ln_with_profile() {  # 29.2 / 29.3: the learned profile against the default selection
    local rt note="" bad_n ips_d ips_p bps_d bps_p
    for rt in sampled attachment; do
      [ -s "$logs/ln-$rt.profile" ] || { bad "29.2: no learned profile for $rt (29.1 did not run or failed)"; continue; }
      ln_owner "ln-default-$rt" "$rt"
      bps_d=$(field "$ln_tot" bytes_per_sync); ips_d=$(awk -v i="$(field "$ln_tot" images)" -v s="$(field "$ln_tot" syncs)" 'BEGIN { printf "%.2f", s ? i / s : 0 }')
      ln_owner "ln-profile-$rt" "$rt" WDB_AFR_PROFILE="$logs/ln-$rt.profile"
      bps_p=$(field "$ln_tot" bytes_per_sync); ips_p=$(awk -v i="$(field "$ln_tot" images)" -v s="$(field "$ln_tot" syncs)" 'BEGIN { printf "%.2f", s ? i / s : 0 }')
      bad_n=$(printf '%s\n' "$ln_px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
      [ "${bad_n:-x}" = 0 ] && printf '%s' "$ln_px" | grep -qE 'checked=[1-9]' || bad "29.2: $rt: B frames $ln_px with the learned profile (expected bad=0)"
      [ "$(field "$ln_aud" mismatch)" = 0 ] && [ "$(field "$ln_aud" audits)" -ge 1 ] 2>/dev/null || bad "29.2: $rt: audit '$ln_aud' (expected mismatch=0)"
      [ "$(field "$ln_tot" profile_promoted)" = 0 ] || bad "29.2: $rt: profile_promoted=$(field "$ln_tot" profile_promoted)"
      [ "$(field "$ln_tot" profile_left)" -ge 1 ] 2>/dev/null || bad "29.2: $rt: profile_left=$(field "$ln_tot" profile_left) (expected the images learned not needed)"
      grep -q 'AFR_PROFILE state=ok ' "$ln_log" || bad "29.2: $rt: the profile was not read: $(grep -ohE 'AFR_PROFILE .*' "$ln_log" | head -1)"
      ! grep -q 'AFR_PROFILE_ERROR ' "$ln_log" || bad "29.2: $rt: $(grep -ohE 'AFR_PROFILE_ERROR .*' "$ln_log" | head -1)"
      # 29.3: cheaper: fewer bytes per synchronisation than the default selection
      [ "${bps_p:-0}" -lt "${bps_d:-0}" ] 2>/dev/null || bad "29.3: $rt: bytes_per_sync with the profile $bps_p, default $bps_d (expected fewer)"
      note="$note $rt:[default images/sync=$ips_d bytes/sync=$bps_d; profile images/sync=$ips_p bytes/sync=$bps_p left=$(field "$ln_tot" profile_left) saved_syncs=$(field "$ln_tot" profile_saved_syncs) px=$ln_px audit=$(field "$ln_aud" ok)/$(field "$ln_aud" audits)]"
    done
    sub_note=${note# }
  }
  ln_negative() {  # 29.4: a needed image wrongly marked not needed: wrong B frames, the audit promotes it
    local src=$logs/ln-attachment.profile prof=$logs/ln-negative.profile bad_n line
    [ -s "$src" ] || { bad "29.4: no learned profile (29.1)"; return 0; }
    line=$(grep -nE " policy=transfer .*" "$src" | grep -E "ord=2 " | head -1 | cut -d: -f1)
    [ -n "$line" ] || { bad "29.4: the learned profile has no transfer line for ord=2"; return 0; }
    awk -v n="$line" 'NR == n { sub(/ policy=transfer when=written/, " policy=discard") } { print }' "$src" >"$prof"
    ln_owner ln-negative attachment WDB_AFR_PROFILE="$prof"
    bad_n=$(printf '%s\n' "$ln_px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${bad_n:-0}" -gt 0 ] || bad "29.4: B frames $ln_px with a history left out (expected bad > 0)"
    grep -qE 'WARN AFR_DEP_PROFILE_PROMOTED .*ord=2 .*audit=stale_propagated' "$ln_log" || bad "29.4: no AFR_DEP_PROFILE_PROMOTED ... ord=2 ... audit=stale_propagated"
    [ "$(field "$ln_tot" profile_promoted)" = 1 ] || bad "29.4: profile_promoted=$(field "$ln_tot" profile_promoted) (expected 1)"
    [ "$(field "$ln_aud" mismatch)" -ge 1 ] 2>/dev/null || bad "29.4: audit '$ln_aud' (expected a mismatch before the promotion)"
    # after the promotion every B frame is right again once the history is reset (every 32 frames: a wrong accumulation stays
    # wrong until the program resets it)
    local pf; pf=$(grep -ohE 'AFR_DEP_PROFILE_PROMOTED .*' "$ln_log" | grep -oE ' frame=[0-9]+' | head -1 | cut -d= -f2)
    local late; late=$(afr_px_check_from "$ln_log" "$logs/ln-negative/stdout.txt" $(( (${pf:-0} / 32 + 1) * 32 + 1 )))
    printf '%s' "$late" | grep -q 'bad=0' || bad "29.4: B frames after the promotion (frame $pf): $late"
    sub_note="px=$ln_px promoted_at=$pf after: $late audit=$(field "$ln_aud" mismatch) mismatch"
  }
  # afr_px_check_from <layer log> <stdout> <first frame>: B frames of afr_gamelike from <first frame> on against AFR_EXPECT.
  afr_px_check_from() {
    dsync_px "$1" "$2" afr_gamelike "$3" | tail -1
  }
  ln_off_quiet() {  # 29.5: the knob unset: no learning line anywhere in this invocation's other steps; malformed / wrong exec
    local n f
    n=$(grep -lE ' AFR_LEARN(_[A-Z]+)? ' $(ls -d "$logs"/*/ 2>/dev/null | grep -vE '/ln-' | sed 's|$|layer-*.log|') 2>/dev/null | wc -l | tr -d ' ')
    [ "${n:-0}" -eq 0 ] || bad "29.5: $n logs of runs without WDB_AFR_LEARN have AFR_LEARN lines"
    local afr_w=128 afr_h=72 afr_smoke_extra=("${ln_args[@]}")
    afr_run ln-owner-knob afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_LEARN=1
    assert_smoke ln-owner-knob "$logs/ln-owner-knob/stdout.txt" "$afr_rc" afr_gamelike
    grep -qh 'WDB_AFR_LEARN=1 needs WDB_AFR_EXEC=both and WDB_AFR_VERIFY=1' "$logs"/ln-owner-knob/layer-*.log || bad "29.5: no warning for WDB_AFR_LEARN=1 under exec=owner"
    ! grep -qh ' AFR_LEARN_INIT ' "$logs"/ln-owner-knob/layer-*.log || bad "29.5: AFR_LEARN_INIT under exec=owner"
    sub_note="logs with learn lines outside step 29: ${n:-0}; exec=owner: warned, off"
  }
  # ---- Step 30: ruling 66, each card keeps its own history (WDB_AFR_HISTORY=own) ----------------------------------------------
  oh_args=(--gl-draws 64 --gl-threads 2 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0 --gl-history single --gl-static on --gl-load load)
  oh_hist_re='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x16:f0x0:t0 ord=0'
  oh_scratch_re='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x15:f0x0:t0 ord=0'
  oh_static_re='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 ord=2'
  # oh_run <label> [VAR=value...] [-- smoke args]: owner ab on afr_gamelike; sets oh_log, oh_tot, oh_aud.
  oh_run() {
    local label=$1; shift
    local envs=() extra=("${oh_args[@]}")
    while [ $# -gt 0 ]; do [ "$1" = -- ] && { shift; extra=("$@"); break; }; envs+=("$1"); shift; done
    local afr_w=128 afr_h=72 afr_frames=100 afr_smoke_extra=("${extra[@]}")
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 "${envs[@]}"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    oh_log=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    oh_tot=""; oh_aud=""
    [ -n "$oh_log" ] || { bad "$label: no layer log with AFR_FRAME lines"; return 0; }
    oh_tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$oh_log" | head -1)
    oh_aud=$(grep -ohE 'AFR_AUDIT_STATS .*' "$oh_log" | head -1)
  }
  # oh_px <label> <first own frame + 1> <first frame judged against AFR_EXPECT_OWN>: B frames of the own history (see step 30's header).
  oh_px() {
    awk -v first="$2" -v from_own="$3" '
      function hx(c) { return index("0123456789abcdef", c) - 1 }
      function byte(h, i) { return hx(substr(h, 2*i-1, 1)) * 16 + hx(substr(h, 2*i, 1)) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function close8(a, b,   i, d) { for (i = 1; i <= 4; i++) { d = byte(a, i) - byte(b, i); if (d > 1 || d < -1) return 0 } return 1 }
      function same(g, w) { return length(g) == 8 && (close8(g, w) || close8(g, rev(w))) }
      function inside(g, lo, hi,   i, v) { for (i = 1; i <= 3; i++) { v = byte(g, i); if (v < byte(lo, i) - 1 || v > byte(hi, i) + 1) return 0 } return 1 }
      function between(g, lo, hi) { return inside(g, lo, hi) || inside(rev(g), lo, hi) || inside(g, rev(lo), rev(hi)) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT /) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) }
                  if ($0 ~ /^AFR_EXPECT_OWN /) { f = kv($0, "frame") + 0; o0[f] = norm(kv($0, "px0")); oc[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        f = kv($0, "frame") + 0; g0 = norm(kv($0, "px0")); gc = norm(kv($0, "pxc"))
        if (f < first) { n1++; if (!same(g0, e0[f]) || !same(gc, ec[f])) { b1++; if (s++ < 3) print "  frame " f " (synchronised): " g0 " " gc " expected " e0[f] " " ec[f] } }
        else if (f >= from_own) { n3++; if (!same(g0, o0[f]) || !same(gc, oc[f])) { b3++; if (s++ < 3) print "  frame " f " (own): " g0 " " gc " expected " o0[f] " " oc[f] }
                                  if (!same(g0, e0[f])) d3++ }
        else { n2++; if (!between(g0, o0[f], e0[f]) || !between(gc, oc[f], ec[f])) { b2++; if (s++ < 3) print "  frame " f " (becoming own): " g0 " not between " o0[f] " and " e0[f] } }
      }
      END { printf "sync_checked=%d sync_bad=%d between_checked=%d between_bad=%d own_checked=%d own_bad=%d own_differ=%d\n", n1, b1, n2, b2, n3, b3, d3 }' \
      "$logs/$1/stdout.txt" "$oh_log"
  }
  oh_own() {  # 30.1
    oh_run oh-own WDB_AFR_HISTORY=own
    [ -n "$oh_log" ] || return 0
    local hl sl fo res
    hl=$(grep -ohE "AFR_DEP_OWN .*state=own .*$oh_hist_re .*" "$oh_log" | head -1)
    sl=$(grep -ohE "AFR_DEP_OWN .*state=own .*$oh_scratch_re .*" "$oh_log" | head -1)
    [ -n "$hl" ] || bad "30.1: the history image was not kept own: $(grep -ohE 'AFR_DEP_OWN .*' "$oh_log" | head -3 | cut -c1-200)"
    [ -n "$sl" ] || bad "30.1: the scratch target was not kept own"
    ! grep -qE "AFR_DEP_OWN .*state=own .*$oh_static_re" "$oh_log" || bad "30.1: the image rendered once was kept own (it must stay synchronised)"
    grep -q 'AFR_DEP_OWN dev=D0 state=init history=own' "$oh_log" || bad "30.1: no AFR_DEP_OWN state=init line"
    fo=$(printf '%s\n' "$hl" "$sl" | grep -oE ' frame=[0-9]+' | cut -d= -f2 | sort -n | tail -1)
    [ -n "$fo" ] || return 0
    # not copied after the first time: no transfer at all after the frame the last own image was copied (the static image went at frame 0)
    local late; late=$(grep -ohE 'AFR_DEP_SYNC dev=D[0-9]+ frame=[0-9]+' "$oh_log" | awk -v f="$fo" '{ split($3, a, "="); if (a[2] + 0 > f) n++ } END { print n + 0 }')
    [ "$late" = 0 ] || bad "30.1: $late transfers after frame $fo"
    [ "$(field "$oh_tot" history)" = own ] && [ "$(field "$oh_tot" own_saved_syncs)" -gt 0 ] 2>/dev/null && [ "$(field "$oh_tot" own_images)" -ge 2 ] 2>/dev/null \
      || bad "30.1: AFR_DEP_SYNC_TOTAL history=$(field "$oh_tot" history) own_images=$(field "$oh_tot" own_images) own_saved_syncs=$(field "$oh_tot" own_saved_syncs)"
    res=$(oh_px oh-own $((fo + 1)) $(( (fo / 32 + 1) * 32 ))); printf '%s\n' "$res"
    local r; r=$(printf '%s\n' "$res" | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" between_bad)" = 0 ] && [ "$(field "$r" own_bad)" = 0 ] && [ "$(field "$r" own_checked)" -ge 10 ] 2>/dev/null \
      || bad "30.1: B frames $r"
    [ "$(field "$r" own_differ)" -ge $(( $(field "$r" own_checked) / 2 )) ] 2>/dev/null || bad "30.1: the own history did not change the frames: $r"
    sub_note="own from frame $fo: images=$(field "$oh_tot" own_images) bytes=$(field "$oh_tot" own_bytes) saved_syncs=$(field "$oh_tot" own_saved_syncs) syncs=$(field "$oh_tot" syncs) bytes_per_sync=$(field "$oh_tot" bytes_per_sync); $r"
  }
  oh_audit() {  # 30.2
    oh_run oh-audit WDB_AFR_HISTORY=own WDB_AFR_AUDIT=5
    [ -n "$oh_log" ] || return 0
    [ "$(field "$oh_aud" mismatch)" = 0 ] && [ "$(field "$oh_aud" audits)" -ge 5 ] 2>/dev/null || bad "30.2: audit $(printf '%s' "$oh_aud" | cut -c1-160)"
    [ "$(field "$oh_aud" own_history)" -gt 0 ] 2>/dev/null || bad "30.2: own_history=$(field "$oh_aud" own_history) (expected the own images reported as such)"
    ! grep -qE 'AFR_DEP_PROFILE_PROMOTED|ERROR AFR_AUDIT|WARN AFR_AUDIT_RES' "$oh_log" || bad "30.2: $(grep -ohE 'AFR_DEP_PROFILE_PROMOTED .*|ERROR AFR_AUDIT.*|WARN AFR_AUDIT_RES .*' "$oh_log" | head -1 | cut -c1-200)"
    sub_note="audits=$(field "$oh_aud" audits) ok=$(field "$oh_aud" ok) mismatch=$(field "$oh_aud" mismatch) own_history=$(field "$oh_aud" own_history)"
  }
  oh_sync() {  # 30.3
    oh_run oh-sync
    [ -n "$oh_log" ] || return 0
    local r; r=$(oh_px oh-sync 1000000 1000000 | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" sync_checked)" -ge 40 ] 2>/dev/null || bad "30.3: B frames $r"
    [ "$(field "$oh_tot" history)" = sync ] && [ "$(field "$oh_tot" own_images)" = 0 ] || bad "30.3: $(printf '%s' "$oh_tot" | grep -oE '(history|own_[a-z_]+)=[^ ]+' | tr '\n' ' ')"
    ! grep -q 'AFR_DEP_OWN ' "$oh_log" || bad "30.3: AFR_DEP_OWN lines with the default"
    sub_note="$r syncs=$(field "$oh_tot" syncs) bytes_per_sync=$(field "$oh_tot" bytes_per_sync)"
  }
  oh_ping() {  # 30.4
    oh_run oh-ping WDB_AFR_HISTORY=own -- --gl-draws 64 --gl-threads 2 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0 --gl-history on --gl-static on --gl-load load
    [ -n "$oh_log" ] || return 0
    local r; r=$(oh_px oh-ping 1000000 1000000 | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" sync_checked)" -ge 40 ] 2>/dev/null || bad "30.4: B frames $r (the ping-pong history must stay synchronised)"
    ! grep -qE 'AFR_DEP_OWN .*state=own .*sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 ord=[23] ' "$oh_log" || bad "30.4: a half of the ping-pong history was kept own"
    sub_note="$r own_images=$(field "$oh_tot" own_images) (the G-buffer, lighting and depth targets)"
  }
  oh_profile() {  # 30.5
    local prof=$logs/oh-profile.profile
    mkdir -p "$logs"
    printf 'version 1\nimage %s policy=own\nimage %s policy=teleport\n' "$oh_hist_re" "$oh_scratch_re" >"$prof"
    oh_run oh-profile WDB_AFR_PROFILE="$prof"
    [ -n "$oh_log" ] || return 0
    grep -qE "AFR_DEP_OWN .*state=own .*$oh_hist_re .*why=profile" "$oh_log" || bad "30.5: the policy=own image was not kept own"
    [ "$(grep -c 'AFR_DEP_OWN .*state=own ' "$oh_log")" = 1 ] || bad "30.5: $(grep -c 'AFR_DEP_OWN .*state=own ' "$oh_log") images own (expected 1)"
    grep -q 'AFR_PROFILE_ERROR line=3 reason=unknown_policy' "$oh_log" || bad "30.5: no AFR_PROFILE_ERROR reason=unknown_policy for line 3"
    grep -qE "AFR_DEP_IMAGE dev=D0 state=tracked $oh_scratch_re line=3 policy=transfer" "$oh_log" || bad "30.5: the unknown policy was not read as transfer"
    local fo; fo=$(grep -ohE "AFR_DEP_OWN .*state=own .*" "$oh_log" | grep -oE ' frame=[0-9]+' | cut -d= -f2 | head -1)
    local r; r=$(oh_px oh-profile $(( ${fo:-0} + 1 )) $(( (${fo:-0} / 32 + 1) * 32 )) | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" between_bad)" = 0 ] && [ "$(field "$r" own_bad)" = 0 ] || bad "30.5: B frames $r"
    sub_note="own from frame ${fo:-?}; $r"
  }
  oh_knob() {  # 30.6
    oh_run oh-knob WDB_AFR_HISTORY=maybe
    [ -n "$oh_log" ] || return 0
    grep -qh "WDB_AFR_HISTORY='maybe' is not sync|own|own_pairs; using sync" "$logs"/oh-knob/layer-*.log || bad "30.6: no warning for WDB_AFR_HISTORY=maybe"
    [ "$(field "$oh_tot" history)" = sync ] || bad "30.6: history=$(field "$oh_tot" history)"
    sub_note="warned, history=$(field "$oh_tot" history)"
  }
  # ---- Step 32: ruling 67 as reviewed, the copy-in at the first touch ---------------------------------------------------
  # tc_run <label> <at> [VAR=value...] [-- smoke args]: afr_gamelike owner ab with the ping-pong history under wait=gpu; sets tc_tot
  # (AFR_DEP_SYNC_TOTAL), tc_px (the B frames' check), tc_log.
  tc_run() {
    local label=$1 at=$2 f; shift 2
    local envs=() extra=()
    while [ $# -gt 0 ]; do [ "$1" = -- ] && { shift; extra=("$@"); break; }; envs+=("$1"); shift; done
    local afr_w=128 afr_h=72 afr_frames=${tc_frames:-160} afr_smoke_extra=(--gl-draws 16 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0 --gl-history on --gl-rt-layout attachment "${extra[@]}")
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_DEPSYNC_WAIT=gpu WDB_AFR_DEPSYNC_AT="$at" ${envs[@]+"${envs[@]}"}
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    tc_tot=""; tc_px=""; tc_log=$f
    [ -n "$f" ] || { bad "$label: no layer log with AFR_FRAME lines"; return 0; }
    tc_tot=$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)
    tc_px=$(gl_owner_px "$label" | tail -1)
    grep -qE 'AFR_INIT .*state=on' "$f" || bad "$label: AFR_INIT state=on missing"
    ! grep -qE 'AFR_OFF |MIRROR_B_DEGRADED ' "$f" || bad "$label: $(grep -ohE '(AFR_OFF|MIRROR_B_DEGRADED) .*' "$f" | head -1 | cut -c1-160)"
    [ "$(field "$tc_tot" at)" = "$at" ] || bad "$label: at=$(field "$tc_tot" at) (expected $at)"
    local bd; bd=$(printf '%s\n' "$tc_px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${bd:-x}" = 0 ] && [ "$(printf '%s\n' "$tc_px" | grep -oE 'checked=[0-9]+' | cut -d= -f2)" -ge 40 ] 2>/dev/null || bad "$label: B frames $tc_px (expected every one right)"
    [ "$(field "$tc_tot" fails)" = 0 ] || bad "$label: fails=$(field "$tc_tot" fails)"
  }
  tc_note() { printf '%s' "$tc_px $(printf '%s' "$tc_tot" | grep -oE ' (syncs|landed|land_avg|frame_submits_avg|land_first|land_last|flush_touch_tracked|flush_touch_blind|flush_present|flush_drain|flush_touch_wait|undecided|destroy_drains|flush_after_destroy|nohold_[a-z]+)=[^ ]+' | tr '\n' ' ')"; }
  tc_split_touch() {  # 32.1
    tc_run tc-split-touch touch -- --gl-split late --gl-hist-rest attachment
    [ -n "$tc_tot" ] || return 0
    local landed first la
    landed=$(field "$tc_tot" landed); first=$(field "$tc_tot" land_first); la=$(field "$tc_tot" land_avg)
    [ "${landed:-0}" -ge 40 ] 2>/dev/null || bad "32.1: landed=$landed"
    tc_dd_base=$(field "$tc_tot" destroy_drains)  # 32.5 compares (the teardown's destroys drain too)
    awk -v a="$la" 'BEGIN { exit !(a >= 0.8 && a <= 1.2) }' || bad "32.1: land_avg=$la (expected about 1: submit 1 of 3)"
    [ "$(field "$tc_tot" flush_touch_tracked)" -ge $((landed * 8 / 10)) ] 2>/dev/null || bad "32.1: flush_touch_tracked=$(field "$tc_tot" flush_touch_tracked) of $landed"
    awk -v s="$(field "$tc_tot" frame_submits_avg)" 'BEGIN { exit !(s >= 2.9 && s <= 3.1) }' || bad "32.1: frame_submits_avg=$(field "$tc_tot" frame_submits_avg) (expected 3)"
    sub_note=$(tc_note)
  }
  tc_split_start() {  # 32.2
    tc_run tc-split-start start -- --gl-split late --gl-hist-rest attachment
    [ -n "$tc_tot" ] || return 0
    [ "$(field "$tc_tot" land_first)" = "$(field "$tc_tot" landed)" ] && [ "$(field "$tc_tot" landed)" -ge 40 ] 2>/dev/null || bad "32.2: start lands at 0: land_first=$(field "$tc_tot" land_first) landed=$(field "$tc_tot" landed)"
    sub_note=$(tc_note)
  }
  tc_at0() {  # 32.3 / 32.4 <id> <label> [smoke args]: under touch the copy-in lands at submit 0, as under start
    local id=$1 label=$2; shift 2
    tc_run "$label" touch -- "$@"
    [ -n "$tc_tot" ] || return 0
    [ "$(field "$tc_tot" land_first)" = "$(field "$tc_tot" landed)" ] && [ "$(field "$tc_tot" landed)" -ge 40 ] 2>/dev/null || bad "$id: land_first=$(field "$tc_tot" land_first) landed=$(field "$tc_tot" landed) (expected every copy-in at submit 0, as start)"
    sub_note=$(tc_note)
  }
  tc_early() { tc_at0 32.3 tc-early --gl-split early --gl-hist-rest attachment; }
  tc_unsplit() { tc_at0 32.4 tc-unsplit; }
  tc_drop() {  # 32.5 (review R1)
    tc_run tc-drop touch -- --gl-split late --gl-hist-rest attachment --gl-hist-extra 1 --gl-drop-extra 40
    [ -n "$tc_tot" ] || return 0
    grep -q 'AFR_GAMELIKE_DROP frame=40 ' "$logs/tc-drop/stdout.txt" || bad "32.5: the scenario did not drop the depth history"
    [ "$(field "$tc_tot" flush_after_destroy)" = 0 ] || bad "32.5: flush_after_destroy=$(field "$tc_tot" flush_after_destroy) (a held copy-in was submitted after its image was destroyed)"
    [ "$(field "$tc_tot" destroy_drains)" -gt "${tc_dd_base:-0}" ] 2>/dev/null || bad "32.5: destroy_drains=$(field "$tc_tot" destroy_drains), 32.1 had ${tc_dd_base:-?} (expected the drop's free / destroy to drain first)"
    sub_note=$(tc_note)
  }
  tc_lines() {  # 32.6 (ruling 68 package L): the game-session lines under WDB_AFR_REPORT=1, none without it
    local tc_frames=600
    tc_run tc-lines touch WDB_AFR_REPORT=1 -- --gl-split late --gl-hist-rest attachment --gl-upload-mb 1 --gl-upload-every 1 --gl-upload-queue second
    [ -n "$tc_log" ] || return 0
    local f=$tc_log sk jp
    sk=$(grep -ohE 'AFR_DEP_SKEL dev=D0 why=periodic owner=a .*' "$f" | head -1)
    [ -n "$sk" ] || bad "32.6: no periodic AFR_DEP_SKEL line for owner a"
    [ "$(field "$sk" submits)" = 3 ] && [ "$(field "$sk" stable_pm)" -ge 900 ] 2>/dev/null || bad "32.6: $(printf '%s' "$sk" | cut -c1-220)"
    grep -qE 'AFR_DEP_SKEL dev=D0 why=destroy owner=b ' "$f" || bad "32.6: no AFR_DEP_SKEL why=destroy for owner b"
    jp=$(grep -ohE 'AFR_DEP_JOBPOS dev=D0 .*' "$f" | tail -1)  # the first ones fall in the learning window (the G-buffer copied too)
    [ "$(grep -c 'AFR_DEP_JOBPOS ' "$f")" -ge 3 ] || bad "32.6: fewer than three AFR_DEP_JOBPOS lines"
    printf '%s' "$jp" | grep -qE ' submits=3 flush_at=1 flush_cb=- flush_why=touch_tracked ' || bad "32.6: $(printf '%s' "$jp" | cut -c1-260)"
    printf '%s' "$jp" | grep -qE ' img=2d:R8G8B8A8_UNORM:128x72x1:[^ ]*:1:0:(layout_barrier|barrier|read|load|copy_src) ' || bad "32.6: the history's first tracked use is not in submit 1: $(printf '%s' "$jp" | cut -c1-300)"
    [ "$(grep -c 'AFR_DEP_JOBPOS ' "$f")" -le 60 ] || bad "32.6: $(grep -c 'AFR_DEP_JOBPOS ' "$f") JOBPOS lines (not bounded)"
    if grep -q 'no second queue of the graphics family' "$logs/tc-lines/stdout.txt"; then xq_note="no second queue on this ICD: AFR_DEP_XQ not exercised"
    else xq_note=""; grep -qE 'AFR_DEP_XQ dev=D0 frame=[0-9]+ queue=0x[0-9a-f]+ at_main_submit=0 may_touch=[01-] ' "$f" || bad "32.6: no AFR_DEP_XQ line for the upload queue"; fi
    grep -qE 'AFR_DEP_GPUPOS dev=D0 frame=[0-9]+ owner=[ab] submits=3 t_us=[0-9]+,[0-9]+,[0-9]+ clock=cpu ' "$f" || bad "32.6: no AFR_DEP_GPUPOS line"
    grep -qE 'AFR_DEP_FIRSTW dev=D0 why=destroy sig=2d:R8G8B8A8_UNORM:128x72x1:[^ ]* ord=[0-9]+ first_w_submit_p50=1 ' "$f" || bad "32.6: no AFR_DEP_FIRSTW line for a history written in submit 1"
    grep -qE 'AFR_DEP_PAIR dev=D0 sig=[^ ]+ ords=[0-9]+,[0-9]+ state=pair .* why=qualification ' "$f" || bad "32.6: the ping-pong history is not reported as a pair"
    grep -qE 'AFR_DEP_PAIR dev=D0 sig=[^ ]+ ords=[0-9]+,[0-9]+ state=pair .* why=destroy ' "$f" || bad "32.6: no AFR_DEP_PAIR why=destroy"
    [ "$(grep -c 'AFR_DEP_SKEL ' "$f")" -le 40 ] || bad "32.6: $(grep -c 'AFR_DEP_SKEL ' "$f") SKEL lines (not bounded)"
    local k; for k in tc-split-touch tc-split-start tc-early; do
      [ -d "$logs/$k" ] || continue
      ! grep -qhE 'AFR_DEP_(SKEL|JOBPOS|GPUPOS|XQ|PAIR|FIRSTW) ' "$logs/$k"/layer-*.log 2>/dev/null || bad "32.6: $k printed package L lines without WDB_AFR_REPORT"
    done
    sub_note="$(grep -c 'AFR_DEP_SKEL ' "$f") skel, $(grep -c 'AFR_DEP_JOBPOS ' "$f") jobpos, $(grep -c 'AFR_DEP_XQ ' "$f") xq, $(grep -c 'AFR_DEP_GPUPOS ' "$f") gpupos, $(grep -c 'AFR_DEP_PAIR ' "$f") pair, $(grep -c 'AFR_DEP_FIRSTW ' "$f") firstw lines; $tc_px ${xq_note:-}"
  }
  # ---- Step 40: pair mode, milestone 1 stage 1 (the skeleton, the tags, the mock) -----------------------------------------
  # pair_run <label> <scenario> [ENV=VAL...]: one afr scenario through WDB_AFR_BACKEND=pair on the pair mock. The mock's lines are on
  # the program's stderr (stderr.txt), the layer's in layer-*.log.
  pair_icd_json=$B/pair_icd/wdb_pair_icd.json
  pair_env=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair WDB_LOG_LEVEL=debug WDB_SMOKE_PAIR_FRAMES=1 WDBPAIR_TWINS=1 "VK_ICD_FILENAMES=$pair_icd_json")
  pair_run() {
    local label=$1 scen=$2; shift 2
    afr_run "$label" "$scen" "${pair_env[@]}" "$@"
  }
  # pair_layer_line <label> <pattern>: the line from the layer log of the process that presented (the one with PAIR_STATS frames>0),
  # else the last process's
  pair_logs() { ls "$logs/$1"/layer-*.log 2>/dev/null || true; }
  pair_grep() { local f; for f in $(pair_logs "$1"); do grep -h "$2" "$f" || true; done; }
  # pair_mock_ok <label> [expect-fails 0|1] [noframe-ok 0|1]: the mock saw the work (a summary with submits > 0) and, unless told, no
  # violation; noframe-ok for scenarios that keep no frame ids (afr_layout_rp, afr_secondary: the twin checks need none)
  pair_mock_ok() {
    local label=$1 want_fail=${2:-0} noframe_ok=${3:-0} err=$logs/$1/stderr.txt sm
    sm=$(grep -h '^WDBPAIR_SUMMARY ' "$err" | grep -v ' submits=0 ' | tail -1 || true)
    [ -n "$sm" ] || { bad "$label: no WDBPAIR_SUMMARY with submits > 0 (did the mock run?)"; return 0; }
    if [ "$want_fail" = 0 ]; then
      if grep -q '^WDBPAIR_FAIL ' "$err"; then grep -h '^WDBPAIR_FAIL ' "$err" | head -5 | cut -c1-200; bad "$label: WDBPAIR_FAIL above"; fi
      for k in untagged dup fails; do [ "$(field "$sm" $k)" = 0 ] || bad "$label: mock $k=$(field "$sm" $k)"; done
    fi
    [ "$noframe_ok" = 1 ] || [ "$(field "$sm" noframe)" = 0 ] || bad "$label: mock noframe=$(field "$sm" noframe): a batch without the program's frame id"
    [ "$(field "$sm" mem)" = split ] || bad "$label: mock mem=$(field "$sm" mem), expected split (the pair driver's memory classes)"
    pair_sm=$sm
  }
  pair_init_is() {  # <label> <state> <reason>
    local l; l=$(pair_grep "$1" 'PAIR_INIT dev=.* state=' | tail -1)
    [ -n "$l" ] || { bad "$1: no PAIR_INIT line"; return 0; }
    [ "$(field "$l" state)" = "$2" ] || bad "$1: PAIR_INIT state=$(field "$l" state), expected $2"
    [ "$(field "$l" reason)" = "$3" ] || bad "$1: PAIR_INIT reason=$(field "$l" reason), expected $3"
    pair_init=$l
  }
  pair_no_mirror() {  # <label>: no device B was brought up
    if pair_grep "$1" 'MIRROR_INIT\|MIRROR_ICD \|AFR_INIT ' | grep -q .; then bad "$1: a two-device line under WDB_AFR_BACKEND=pair: $(pair_grep "$1" 'MIRROR_INIT\|MIRROR_ICD \|AFR_INIT ' | head -1 | cut -c1-160)"; fi
  }

  pe_entry() {
    local note="" l
    pair_run pair-entry-ok afr_gpuload
    assert_smoke pair-entry-ok "$logs/pair-entry-ok/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is pair-entry-ok on ok; pair_mock_ok pair-entry-ok; pair_no_mirror pair-entry-ok
    for k in cards=2 pci_a=0000:03:00.0 pci_b=0000:07:00.0; do case " $pair_init " in *" $k "*) ;; *) bad "pair-entry-ok: PAIR_INIT lacks $k" ;; esac; done
    for e in VK_WDB_pair VK_EXT_shader_object VK_EXT_shader_module_identifier VK_KHR_pipeline_binary VK_EXT_host_image_copy VK_KHR_ray_query \
             VK_KHR_external_memory_fd VK_EXT_calibrated_timestamps VK_AMD_buffer_marker; do
      case "$pair_init" in *"$e"*) ;; *) bad "pair-entry-ok: PAIR_INIT hidden= lacks $e" ;; esac
    done
    pair_grep pair-entry-ok 'PAIR_BACKEND ' | grep -q 'chosen=pair' || bad "pair-entry-ok: no PAIR_BACKEND chosen=pair"
    note="ok"
    # refusals: every tag A (the mock checks it from frame 0 on), the scenario passes
    for r in "target_env RADV_PAIR_TARGET=a" "one_card WDBPAIR_CARDS=1" "card_lost WDBPAIR_CARD_LOST=1" "no_entry WDBPAIR_NO_ENTRY=1"; do
      set -- $r
      pair_run "pair-entry-$1" afr_gpuload "$2" WDBPAIR_ALL_A_FROM=0
      assert_smoke "pair-entry-$1" "$logs/pair-entry-$1/stdout.txt" "$afr_rc" afr_gpuload
      pair_init_is "pair-entry-$1" off "$1"
      pair_mock_ok "pair-entry-$1"
      [ "$(field "$pair_sm" b)" = 0 ] && [ "$(field "$pair_sm" both)" = 0 ] || bad "pair-entry-$1: refused but the mock saw b=$(field "$pair_sm" b) both=$(field "$pair_sm" both)"
      note="$note $1"
    done
    # plain lavapipe (no mock): not a pair device, passed through, no device B
    afr_run pair-entry-plain afr_gpuload WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair WDB_LOG_LEVEL=debug
    assert_smoke pair-entry-plain "$logs/pair-entry-plain/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is pair-entry-plain off no_ext; pair_no_mirror pair-entry-plain
    # auto on plain lavapipe: the two-device mode
    afr_run pair-entry-auto afr_gpuload "${afr_env[@]}" WDB_AFR_BACKEND=auto WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    assert_smoke pair-entry-auto "$logs/pair-entry-auto/stdout.txt" "$afr_rc" afr_gpuload
    pair_grep pair-entry-auto 'PAIR_BACKEND ' | grep -q 'chosen=devices' || bad "pair-entry-auto: no PAIR_BACKEND chosen=devices"
    pair_grep pair-entry-auto 'AFR_INIT .*state=on' | grep -q . || bad "pair-entry-auto: the two-device mode did not come up (no AFR_INIT state=on)"
    if pair_grep pair-entry-auto 'PAIR_INIT ' | grep -q .; then bad "pair-entry-auto: a PAIR_INIT line on a plain device under auto"; fi
    # malformed: one WARN, the two-device mode
    afr_run pair-entry-bad afr_gpuload "${afr_env[@]}" WDB_AFR_BACKEND=pairs WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab
    assert_smoke pair-entry-bad "$logs/pair-entry-bad/stdout.txt" "$afr_rc" afr_gpuload
    pair_grep pair-entry-bad "WDB_AFR_BACKEND='pairs' is not" | grep -q . || bad "pair-entry-bad: no WARN for WDB_AFR_BACKEND=pairs"
    # what the application sees: vulkaninfo through the layer on the mock, and without the layer
    if command -v vulkaninfo >/dev/null 2>&1; then
      local vd=$logs/pair-entry-vulkaninfo; mkdir -p "$vd"
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" WDB_LOG_DIR="$vd" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair vulkaninfo >"$vd/with.txt" 2>&1 || true
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" vulkaninfo >"$vd/without.txt" 2>&1 || true
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" WDB_LOG_DIR="$vd" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair WDB_PAIR_SHOW_DEFAULTS=0 vulkaninfo >"$vd/nodef.txt" 2>&1 || true
      grep -q 'VK_WDB_pair' "$vd/without.txt" || bad "pair-entry-vulkaninfo: the mock does not list VK_WDB_pair without the layer"
      if grep -q 'VK_WDB_pair' "$vd/with.txt"; then bad "pair-entry-vulkaninfo: VK_WDB_pair visible through the layer"; fi
      if grep -q 'VK_EXT_shader_object' "$vd/without.txt"; then
        if grep -q 'VK_EXT_shader_object' "$vd/with.txt"; then bad "pair-entry-vulkaninfo: VK_EXT_shader_object visible through the layer"; fi
        note="$note vulkaninfo(VK_WDB_pair,shader_object hidden)"
      else
        note="$note vulkaninfo(VK_WDB_pair hidden; lavapipe lists no shader_object)"
      fi
    else
      note="$note vulkaninfo:absent"; sub_warn=1
    fi
    sub_note=$note
  }

  pe_tags() {
    local note="" p l st
    for p in ab b aab; do
      pair_run "pair-gpuload-$p" afr_gpuload WDB_AFR_PATTERN=$p
      assert_smoke "pair-gpuload-$p" "$logs/pair-gpuload-$p/stdout.txt" "$afr_rc" afr_gpuload
      grep -q '^afr_gpuload: self-check=on' "$logs/pair-gpuload-$p/stdout.txt" || bad "pair-gpuload-$p: the scenario's self-check was off"
      pair_init_is "pair-gpuload-$p" on ok; pair_mock_ok "pair-gpuload-$p"; pair_no_mirror "pair-gpuload-$p"
      [ "$(field "$pair_sm" presents)" -eq "$afr_frames" ] 2>/dev/null || bad "pair-gpuload-$p: mock presents=$(field "$pair_sm" presents), expected $afr_frames"
      case $p in
        ab|aab) [ "$(field "$pair_sm" present_b)" -gt 0 ] && [ "$(field "$pair_sm" present_a)" -gt 0 ] || bad "pair-gpuload-$p: presents a=$(field "$pair_sm" present_a) b=$(field "$pair_sm" present_b)" ;;
        b) [ "$(field "$pair_sm" present_a)" = 1 ] || bad "pair-gpuload-b: present_a=$(field "$pair_sm" present_a), expected 1 (the loading frame)" ;;
      esac
      st=$(pair_grep "pair-gpuload-$p" 'PAIR_STATS .*why=destroy' | grep -v ' frames=0 ' | tail -1)
      [ "$(field "$st" state)" = on ] && [ "$(field "$st" fatal)" = 0 ] || bad "pair-gpuload-$p: final PAIR_STATS state=$(field "$st" state) fatal=$(field "$st" fatal)"
      # ruling 81b: before the first present everything runs on both cards, for every pattern: afr_gpuload's frame-0 command buffer
      # has a readback (a side effect), both cards write it
      [ "$(field "$pair_sm" loading_single)" = 0 ] || bad "pair-gpuload-$p: mock loading_single=$(field "$pair_sm" loading_single)"
      [ "$(field "$pair_sm" loading_both)" -ge 1 ] 2>/dev/null || bad "pair-gpuload-$p: mock loading_both=$(field "$pair_sm" loading_both): no both-card batch before the first present"
      [ "$(field "$pair_sm" loading_side_both)" -ge 1 ] 2>/dev/null || bad "pair-gpuload-$p: mock loading_side_both=$(field "$pair_sm" loading_side_both): the frame-0 side-effect command buffer did not run on both cards"
      [ "$(field "$st" both_side_loading)" -ge 1 ] 2>/dev/null || bad "pair-gpuload-$p: PAIR_STATS both_side_loading=$(field "$st" both_side_loading)"
      note="$note $p:[a=$(field "$pair_sm" a) b=$(field "$pair_sm" b) both=$(field "$pair_sm" both) pa=$(field "$pair_sm" present_a) pb=$(field "$pair_sm" present_b) loading_side_both=$(field "$pair_sm" loading_side_both)]"
    done
    pair_run pair-gamelike-ab afr_gamelike WDB_AFR_PATTERN=ab
    assert_smoke pair-gamelike-ab "$logs/pair-gamelike-ab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is pair-gamelike-ab on ok; pair_mock_ok pair-gamelike-ab
    note="$note gamelike:[a=$(field "$pair_sm" a) b=$(field "$pair_sm" b) both=$(field "$pair_sm" both)]"
    # the split path: --gl-split late --gl-batch one puts the frame's three parts into ONE batch; under exec=both the middle part (no
    # side effect) runs on both cards and the others on the owner, each with its twin: [W: waits, both][owner][twin][both][owner][twin +
  # signals] every frame
    local afr_smoke_extra=(--gl-split late --gl-batch one)
    pair_run pair-gamelike-split afr_gamelike WDB_AFR_PATTERN=ab WDB_AFR_EXEC=both WDB_PAIR_SHADOW=1
    assert_smoke pair-gamelike-split "$logs/pair-gamelike-split/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is pair-gamelike-split on ok; pair_mock_ok pair-gamelike-split
    st=$(pair_grep pair-gamelike-split 'PAIR_STATS .*why=destroy' | grep -v ' frames=0 ' | tail -1)
    [ "$(field "$st" splits)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "pair-gamelike-split: PAIR_STATS splits=$(field "$st" splits), expected >= $((afr_frames - 1))"
    # stage 2: each owner part is followed by its twin on the other card; stage 3 (shadow timelines, the default): the acquire wait
    # (no producer the layer submitted) on the first batch, the last batch on each card carries its shadow signal (+), the
    # application's signal on an empty batch of its own (Es): [owner~1][twin][both][owner+][twin+][Es]. 41.7 checks the stage-2
    # plan ([W][owner][twin][both][owner][twin + signals]) under WDB_PAIR_SHADOW=off.
    pair_grep pair-gamelike-split 'PAIR_SPLIT .*shape=B1~1,tA1,X1,B1+,tA1+,Es ' | grep -q . || bad "pair-gamelike-split: no PAIR_SPLIT shape=B1~1,tA1,X1,B1+,tA1+,Es"
    pair_twin_ok pair-gamelike-split $((2 * (afr_frames - 1)))
    note="$note split:[splits=$(field "$st" splits) mock_batches=$(field "$pair_sm" batches) both=$(field "$pair_sm" both)]"
    # the lean plan (WDB_PAIR_SHADOW=0, the default, ruling 81f): the acquire's binary wait on card A's first batch (the twin of a card-B
    # frame moves in front), card B's first batch with waitOtherCard; the signals on the last batch: five batches, no wait batch
    pair_run pair-gamelike-split-lean afr_gamelike WDB_AFR_PATTERN=ab WDB_AFR_EXEC=both
    assert_smoke pair-gamelike-split-lean "$logs/pair-gamelike-split-lean/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is pair-gamelike-split-lean on ok; pair_mock_ok pair-gamelike-split-lean
    pair_grep pair-gamelike-split-lean 'PAIR_SPLIT .*owner=b shape=tA1~1,B1,X1,B1,tA1 .*shadow=0' | grep -q . || bad "pair-gamelike-split-lean: no PAIR_SPLIT owner=b shape=tA1~1,B1,X1,B1,tA1"
    pair_grep pair-gamelike-split-lean 'PAIR_SPLIT .*owner=a shape=A1~1,tB1,X1,A1,tB1 .*shadow=0' | grep -q . || bad "pair-gamelike-split-lean: no PAIR_SPLIT owner=a shape=A1~1,tB1,X1,A1,tB1"
    [ "$(field "$pair_sm" wait_other)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "pair-gamelike-split-lean: mock wait_other=$(field "$pair_sm" wait_other)"
    [ "$(field "$pair_sm" twin_before)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "pair-gamelike-split-lean: mock twin_before=$(field "$pair_sm" twin_before)"
    pair_twin_ok pair-gamelike-split-lean $((2 * (afr_frames - 1)))
    note="$note lean:[mock_batches=$(field "$pair_sm" batches) wait_other=$(field "$pair_sm" wait_other) twin_before=$(field "$pair_sm" twin_before)]"
    sub_note=${note# }
  }

  pe_fallback() {
    local l f=10 note
    pair_run pair-fallback afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_FALLBACK_AT=$f
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/pair-fallback/stdout.txt" || bad "pair-fallback: the program did not fail after the fallback"
    grep -q 'VK_ERROR_DEVICE_LOST' "$logs/pair-fallback/stdout.txt" || bad "pair-fallback: the program was not told VK_ERROR_DEVICE_LOST"
    grep -q '^WDBPAIR_INJECT ' "$logs/pair-fallback/stderr.txt" || bad "pair-fallback: the mock did not inject"
    l=$(pair_grep pair-fallback 'PAIR_FATAL ' | head -1)
    [ -n "$l" ] || bad "pair-fallback: no PAIR_FATAL line"
    [ "$(field "$l" reason)" = fallback ] || bad "pair-fallback: PAIR_FATAL reason=$(field "$l" reason)"
    [ "$(field "$l" frame)" = $f ] || bad "pair-fallback: PAIR_FATAL frame=$(field "$l" frame), expected $f (the present that saw it)"
    pair_mock_ok pair-fallback
    [ "$(field "$pair_sm" b_after_fallback)" = 0 ] || bad "pair-fallback: b_after_fallback=$(field "$pair_sm" b_after_fallback)"
    note="fatal at $f, b_after_fallback=0"
    # negative control: the fallback is hidden from vkGetPairInfoWDB: the layer keeps tagging B, the driver loses the device
    pair_run pair-fallback-hidden afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_FALLBACK_AT=$f WDBPAIR_HIDE_FALLBACK=1
    grep -q '^WDBPAIR_LOST ' "$logs/pair-fallback-hidden/stderr.txt" || bad "pair-fallback-hidden: the mock did not lose the device on a card-B batch"
    if pair_grep pair-fallback-hidden 'PAIR_FATAL .*reason=fallback' | grep -q .; then bad "pair-fallback-hidden: PAIR_FATAL reason=fallback although hidden"; fi
    grep -q 'VK_ERROR_DEVICE_LOST' "$logs/pair-fallback-hidden/stdout.txt" || bad "pair-fallback-hidden: the program was not told VK_ERROR_DEVICE_LOST"
    note="$note; hidden: device lost ($(pair_grep pair-fallback-hidden 'PAIR_FATAL ' | grep -oE 'reason=[a-z_]+' | head -1))"
    # WDB_TEST_PAIR_OFF_AT (ruling 81d): pair mode stops at the present of frame f: FATAL while card B may execute (PAIR_FATAL dry=0, the
    # program told VK_ERROR_DEVICE_LOST), every later tag A
    pair_run pair-off afr_gpuload WDB_AFR_PATTERN=ab WDB_TEST_PAIR_OFF_AT=$f WDBPAIR_ALL_A_FROM=$((f + 1))
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/pair-off/stdout.txt" || bad "pair-off: the program did not fail after PAIR_FATAL"
    grep -q 'VK_ERROR_DEVICE_LOST' "$logs/pair-off/stdout.txt" || bad "pair-off: the program was not told VK_ERROR_DEVICE_LOST"
    l=$(pair_grep pair-off 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = test ] && [ "$(field "$l" dry)" = 0 ] || bad "pair-off: PAIR_FATAL reason=$(field "$l" reason) dry=$(field "$l" dry), expected test / 0"
    if pair_grep pair-off 'PAIR_OFF ' | grep -q .; then bad "pair-off: a PAIR_OFF line (ruling 81d: PAIR_FATAL)"; fi
    pair_mock_ok pair-off
    note="$note; off at $f: PAIR_FATAL dry=0, device lost"
    # ... under DRY: not fatal, the same line with dry=1, the program passes
    pair_run pair-off-dry afr_gpuload WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_TEST_PAIR_OFF_AT=$f
    assert_smoke pair-off-dry "$logs/pair-off-dry/stdout.txt" "$afr_rc" afr_gpuload
    l=$(pair_grep pair-off-dry 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = test ] && [ "$(field "$l" dry)" = 1 ] || bad "pair-off-dry: PAIR_FATAL reason=$(field "$l" reason) dry=$(field "$l" dry), expected test / 1"
    pair_mock_ok pair-off-dry
    note="$note; dry: PAIR_FATAL dry=1, program passed"
    # a layer exception in the submit path (WDB_TEST_PAIR_THROW_AT, ruling 81d / M1R-5): every batch of that call and every later one tagged
    # A (the mock checks from that vkQueueSubmit on), never untagged; PAIR_FATAL reason=exception and the EXCEPTION line; device lost
    local tsub=12
    pair_run pair-throw afr_gpuload WDB_AFR_PATTERN=ab WDB_TEST_PAIR_THROW_AT=$tsub WDBPAIR_ALL_A_FROM_SUBMIT=$tsub
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/pair-throw/stdout.txt" || bad "pair-throw: the program did not fail after the exception"
    grep -q 'VK_ERROR_DEVICE_LOST' "$logs/pair-throw/stdout.txt" || bad "pair-throw: the program was not told VK_ERROR_DEVICE_LOST"
    l=$(pair_grep pair-throw 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = exception ] && [ "$(field "$l" where)" = submit ] && [ "$(field "$l" dry)" = 0 ] || bad "pair-throw: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-160)'"
    pair_grep pair-throw 'EXCEPTION where=pair_QueueSubmit' | grep -q 'WDB_TEST_PAIR_THROW_AT' || bad "pair-throw: no EXCEPTION line naming the test throw"
    pair_mock_ok pair-throw
    [ "$(field "$pair_sm" untagged)" = 0 ] || bad "pair-throw: mock untagged=$(field "$pair_sm" untagged)"
    note="$note; exception at submit $tsub: PAIR_FATAL, all A, untagged=0"
    pair_run pair-throw-dry afr_gpuload WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_TEST_PAIR_THROW_AT=$tsub
    assert_smoke pair-throw-dry "$logs/pair-throw-dry/stdout.txt" "$afr_rc" afr_gpuload
    l=$(pair_grep pair-throw-dry 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = exception ] && [ "$(field "$l" dry)" = 1 ] || bad "pair-throw-dry: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-160)'"
    pair_mock_ok pair-throw-dry
    # M1R-15: the pair decision at vkCreateInstance throws: a pass-through (no device B, no pair mode), the program passes; pair and auto;
    # on plain lavapipe (the pass-through's submits are untagged, which the mock would rightly fail)
    local bk; for bk in pair auto; do
      afr_run "pair-throw-instance-$bk" afr_gpuload WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=$bk WDB_LOG_LEVEL=debug WDB_TEST_PAIR_THROW_INSTANCE=1
      assert_smoke "pair-throw-instance-$bk" "$logs/pair-throw-instance-$bk/stdout.txt" "$afr_rc" afr_gpuload
      pair_grep "pair-throw-instance-$bk" 'PAIR_BACKEND .*chosen=none reason=exception' | grep -q . || bad "pair-throw-instance-$bk: no PAIR_BACKEND chosen=none reason=exception"
      if pair_grep "pair-throw-instance-$bk" 'PAIR_INIT \|MIRROR_INIT\|AFR_INIT ' | grep -q .; then bad "pair-throw-instance-$bk: a pair or two-device line after the failed decision"; fi
    done
    note="$note; instance throw (pair, auto): pass-through"
    sub_note=$note
  }

  pe_devices() {
    afr_each afr-ab-devices ab 0 WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_BACKEND=devices
    local s
    for s in $afr_scenarios; do
      if pair_grep "afr-ab-devices-$s" 'PAIR_[A-Z_]* dev=\|PAIR_BACKEND ' | grep -q .; then bad "afr-ab-devices-$s: a pair-mode line under WDB_AFR_BACKEND=devices: $(pair_grep "afr-ab-devices-$s" 'PAIR_[A-Z_]* dev=\|PAIR_BACKEND ' | head -1 | cut -c1-160)"; fi
    done
  }


  # ---- Step 40.5-40.9: stage 2, lean contents (the twin, the placement flags, DRY mode, the statistics) ---------------------------
  # pair_stats <label>: the last PAIR_STATS why=destroy line of the presenting process (frames > 0)
  pair_stats() { pair_grep "$1" 'PAIR_STATS .*why=destroy' | grep -v ' frames=0 ' | tail -1; }
  # pair_twin_ok <label> <min twin batches>: the mock saw at least that many twin batches, each equal to its command buffers' operations
  pair_twin_ok() {
    local label=$1 want=$2 tb
    tb=$(field "$pair_sm" twin_batches)
    [ "$tb" -ge "$want" ] 2>/dev/null || bad "$label: mock twin_batches=$tb, expected >= $want"
    [ "$(field "$pair_sm" twin_ok)" = "$tb" ] || bad "$label: mock twin_ok=$(field "$pair_sm" twin_ok) of twin_batches=$tb"
    for k in twin_missing twin_mismatch; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$label: mock $k=$(field "$pair_sm" $k)"; done
    [ "$(field "$pair_sm" twin_ops)" -gt 0 ] 2>/dev/null || bad "$label: mock twin_ops=$(field "$pair_sm" twin_ops): hollow twins"
  }
  pe_twin() {
    local note="" st v
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    pair_run pair-twin afr_gamelike WDB_AFR_PATTERN=ab
    assert_smoke pair-twin "$logs/pair-twin/stdout.txt" "$afr_rc" afr_gamelike
    grep -q '^afr_gamelike: self-check=on' "$logs/pair-twin/stdout.txt" || bad "pair-twin: the scenario's self-check was off"
    grep -qE '^AFR_GAMELIKE .* tex=1 ' "$logs/pair-twin/stdout.txt" || bad "pair-twin: no AFR_GAMELIKE tex=1"
    pair_init_is pair-twin on ok; pair_mock_ok pair-twin; pair_twin_ok pair-twin $((afr_frames - 1))
    st=$(pair_stats pair-twin)
    [ "$(field "$st" twins)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "pair-twin: PAIR_STATS twins=$(field "$st" twins)"
    [ "$(field "$st" cb_twin)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "pair-twin: PAIR_STATS cb_twin=$(field "$st" cb_twin)"
    [ "$(field "$st" batches_twin)" = "$(field "$pair_sm" twin_batches)" ] || bad "pair-twin: PAIR_STATS batches_twin=$(field "$st" batches_twin), mock twin_batches=$(field "$pair_sm" twin_batches)"
    for k in twin_fail twins_dropped cb_unknown; do [ "$(field "$st" $k)" = 0 ] || bad "pair-twin: PAIR_STATS $k=$(field "$st" $k)"; done
    [ "$(field "$st" twins_alloc)" -le $((afr_frames + 4)) ] 2>/dev/null || bad "pair-twin: twins_alloc=$(field "$st" twins_alloc)"
    note="tex: twin_batches=$(field "$pair_sm" twin_batches) ops=$(field "$pair_sm" twin_ops) twins=$(field "$st" twins) twin_cmds=$(field "$st" twin_cmds)"
    # variants: the static image and the mip images (on the two cards these are reported, not expected right: no copies), the event
    # wait (PMR-15), the secondaries of --gl-threads (with the upload on a second queue where there is one)
    for v in "static --gl-static on" "mips --gl-mips on" "events --gl-events on --gl-tex on --gl-upload-every 2" \
             "threads --gl-threads 3 --gl-tex on --gl-upload-every 2 --gl-upload-queue second"; do
      set -- $v; local lab=pair-twin-$1; shift
      local afr_smoke_extra=("$@")
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_twin_ok "$lab" $((afr_frames - 1))
      st=$(pair_stats "$lab")
      case $lab in *events) [ "$(field "$st" twin_waitev)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS twin_waitev=$(field "$st" twin_waitev)" ;; esac
      note="$note; ${lab#pair-twin-}: $(field "$pair_sm" twin_ok)/$(field "$pair_sm" twin_batches)"
    done
    # legacy render passes (replayed empty) and secondaries' twins executed from the primary's twin; no frame ids in these scenes
    local afr_smoke_extra=()
    for v in afr_layout_rp afr_secondary; do
      pair_run "pair-twin-$v" "$v" WDB_AFR_PATTERN=ab
      assert_smoke "pair-twin-$v" "$logs/pair-twin-$v/stdout.txt" "$afr_rc" "$v"
      pair_init_is "pair-twin-$v" on ok; pair_mock_ok "pair-twin-$v" 0 1; pair_twin_ok "pair-twin-$v" 10
      st=$(pair_stats "pair-twin-$v")
      case $v in
        afr_layout_rp) [ "$(field "$st" twin_rp)" -gt 0 ] 2>/dev/null || bad "pair-twin-$v: PAIR_STATS twin_rp=$(field "$st" twin_rp)" ;;
        afr_secondary) [ "$(field "$st" twin_sec_exec)" -gt 0 ] 2>/dev/null || bad "pair-twin-$v: PAIR_STATS twin_sec_exec=$(field "$st" twin_sec_exec)" ;;
      esac
      note="$note; $v: $(field "$pair_sm" twin_ok)/$(field "$pair_sm" twin_batches) rp=$(field "$st" twin_rp) sec=$(field "$st" twin_sec_exec)"
    done
    sub_note=$note
  }
  pe_notwin() {
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2) st other
    pair_run pair-notwin afr_gamelike WDB_AFR_PATTERN=ab WDB_TEST_PAIR_NO_TWIN=1
    assert_smoke pair-notwin "$logs/pair-notwin/stdout.txt" "$afr_rc" afr_gamelike  # lavapipe has one memory: the picture is right anyway
    pair_init_is pair-notwin on ok; pair_mock_ok pair-notwin 1
    [ "$(field "$pair_sm" twin_missing)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "pair-notwin: mock twin_missing=$(field "$pair_sm" twin_missing), expected >= $((afr_frames - 1)) (the negative control did not fail)"
    [ "$(field "$pair_sm" twin_batches)" = 0 ] || bad "pair-notwin: mock twin_batches=$(field "$pair_sm" twin_batches)"
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/pair-notwin/stderr.txt" | grep -v '^WDBPAIR_FAIL twin_missing ' | head -1 || true)
    [ -z "$other" ] || bad "pair-notwin: a failure other than twin_missing: $other"
    st=$(pair_stats pair-notwin)
    [ "$(field "$st" twins_dropped)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "pair-notwin: PAIR_STATS twins_dropped=$(field "$st" twins_dropped)"
    grep -q 'WDB_TEST_PAIR_NO_TWIN=1' "$(pair_logs pair-notwin | tail -1)" || bad "pair-notwin: no PAIR_INIT line for the knob"
    sub_note="twin_missing=$(field "$pair_sm" twin_missing) twins_dropped=$(field "$st" twins_dropped)"
  }
  pe_dry() {
    local note="" st sc
    for sc in afr_gamelike afr_gpuload; do
      local afr_smoke_extra=() lab=pair-dry-$sc
      [ $sc = afr_gamelike ] && afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
      pair_run "$lab" "$sc" WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" "$sc"
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      for k in b both present_b twin_batches; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k): card B got work in DRY mode"; done
      st=$(pair_stats "$lab")
      [ "$(field "$st" dry)" = 1 ] || bad "$lab: PAIR_STATS dry=$(field "$st" dry)"
      for k in sent_b sent_both present_b; do [ "$(field "$st" $k)" = 0 ] || bad "$lab: PAIR_STATS $k=$(field "$st" $k)"; done
      # the plan is counted as in a real run: B frames, B batches (twins and owner batches), the twins recorded
      [ "$(field "$st" frames_b)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS frames_b=$(field "$st" frames_b)"
      [ "$(field "$st" batches_b)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS batches_b=$(field "$st" batches_b) (the planned card-B batches)"
      [ "$(field "$st" twins)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS twins=$(field "$st" twins)"
      [ "$(field "$st" dry_twin_batches)" = "$(field "$st" batches_twin)" ] || bad "$lab: dry_twin_batches=$(field "$st" dry_twin_batches) batches_twin=$(field "$st" batches_twin)"
      # DRY=1 (ruling 81f): the driver gets each application batch as it is, tagged A: as many driver batches as application batches
      [ $(( $(field "$st" drv_app) + $(field "$st" drv_appempty) )) = "$(field "$st" app_batches)" ] 2>/dev/null || bad "$lab: drv_app=$(field "$st" drv_app) drv_appempty=$(field "$st" drv_appempty) app_batches=$(field "$st" app_batches)"
      for k in drv_twin drv_sink drv_wait drv_sig drv_fence; do [ "$(field "$st" $k)" = 0 ] || bad "$lab: PAIR_STATS $k=$(field "$st" $k) in DRY=1"; done
      [ "$(field "$pair_sm" batches)" = "$(field "$st" app_batches)" ] || bad "$lab: mock batches=$(field "$pair_sm" batches), application batches $(field "$st" app_batches)"
      note="$note $sc:[planned b=$(field "$st" batches_b) twins=$(field "$st" twins) sent_b=$(field "$st" sent_b) mock b=$(field "$pair_sm" b) both=$(field "$pair_sm" both)]"
    done
    sub_note=${note# }
  }
  pe_bufw() {
    local note="" st m
    for m in own ts conflict; do
      local afr_smoke_extra=(--gl-bufw $m) lab=pair-bufw-$m
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=both  # (40.10: the default, all)
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      st=$(pair_stats "$lab")
      case $m in
        own|ts)
          [ "$(field "$st" both_bufw_bind)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS both_bufw_bind=$(field "$st" both_bufw_bind)"
          [ "$(field "$pair_sm" bufw_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock bufw_both=$(field "$pair_sm" bufw_both)"
          [ "$(field "$st" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict)"
          if [ $m = ts ]; then
            [ "$(field "$st" ts_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS ts_both=$(field "$st" ts_both) (PMR-1: timestamps only, both cards)"
            [ "$(field "$pair_sm" ts_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock ts_both=$(field "$pair_sm" ts_both)"
          fi ;;
        conflict)
          [ "$(field "$st" conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict), expected >= $((afr_frames - 1))"
          [ "$(field "$st" cb_conflict)" = "$(field "$st" conflict)" ] || bad "$lab: cb_conflict=$(field "$st" cb_conflict)"
          [ "$(field "$st" cf_hvdst)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_hvdst=$(field "$st" cf_hvdst) (the readback)"
          [ "$(field "$st" cf_query)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_query=$(field "$st" cf_query) (the occlusion query)"
          [ "$(field "$pair_sm" bufw_conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock bufw_conflict=$(field "$pair_sm" bufw_conflict)"
          [ "$(field "$pair_sm" bufw_both)" = 0 ] || bad "$lab: mock bufw_both=$(field "$pair_sm" bufw_both)" ;;
      esac
      note="$note $m:[both_bufw=$(field "$st" both_bufw_bind) ts_both=$(field "$st" ts_both) conflict=$(field "$st" conflict) cf_query=$(field "$st" cf_query) cf_hvdst=$(field "$st" cf_hvdst)]"
    done
    # ruling 81c: a buffer-writing command buffer whose only side effect is a readback into host-visible memory: both cards under
    # WDB_PAIR_CONFLICT=both (the default), the owner (a counted conflict) under owner; M1R-11: a dispatch storing into host-visible
    # storage is a side effect: owner only under both settings
    local cm
    for m in readback hvstore; do
      for cm in both owner; do
        local afr_smoke_extra=(--gl-bufw $m) lab=pair-bufw-$m-$cm
        pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=$cm
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
        pair_init_is "$lab" on ok; pair_mock_ok "$lab"
        case " $pair_init " in *" conflict=$cm "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=$cm" ;; esac
        st=$(pair_stats "$lab")
        [ "$(field "$st" conflict_mode)" = "$cm" ] || bad "$lab: PAIR_STATS conflict_mode=$(field "$st" conflict_mode)"
        if [ $m = readback ] && [ $cm = both ]; then
          [ "$(field "$st" both_cf_hvdst)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS both_cf_hvdst=$(field "$st" both_cf_hvdst), expected >= $((afr_frames - 1))"
          [ "$(field "$pair_sm" cf_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock cf_both=$(field "$pair_sm" cf_both)"
          [ "$(field "$st" cf_hvdst)" = 0 ] || bad "$lab: PAIR_STATS cf_hvdst=$(field "$st" cf_hvdst) (no owner-only readback conflict expected)"
        elif [ $m = readback ]; then
          [ "$(field "$st" cf_hvdst)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_hvdst=$(field "$st" cf_hvdst)"
          [ "$(field "$st" both_cf_hvdst)" = 0 ] || bad "$lab: PAIR_STATS both_cf_hvdst=$(field "$st" both_cf_hvdst) under owner"
          [ "$(field "$pair_sm" bufw_conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock bufw_conflict=$(field "$pair_sm" bufw_conflict)"
        else
          [ "$(field "$st" cf_hvstore)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_hvstore=$(field "$st" cf_hvstore)"
          [ "$(field "$pair_sm" hvstore_cbs)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock hvstore_cbs=$(field "$pair_sm" hvstore_cbs)"
          [ "$(field "$pair_sm" bufw_conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock bufw_conflict=$(field "$pair_sm" bufw_conflict) (the store ran on both cards?)"
        fi
        note="$note $m/$cm:[both_cf_hvdst=$(field "$st" both_cf_hvdst) cf_hvdst=$(field "$st" cf_hvdst) cf_hvstore=$(field "$st" cf_hvstore) mock cf_both=$(field "$pair_sm" cf_both) conflict=$(field "$pair_sm" bufw_conflict)]"
      done
    done
    sub_note=${note# }
  }
  # 40.10 (G1 of M1B-REVIEW): WDB_PAIR_CONFLICT=all, the default when the pattern gives frames to both cards: every conflict on both
  # cards (query + readback; hvstore), except one with events (owner only, cf_event_kept); pattern b's default stays both
  pe_conflict_all() {
    local note="" lab st m
    for m in conflict hvstore; do
      local afr_smoke_extra=(--gl-bufw $m); lab=pair-cfall-$m
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      case " $pair_init " in *" conflict=all "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=all (the default for ab)" ;; esac
      st=$(pair_stats "$lab")
      [ "$(field "$st" conflict_mode)" = all ] || bad "$lab: PAIR_STATS conflict_mode=$(field "$st" conflict_mode)"
      [ "$(field "$st" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict): a conflict on one card under all"
      [ "$(field "$st" both_cf_all)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS both_cf_all=$(field "$st" both_cf_all)"
      [ "$(field "$pair_sm" cf_all_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock cf_all_both=$(field "$pair_sm" cf_all_both)"
      [ "$(field "$pair_sm" bufw_conflict)" = 0 ] || bad "$lab: mock bufw_conflict=$(field "$pair_sm" bufw_conflict)"
      if [ $m = conflict ]; then
        for k in cfb_query cfb_hvdst; do [ "$(field "$st" $k)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS $k=$(field "$st" $k)"; done
      else
        [ "$(field "$st" cfb_hvstore)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cfb_hvstore=$(field "$st" cfb_hvstore)"
      fi
      note="$note $m:[both_cf_all=$(field "$st" both_cf_all) cfb_query=$(field "$st" cfb_query) cfb_hvdst=$(field "$st" cfb_hvdst) cfb_hvstore=$(field "$st" cfb_hvstore) mock cf_all_both=$(field "$pair_sm" cf_all_both)]"
    done
    # the conflict with events: owner only under all, counted apart; the mock fails event_both if it ran on both
    local afr_smoke_extra=(--gl-bufw conflict --gl-events on); lab=pair-cfall-events
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    st=$(pair_stats "$lab")
    [ "$(field "$st" cf_event_kept)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_event_kept=$(field "$st" cf_event_kept)"
    [ "$(field "$st" cf_event)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_event=$(field "$st" cf_event)"
    [ "$(field "$pair_sm" event_both)" = 0 ] || bad "$lab: mock event_both=$(field "$pair_sm" event_both)"
    note="$note events:[cf_event_kept=$(field "$st" cf_event_kept) conflict=$(field "$st" conflict) both_loading_event=$(field "$st" both_loading_event)]"
    # the control: the layer under owner while the mock expects all: cf_single on every frame
    local afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfall-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=owner WDBPAIR_CONFLICT=all
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL cf_single ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail (cf_single)"
    note="$note control(owner vs all): cf_single=$(grep -c '^WDBPAIR_FAIL cf_single ' "$logs/$lab/stderr.txt")"
    # pattern b: the default stays both
    local afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfall-b
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=b
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" conflict=both "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=both (the default for b)" ;; esac
    note="$note b:[conflict=$(field "$(pair_stats "$lab")" conflict)]"
    # a bad value: one PAIR_KNOB line, the pattern's default
    local afr_smoke_extra=(); lab=pair-cfall-knob
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=sometimes
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_grep "$lab" "PAIR_KNOB WDB_PAIR_CONFLICT='sometimes'" | grep -q . || bad "$lab: no PAIR_KNOB line"
    pair_init_is "$lab" on ok
    case " $pair_init " in *" conflict=all "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=all after a bad value" ;; esac
    sub_note=${note# }
  }
  pe_stats() {
    local f n st l
    # the periodic line: once a second (afr_gpuload ab of 40.2 runs for seconds on lavapipe)
    f=$(for l in $(pair_logs pair-gpuload-ab); do grep -l 'PAIR_STATS .*frames=[1-9]' "$l" || true; done | tail -1)
    [ -n "$f" ] || { bad "40.9: no layer log of pair-gpuload-ab with frames (run 40.2 first)"; return 0; }
    n=$(grep -c 'PAIR_STATS .*why=periodic' "$f" || true)
    local secs; secs=$(grep -ohE 'dur_ms=[0-9]+' "$logs/pair-gpuload-ab/stdout.txt" | grep -oE '[0-9]+' | sort -n | tail -1)
    if [ "${secs:-0}" -ge 2500 ]; then [ "$n" -ge 1 ] || bad "40.9: no PAIR_STATS why=periodic in a ${secs} ms run"; fi
    [ "$n" -le $(( ${secs:-0} / 1000 + 2 )) ] || bad "40.9: $n periodic lines in ${secs} ms (more than once a second)"
    st=$(pair_stats pair-gpuload-ab)
    for k in us_classify us_hooks us_twin us_split us_present us_total us_drv_submit hooks_f twin_cmds_f clock clock_ns reads_f us_measure iv_frames; do
      [ -n "$(field "$st" $k)" ] || bad "40.9: PAIR_STATS lacks $k"
    done
    [ "$(field "$st" clock)" != off ] || bad "40.9: clock=off by default"
    [ "$(field "$st" us_total)" != 0.00 ] && [ "$(field "$st" iv_frames)" = "$(field "$st" frames)" ] || bad "40.9: the destroy line's run-long timing: us_total=$(field "$st" us_total) iv_frames=$(field "$st" iv_frames) frames=$(field "$st" frames)"
    # WDB_PAIR_TIMING=0: no clock reads
    pair_run pair-notiming afr_gpuload WDB_AFR_PATTERN=ab WDB_PAIR_TIMING=0
    assert_smoke pair-notiming "$logs/pair-notiming/stdout.txt" "$afr_rc" afr_gpuload
    pair_mock_ok pair-notiming
    l=$(pair_stats pair-notiming)
    [ "$(field "$l" clock)" = off ] || bad "pair-notiming: clock=$(field "$l" clock)"
    [ "$(field "$l" us_total)" = 0.00 ] || bad "pair-notiming: us_total=$(field "$l" us_total)"
    sub_note="periodic=$n in ${secs:-?} ms; gpuload ab per frame: us_total=$(field "$st" us_total) (classify $(field "$st" us_classify), hooks $(field "$st" us_hooks), twin $(field "$st" us_twin), split $(field "$st" us_split), present $(field "$st" us_present)) us_drv_submit=$(field "$st" us_drv_submit) clock=$(field "$st" clock) clock_ns=$(field "$st" clock_ns) us_measure=$(field "$st" us_measure)"
  }
  # 40.11 (round 3, ruling 89d): WDB_PAIR_CONFLICT=owner_big / owner_small. afr_gamelike --gl-bufw conflict: the frame's command buffer
  # holds one dispatch, draws and a timestamp pair, so it is small by default (30 dispatches with timestamps) and big with
  # WDB_PAIR_BIG_DISPATCHES=1. The mock counts dispatches / draws itself and checks the placement each mode implies (cf_single /
  # side_both); the control: the layer under owner_big while the mock expects owner_small
  pe_conflict_sized() {
    local note="" lab st m want big env
    for m in owner_big owner_small; do
      for big in 0 1; do
        lab=pair-cfsz-$m-$big; env=(); [ $big = 1 ] && env=(WDB_PAIR_BIG_DISPATCHES=1)
        local afr_smoke_extra=(--gl-bufw conflict)
        pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=$m "${env[@]}"
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
        pair_init_is "$lab" on ok; pair_mock_ok "$lab"
        want="big=d30w0t1"; [ $big = 1 ] && want="big=d1w0t1"
        case " $pair_init " in *" conflict=$m $want "*) ;; *) bad "$lab: PAIR_INIT lacks 'conflict=$m $want'" ;; esac
        st=$(pair_stats "$lab")
        [ "$(field "$st" conflict_mode)" = $m ] || bad "$lab: PAIR_STATS conflict_mode=$(field "$st" conflict_mode)"
        # owner_big: big -> owner, small -> both; owner_small: the inverse
        local on_owner=0; { [ $m = owner_big ] && [ $big = 1 ]; } || { [ $m = owner_small ] && [ $big = 0 ]; } && on_owner=1
        local sz=small; [ $big = 1 ] && sz=big
        if [ $on_owner = 1 ]; then
          [ "$(field "$st" cf_${sz}_owner)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_${sz}_owner=$(field "$st" cf_${sz}_owner)"
          [ "$(field "$st" cf_${sz}_both)" = 0 ] || bad "$lab: PAIR_STATS cf_${sz}_both=$(field "$st" cf_${sz}_both)"
          [ "$(field "$st" conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict): not on the owner"
          [ "$(field "$pair_sm" cf_sized_owner)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock cf_sized_owner=$(field "$pair_sm" cf_sized_owner)"
        else
          [ "$(field "$st" cf_${sz}_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_${sz}_both=$(field "$st" cf_${sz}_both)"
          [ "$(field "$st" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict): a conflict on one card"
          [ "$(field "$pair_sm" cf_sized_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock cf_sized_both=$(field "$pair_sm" cf_sized_both)"
        fi
        note="$note $m/$sz:[owner=$(field "$st" cf_${sz}_owner) both=$(field "$st" cf_${sz}_both) mock=$(field "$pair_sm" cf_sized_owner)/$(field "$pair_sm" cf_sized_both)]"
      done
    done
    # draws counted (WDB_PAIR_BIG_DRAWS installs the draw counters): big by draws alone (dispatches unused, no timestamp needed)
    local afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfsz-draws
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=owner_big WDB_PAIR_BIG_DISPATCHES=0 WDB_PAIR_BIG_DRAWS=1 WDB_PAIR_BIG_TS=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" conflict=owner_big big=d0w1t0 "*) ;; *) bad "$lab: PAIR_INIT lacks 'conflict=owner_big big=d0w1t0'" ;; esac
    st=$(pair_stats "$lab")
    [ "$(field "$st" cf_big_owner)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS cf_big_owner=$(field "$st" cf_big_owner): the draws did not make it big"
    note="$note draws:[cf_big_owner=$(field "$st" cf_big_owner)]"
    # the control: the layer under owner_big (the small conflict on both cards), the mock expecting owner_small (on the owner): side_both
    local afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfsz-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=owner_big WDBPAIR_CONFLICT=owner_small
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL side_both ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail (side_both)"
    note="$note control(owner_big vs owner_small): side_both=$(grep -c '^WDBPAIR_FAIL side_both ' "$logs/$lab/stderr.txt")"
    # all is unchanged by the size knobs
    local afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfsz-all
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_BIG_DISPATCHES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" conflict=all big=- "*) ;; *) bad "$lab: PAIR_INIT lacks 'conflict=all big=-'" ;; esac
    [ "$(field "$(pair_stats "$lab")" conflict)" = 0 ] || bad "$lab: a conflict on one card under all"
    sub_note=${note# }
  }
  # 40.12 (round 5, ruling 93b): acceleration structures. afr_accel (WDB_SMOKE_ACCEL=1, the layer showing ray tracing: WDB_PAIR_RT=1):
  # each frame one command buffer with no pipeline updates a top-level structure in place and clones it. Before round 5 the layer placed
  # such a list on the frame's owner with a twin that cannot carry it. The mock's own model (accel_single) requires every such list on
  # both cards after Loading, under every conflict setting; the layer counts it (PAIR_ACCEL cb_accel / accel_both / accel_moved). The
  # control: WDB_TEST_PAIR_NO_ACCEL_RULE=1 (the mock reports accel_single). Without WDB_PAIR_RT the layer hides ray tracing: the scene skips.
  pe_accel() {
    local note="" lab m q ac
    for m in all owner_big owner both; do
      for q in 0 1; do
        lab=pair-accel-$m-q$q
        local afr_smoke_extra=()
        pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=$q WDB_PAIR_CONFLICT=$m
        if grep -q '^SMOKE scenario=afr_accel result=skip' "$logs/$lab/stdout.txt"; then
          bad "$lab: afr_accel skipped: $(grep -h '^SMOKE scenario=afr_accel' "$logs/$lab/stdout.txt" | cut -c1-200)"; continue
        fi
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
        pair_init_is "$lab" on ok; pair_mock_ok "$lab"
        case " $pair_init " in *" rt=shown"*) ;; *) bad "$lab: PAIR_INIT lacks rt=shown" ;; esac
        case "$pair_init" in *VK_KHR_acceleration_structure*) bad "$lab: PAIR_INIT hidden= still lists VK_KHR_acceleration_structure" ;; esac
        # round 6 (F2): with ray tracing shown the conflict setting is all whatever was asked (the rule itself per setting: the unit tests)
        case " $pair_init " in *" conflict=all "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=all (round 6: ray tracing shown)" ;; esac
        [ "$(field "$pair_sm" accel_single)" = 0 ] || bad "$lab: mock accel_single=$(field "$pair_sm" accel_single)"
        [ "$(field "$pair_sm" accel_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock accel_both=$(field "$pair_sm" accel_both)"
        [ "$(field "$pair_sm" accel_loading)" -ge 1 ] 2>/dev/null || bad "$lab: mock accel_loading=$(field "$pair_sm" accel_loading) (the setup builds)"
        ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
        [ -n "$ac" ] || { bad "$lab: no PAIR_ACCEL why=destroy line"; continue; }
        [ "$(field "$ac" rt)" = shown ] || bad "$lab: PAIR_ACCEL rt=$(field "$ac" rt)"
        [ "$(field "$ac" cb_accel)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL cb_accel=$(field "$ac" cb_accel)"
        [ "$(field "$ac" accel_both)" = "$(field "$ac" cb_accel)" ] || bad "$lab: PAIR_ACCEL accel_both=$(field "$ac" accel_both) of cb_accel=$(field "$ac" cb_accel)"
        [ "$(field "$ac" accel_moved)" = "$(field "$ac" cb_accel)" ] || bad "$lab: PAIR_ACCEL accel_moved=$(field "$ac" accel_moved): the rule did not move the pipeline-less lists"
        [ "$(field "$ac" as_update)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_update=$(field "$ac" as_update)"
        [ "$(field "$ac" as_copy)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_copy=$(field "$ac" as_copy)"
        [ "$(field "$ac" as_build)" -ge 2 ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_build=$(field "$ac" as_build) (the setup's two builds)"
        if [ $q = 1 ]; then
          [ "$(field "$ac" accel_side)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL accel_side=$(field "$ac" accel_side) (the query in the list)"
          [ "$(field "$ac" as_props)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_props=$(field "$ac" as_props)"
        fi
        note="$note $m/q$q:[cb_accel=$(field "$ac" cb_accel) moved=$(field "$ac" accel_moved) mock_both=$(field "$pair_sm" accel_both)]"
      done
    done
    # the control: the rule off; the mock must see the lists on one card
    lab=pair-accel-ctrl
    local afr_smoke_extra=()
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_TEST_PAIR_NO_ACCEL_RULE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL accel_single ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail (accel_single)"
    note="$note control:[accel_single=$(grep -c '^WDBPAIR_FAIL accel_single ' "$logs/$lab/stderr.txt")]"
    # ray tracing hidden (the default): the scene finds no acceleration structures and skips; PAIR_INIT rt=hidden
    lab=pair-accel-hidden
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_SMOKE_ACCEL=1
    grep -q '^SMOKE scenario=afr_accel result=skip' "$logs/$lab/stdout.txt" || bad "$lab: afr_accel did not skip with ray tracing hidden"
    pair_init_is "$lab" on ok
    case " $pair_init " in *" rt=hidden"*) ;; *) bad "$lab: PAIR_INIT lacks rt=hidden" ;; esac
    case "$pair_init" in *VK_KHR_acceleration_structure*) ;; *) bad "$lab: PAIR_INIT hidden= lacks VK_KHR_acceleration_structure" ;; esac
    sub_note=${note# }
  }
  # 40.13 (round 5, task 2): a one-card pattern (b) under WDB_PAIR_ONECARD=solo (the default): after Loading every command buffer on card B
  # alone, no twin batch and no both-card batch (the mock: solo=1, solo_both=0, wrong_card on any card-A batch); the control
  # WDB_PAIR_ONECARD=twins keeps rounds 1-4's placement (twins on card A, buffer writers on both). afr_gamelike's uploads and buffer writes
  # and afr_accel's structure lists.
  pe_onecard() {
    local note="" lab st ac
    lab=pair-solo-gl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=b
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" onecard=solo "*) ;; *) bad "$lab: PAIR_INIT lacks onecard=solo" ;; esac
    [ "$(field "$pair_sm" solo)" = 1 ] || bad "$lab: mock solo=$(field "$pair_sm" solo)"
    [ "$(field "$pair_sm" solo_both)" = 0 ] || bad "$lab: mock solo_both=$(field "$pair_sm" solo_both)"
    [ "$(field "$pair_sm" solo_owner)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock solo_owner=$(field "$pair_sm" solo_owner)"
    [ "$(field "$pair_sm" twin_batches)" = 0 ] || bad "$lab: mock twin_batches=$(field "$pair_sm" twin_batches) under solo"
    st=$(pair_stats "$lab")
    [ "$(field "$st" twins)" = 0 ] || bad "$lab: PAIR_STATS twins=$(field "$st" twins) under solo"
    [ "$(field "$st" twin_cmds_rec)" = 0 ] || bad "$lab: PAIR_STATS twin_cmds_rec=$(field "$st" twin_cmds_rec): twins recorded under solo"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" cb_solo)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL cb_solo=$(field "$ac" cb_solo)"
    note="solo:[sent_a=$(field "$st" sent_a) sent_b=$(field "$st" sent_b) sent_both=$(field "$st" sent_both) cb_solo=$(field "$ac" cb_solo) mock_a=$(field "$pair_sm" a) mock_both=$(field "$pair_sm" both)]"
    # the control: twins and both-card buffer writers on card A as before
    lab=pair-solo-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=b WDB_PAIR_ONECARD=twins
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" onecard=twins "*) ;; *) bad "$lab: PAIR_INIT lacks onecard=twins" ;; esac
    [ "$(field "$pair_sm" solo)" = 0 ] || bad "$lab: mock solo=$(field "$pair_sm" solo)"
    [ "$(field "$pair_sm" twin_batches)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock twin_batches=$(field "$pair_sm" twin_batches) under twins"
    st=$(pair_stats "$lab")
    note="$note twins:[sent_a=$(field "$st" sent_a) sent_b=$(field "$st" sent_b) sent_both=$(field "$st" sent_both) mock_twin=$(field "$pair_sm" twin_batches)]"
    # the layer solo, the mock expecting twins (WDB_PAIR_ONECARD is read by both: the mock's own override is the pattern): the control of the mock
    # is the run above; acceleration structures under solo: on card B alone (the other card never traces)
    lab=pair-solo-accel
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=b WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    [ "$(field "$pair_sm" accel_solo)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock accel_solo=$(field "$pair_sm" accel_solo)"
    [ "$(field "$pair_sm" accel_single)" = 0 ] || bad "$lab: mock accel_single=$(field "$pair_sm" accel_single)"
    note="$note accel:[mock_accel_solo=$(field "$pair_sm" accel_solo)]"
    sub_note=$note
  }
  # 40.14 (round 6, M5-REVIEW F1): after a fatal stop the batches go to the card that has everything (pattern b: card B), never to a card
  # that lacks the frames' inputs. afr_accel under pattern b (solo: card A builds nothing after Loading) with WDB_TEST_PAIR_THROW_AT (a
  # layer exception in the submit path: the stop's own call goes through the route). The mock's per-card structure model (as_stale):
  # card A would update the top-level structure from a version it never built. The control WDB_TEST_PAIR_OFF_TO_A=1 sends card A, as
  # before round 6. Pattern ab keeps card A (40.3's pair-throw).
  pe_offroute() {
    local note="" lab l tsub=8 ac
    lab=pair-offroute-b
    local afr_smoke_extra=()
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=b WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_TEST_PAIR_THROW_AT=$tsub
    if grep -q '^SMOKE scenario=afr_accel result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: afr_accel skipped"; return 0; fi
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/$lab/stdout.txt" || bad "$lab: the program did not fail after PAIR_FATAL"
    pair_init_is "$lab" on ok
    case " $pair_init " in *" offroute=b"*) ;; *) bad "$lab: PAIR_INIT lacks offroute=b" ;; esac
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = exception ] && [ "$(field "$l" route)" = b ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-200)' (expected reason=exception route=b)"
    pair_mock_ok "$lab"
    [ "$(field "$pair_sm" as_stale)" = 0 ] || bad "$lab: mock as_stale=$(field "$pair_sm" as_stale)"
    [ "$(field "$pair_sm" as_reads)" -ge 1 ] 2>/dev/null || bad "$lab: mock as_reads=$(field "$pair_sm" as_reads) (the update reads the structure)"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" off_b)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_ACCEL off_b=$(field "$ac" off_b): the stop's call did not go to card B"
    note="b:[route=$(field "$l" route) off_b=$(field "$ac" off_b) mock_b=$(field "$pair_sm" b) mock_a=$(field "$pair_sm" a) as_reads=$(field "$pair_sm" as_reads) as_stale=$(field "$pair_sm" as_stale)]"
    # the control: card A as before round 6: it reads a structure it never built
    lab=pair-offroute-ctrl
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=b WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_TEST_PAIR_THROW_AT=$tsub WDB_TEST_PAIR_OFF_TO_A=1
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL as_stale ' "$logs/$lab/stderr.txt")" -ge 1 ] 2>/dev/null || bad "$lab: the control did not fail (as_stale)"
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" route)" = a ] || bad "$lab: PAIR_FATAL route=$(field "$l" route), expected a (the control)"
    note="$note control:[as_stale=$(grep -c '^WDBPAIR_FAIL as_stale ' "$logs/$lab/stderr.txt") route=$(field "$l" route)]"
    # a driver-side loss under b: card B is refused from then on; the route is none (waits, signals and fence only, tagged A)
    lab=pair-offroute-lost
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=b WDBPAIR_FALLBACK_AT=10
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/$lab/stdout.txt" || bad "$lab: the program did not fail after the fallback"
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = fallback ] && [ "$(field "$l" route)" = none ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-200)' (expected reason=fallback route=none)"
    pair_mock_ok "$lab"
    [ "$(field "$pair_sm" b_after_fallback)" = 0 ] || bad "$lab: mock b_after_fallback=$(field "$pair_sm" b_after_fallback)"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    note="$note lost:[route=$(field "$l" route) off_dropped=$(field "$ac" off_dropped) b_after_fallback=$(field "$pair_sm" b_after_fallback)]"
    # pattern ab: card A, as before (it ran every buffer writer and structure list)
    lab=pair-offroute-ab
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_TEST_PAIR_THROW_AT=$tsub WDBPAIR_ALL_A_FROM_SUBMIT=$tsub
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" route)" = a ] || bad "$lab: PAIR_FATAL route=$(field "$l" route), expected a"
    pair_mock_ok "$lab"
    [ "$(field "$pair_sm" as_stale)" = 0 ] || bad "$lab: mock as_stale=$(field "$pair_sm" as_stale)"
    note="$note ab:[route=$(field "$l" route) as_stale=$(field "$pair_sm" as_stale)]"
    sub_note=$note
  }
  # 40.15 (round 6, M5-REVIEW F2): with ray tracing shown (WDB_PAIR_RT=1) no buffer-writing list runs on one card outside solo: the conflict
  # setting is all whatever was asked (owner_big with a big conflict was the gate's case: 2 of 4,291 owner-only in drybrt1), a PAIR_KNOB line
  # says so; a conflict with an event stops pair mode (rt_bufw_event). The mock (rt=1) fails rt_bufw_single on any one-card buffer writer.
  # The control WDB_TEST_PAIR_NO_RT_RULE=1 keeps owner_big's size rule.
  pe_rt_rule() {
    local note="" lab m st ac l n f
    for m in owner_big owner both owner_small; do
      lab=pair-rtrule-$m
      local afr_smoke_extra=(--gl-bufw conflict)
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_PAIR_CONFLICT=$m WDB_PAIR_BIG_DISPATCHES=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      case " $pair_init " in *" conflict=all big=- "*) ;; *) bad "$lab: PAIR_INIT lacks 'conflict=all big=-' (ray tracing shown)" ;; esac
      pair_grep "$lab" "PAIR_KNOB dev=D[0-9]* WDB_PAIR_CONFLICT=$m is refused with ray tracing shown" | grep -q . || bad "$lab: no PAIR_KNOB line for $m"
      [ "$(field "$pair_sm" rt)" = 1 ] && [ "$(field "$pair_sm" rt_bufw_single)" = 0 ] || bad "$lab: mock rt=$(field "$pair_sm" rt) rt_bufw_single=$(field "$pair_sm" rt_bufw_single)"
      [ "$(field "$pair_sm" rt_bufw_both)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock rt_bufw_both=$(field "$pair_sm" rt_bufw_both)"
      st=$(pair_stats "$lab")
      [ "$(field "$st" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict): a conflict on one card"
      note="$note $m:[rt_bufw_both=$(field "$pair_sm" rt_bufw_both) cf_big_owner=$(field "$st" cf_big_owner)]"
    done
    # the control: the rule off, owner_big's big conflict on the owner: the mock (expecting the rule) fails
    lab=pair-rtrule-ctrl
    local afr_smoke_extra=(--gl-bufw conflict)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_PAIR_CONFLICT=owner_big WDB_PAIR_BIG_DISPATCHES=1 WDB_TEST_PAIR_NO_RT_RULE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL rt_bufw_single ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail (rt_bufw_single)"
    note="$note control:[rt_bufw_single=$(grep -c '^WDBPAIR_FAIL rt_bufw_single ' "$logs/$lab/stderr.txt")]"
    # an event conflict: pair mode stops (rt_bufw_event); every mock failure, if any, is in the stopping call (it runs on card A)
    lab=pair-rtrule-event
    local afr_smoke_extra=(--gl-bufw conflict --gl-events on)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_RT=1
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/$lab/stdout.txt" || bad "$lab: the program did not fail after PAIR_FATAL"
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = rt_bufw_event ] && [ "$(field "$l" route)" = a ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-200)' (expected reason=rt_bufw_event route=a)"
    n=$(field "$l" submit)
    pair_mock_ok "$lab" 1
    f=$(grep '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -vc " submit=$n " || true)
    [ "${f:-0}" = 0 ] || { grep '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v " submit=$n " | head -3 | cut -c1-200; bad "$lab: $f mock failures outside the stopping call (submit $n)"; }
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" rt_off)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_ACCEL rt_off=$(field "$ac" rt_off)"
    note="$note event:[reason=$(field "$l" reason) submit=$n rt_off=$(field "$ac" rt_off) fails_in_stop_call=$(grep -c '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt")]"
    # solo (pattern b): unchanged (the owner alone), conflict=both kept
    lab=pair-rtrule-solo
    local afr_smoke_extra=(--gl-bufw conflict)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=b WDB_PAIR_RT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" conflict=both "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=both (solo)" ;; esac
    sub_note=${note# }
  }
  # 40.16 (round 6, M5-REVIEW F4 / F9): a list that writes a structure, its build scratch or a serialization into host-visible memory (the
  # pair driver's shared class) never runs on both cards: pair mode stops (accel_shared). afr_accel WDB_SMOKE_ACCEL_HV=clone|scratch|serial
  # from frame 2 (pattern ab: card A's frame). The mock's own memory model fails accel_shared on such a list in a both-card batch. The
  # control WDB_TEST_PAIR_NO_ACCEL_HV_RULE=1.
  pe_accel_hv() {
    local note="" lab m l ac
    for m in clone scratch serial; do
      lab=pair-ashv-$m
      local afr_smoke_extra=()
      pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_HV=$m WDB_SMOKE_ACCEL_HV_FROM=2 WDBPAIR_ALL_A_FROM=2
      if grep -q '^SMOKE scenario=afr_accel result=skip' "$logs/$lab/stdout.txt"; then
        note="$note $m:[skipped: $(grep -h '^SMOKE scenario=afr_accel' "$logs/$lab/stdout.txt" | grep -oE 'reason=.*' | cut -c1-80)]"
        [ $m = serial ] || bad "$lab: afr_accel skipped"
        continue
      fi
      [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/$lab/stdout.txt" || bad "$lab: the program did not fail after PAIR_FATAL"
      l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
      [ "$(field "$l" reason)" = accel_shared ] && [ "$(field "$l" frame)" = 2 ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-200)' (expected reason=accel_shared frame=2)"
      pair_mock_ok "$lab"
      [ "$(field "$pair_sm" accel_shared)" = 0 ] || bad "$lab: mock accel_shared=$(field "$pair_sm" accel_shared)"
      ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
      [ "$(field "$ac" as_hv_off)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_hv_off=$(field "$ac" as_hv_off)"
      [ $m = serial ] && { [ "$(field "$ac" as_ser_hv)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_ser_hv=$(field "$ac" as_ser_hv)"; }
      [ "$(field "$ac" as_addr_unknown)" = 0 ] || bad "$lab: PAIR_ACCEL as_addr_unknown=$(field "$ac" as_addr_unknown) (every address is the scene's)"
      note="$note $m:[reason=$(field "$l" reason) frame=$(field "$l" frame) as_hv=$(field "$ac" as_hv) as_ser_hv=$(field "$ac" as_ser_hv)]"
    done
    # the control: the rule off: both cards build into one host-visible object
    lab=pair-ashv-ctrl
    local afr_smoke_extra=()
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_HV=clone WDB_SMOKE_ACCEL_HV_FROM=2 WDB_TEST_PAIR_NO_ACCEL_HV_RULE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL accel_shared ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: the control did not fail (accel_shared)"
    note="$note control:[accel_shared=$(grep -c '^WDBPAIR_FAIL accel_shared ' "$logs/$lab/stderr.txt")]"
    # the device-local scene (40.12's) is untouched: no as_hv
    lab=pair-ashv-none
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_mock_ok "$lab"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" as_hv)" = 0 ] && [ "$(field "$ac" as_addr_unknown)" = 0 ] || bad "$lab: PAIR_ACCEL as_hv=$(field "$ac" as_hv) as_addr_unknown=$(field "$ac" as_addr_unknown)"
    sub_note=${note# }
  }
  # 40.17 (round 6, M5-REVIEW F3): WDB_PAIR_DIAG_ASCMP: each card writes the compacted size of the structures the program queried into slots
  # only it writes; a later present compares them (PAIR_ASCMP). On the mock both "cards" are lavapipe: equal. The control WDBPAIR_ASQ_SKEW=1
  # (the mock adds 4096 to what a card-B batch wrote): PAIR_ASDIFF lines and differ > 0. Also PAIR_ACCEL's compaction counters.
  pe_ascmp() {
    local note="" lab a ac
    lab=pair-ascmp
    local afr_smoke_extra=()
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=1 WDB_PAIR_DIAG_ASCMP=1 WDBPAIR_LAYER_DIAG=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_init_is "$lab" on ok; pair_mock_ok "$lab" 0 1
    a=$(pair_grep "$lab" 'PAIR_ASCMP .*why=destroy' | tail -1)
    [ -n "$a" ] || { bad "$lab: no PAIR_ASCMP why=destroy line"; return 0; }
    [ "$(field "$a" compared)" -ge 3 ] 2>/dev/null || bad "$lab: PAIR_ASCMP compared=$(field "$a" compared)"
    [ "$(field "$a" differ)" = 0 ] && [ "$(field "$a" equal)" = "$(field "$a" compared)" ] || bad "$lab: PAIR_ASCMP '$(printf '%s' "$a" | cut -c1-200)'"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" as_props_compact)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_props_compact=$(field "$ac" as_props_compact)"
    [ "$(field "$ac" as_props_compact_both)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: PAIR_ACCEL as_props_compact_both=$(field "$ac" as_props_compact_both)"
    note="equal:[runs=$(field "$a" runs) compared=$(field "$a" compared) equal=$(field "$a" equal) differ=$(field "$a" differ) as_props_compact_both=$(field "$ac" as_props_compact_both)]"
    lab=pair-ascmp-skew
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=ab WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=1 WDB_PAIR_DIAG_ASCMP=1 WDBPAIR_LAYER_DIAG=1 WDBPAIR_ASQ_SKEW=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_mock_ok "$lab" 0 1
    a=$(pair_grep "$lab" 'PAIR_ASCMP .*why=destroy' | tail -1)
    [ "$(field "$a" differ)" -ge 1 ] 2>/dev/null && [ "$(field "$a" max_b_gt_a)" = 4096 ] || bad "$lab: the control did not differ: '$(printf '%s' "$a" | cut -c1-200)'"
    pair_grep "$lab" 'PAIR_ASDIFF ' | grep -q . || bad "$lab: no PAIR_ASDIFF line"
    note="$note skew:[differ=$(field "$a" differ) max_b_gt_a=$(field "$a" max_b_gt_a) asdiff_lines=$(pair_grep "$lab" 'PAIR_ASDIFF ' | wc -l | tr -d ' ')]"
    # solo and DRY: nothing is run
    lab=pair-ascmp-solo
    pair_run "$lab" afr_accel WDB_AFR_PATTERN=b WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=1 WDB_PAIR_DIAG_ASCMP=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel
    pair_mock_ok "$lab"
    a=$(pair_grep "$lab" 'PAIR_ASCMP .*why=destroy' | tail -1)
    [ "$(field "$a" runs)" = 0 ] || bad "$lab: PAIR_ASCMP runs=$(field "$a" runs) under solo"
    sub_note=$note
  }
  # 40.18 (round 7, stage 0 of SUBLIST-DESIGN.md: the per-command class model, no driver change). Every run with the class model on
  # (WDB_PAIR_SEGMODEL=1) and the mock's own per-command model (WDBPAIR_SEG=1: the layer hands it each command's class through the test entry
  # vkCmdPairTestClassWDB; the mock reflects every pipeline itself, ray-tracing ones included, and fails seg_bufw_owner / seg_side_both /
  # seg_accel_owner / seg_trace_unbuilt / seg_unclassed). afr_split (BOTH and OWNER commands inside one list; with the query; with the
  # structures, the ray-query dispatch and the trace), afr_gamelike, afr_vkd3d and afr_accel clean; the class changes a frame as the scene
  # makes them; the control WDB_TEST_PAIR_SEG_WRONGCLASS=1 (every class inverted) fails every check; WDB_PAIR_DIAG_SEGTIME=1 refused outside
  # DRY, and in DRY its PAIR_SEGTIME total per frame against WDB_PAIR_DIAG_GPUTIME's (see 6 below); the model's cost (PAIR_STATS us_hooks with
  # and without it); PM-2's WDB_PAIR_XWAIT=1 (only adds card-B waits; the mock's ordering model clean).
  seg_sm() { grep -h '^WDBPAIR_SEG_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  seg_line() { pair_grep "$1" 'PAIR_SEGMODEL .*why=destroy' | tail -1; }
  # seg_clean <label>: the mock's class checks ran (commands classed) and found nothing; the layer's own counters agree
  seg_clean() {
    local lab=$1 k
    seg_s=$(seg_sm "$lab"); seg_m=$(seg_line "$lab")
    [ -n "$seg_s" ] || { bad "$lab: no WDBPAIR_SEG_SUMMARY (the mock's class checks did not run)"; return 0; }
    for k in seg_bufw_owner seg_side_both seg_accel_owner seg_trace_unbuilt seg_unclassed; do [ "$(field "$seg_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$seg_s" $k)"; done
    [ "$(field "$seg_s" cmds)" -gt 0 ] 2>/dev/null || bad "$lab: the mock saw no classed command (cmds=$(field "$seg_s" cmds))"
    [ -n "$seg_m" ] || { bad "$lab: no PAIR_SEGMODEL why=destroy line"; return 0; }
    [ "$(field "$seg_m" side_both)" = 0 ] && [ "$(field "$seg_m" bufw_owner)" = 0 ] || bad "$lab: PAIR_SEGMODEL side_both=$(field "$seg_m" side_both) bufw_owner=$(field "$seg_m" bufw_owner)"
    case " $pair_init " in *" segmodel=on+test "*) ;; *) bad "$lab: PAIR_INIT lacks segmodel=on+test (the mock's test entry not found)" ;; esac
  }
  # seg_near <value> <want> : value within [0.85 want, want + 0.01] (frame 0 is Loading: not counted)
  seg_near() { awk -v v="$1" -v w="$2" 'BEGIN { exit !(v + 0 >= 0.85 * w && v + 0 <= w + 0.01) }'; }
  # 40.19 (round 16, M16-PICTURE.md; remade in round 18c). WDB_PAIR_CF_OTHER=twin places a SELECTED event-free conflict list (one that
  # WDB_PAIR_CONFLICT=all runs whole on both cards) on its frame's owner only, with its twin (uploads, barriers) on the other card. The layer
  # stays at conflict=all; the mock is told the expected placement through WDBPAIR_CONFLICT owner_small / owner_big and its own size rule
  # (WDB_PAIR_BIG_DISPATCHES default 30, WDB_PAIR_BIG_TS default 1: big = timestamps and >= 30 dispatches), which the layer ignores under all.
  # Rounds 17 / 18 ran the round-16 version on afr_gamelike --gl-bufw conflict, whose list carries the OCCLUSION query: a block class
  # (kPcQuery in kCfBlock, pair_cfother.h), so the layer left it whole (left_block_f=0.967) and the bench failed on its own premise. Now:
  #   scenes  block: --gl-bufw conflict (queries on: the occlusion query in the list)                               -> the block rule
  #           small: --gl-bufw conflict --gl-queries ts (timestamps, no occlusion query; 1 dispatch)                 -> treatable, small
  #           game:  small + --gl-bufw-n 32 --gl-bufw-pipes 4 (32 buffer-writing dispatches of 4 pipelines, a barrier each; plus the
  #                  scene's draws, the ring copy into a device-local buffer, the upload every 4 frames, the timestamp pair and the
  #                  self-check copy into host-visible memory): the game's big list as far as the scene goes; selected by the game's
  #                  launch settings _MIN=30 _TS=ts
  #   pair-cfo-block   twin on the block scene                     -> left on both (left_block_f), mock all: clean
  #   pair-cfo-twin    twin on small, mock owner_small             -> treated, owner only + twin
  #   pair-cfo-game    twin MIN=30 TS=ts on game, mock owner_big   -> treated, owner only + twin, with timestamps
  #   pair-cfo-max1    twin MAX=1 on small, mock BIG_DISPATCHES=1 -> left (size)
  #   pair-cfo-min33   twin MIN=33 TS=ts on game, mock owner_big BIG_DISPATCHES=33 -> left (size: 32 < 33)
  #   pair-cfo-nots    twin TS=nots on small, mock all             -> left (ts)
  #   controls (the mock must FAIL): pair-cfo-ctrl (small, no knob, mock owner_small: cf_single / side_both), pair-cfo-ctrl-game (game,
  #   no knob, mock owner_big), pair-cfo-ctrl-all (game, the knob, mock all: the treated list on one card is cf_single),
  #   pair-cfo-notwin (game, the knob, WDB_TEST_PAIR_NO_TWIN=1, mock owner_big: twin_missing).
  # twinhv is NOT expressible here: the mock's twin model leaves out copies into host-visible memory, so twin_mismatch fires by design.
  # Round 18d (REVIEW-BENCH4019 B1 / B2): the game's configuration and the controls of the "nothing but the twin" checks:
  #   pair-cfo-game-split       game, the knob MIN=30 TS=ts, on top of the game's launch words (the two-card "abs" form: WDB_PAIR_SHADOW=1
  #                             WDB_PAIR_CONFLICT=all WDB_PAIR_SPLIT_WAIT=other; CP77L_LAYER_EXTRA WDB_PAIR_SPLIT=1 WDB_PAIR_SHOW_DEFAULTS=0
  #                             WDB_PAIR_QP_TS=1), the spec-6 mock in its split mode (WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1, as 41.15) told owner_big
  #                             -> treated, owner only + twin, never split (mz_split=0, no owner on any batch), PAIR_SUBLIST qp_* 0
  #   pair-cfo-game-split-ctrl  the same without the knob, the mock's default (all) -> the list split on both cards, as without the knob
  #   pair-cfo-game-split2      game + --gl-bufw-split on (a second, small readback conflict first in the frame's batch) -> the big list
  #                             treated, the small one left by size (left_size_f) and SPLIT by the driver, side by side in one batch
  #   controls (B2; the mock's own test knobs change only its checks' view of the treated list's batches, see pair_icd.cpp):
  #   pair-cfo-twinfull (WDBPAIR_TEST_TWIN_FULL=1: the twin checked as carrying the list) must fail twin_render and nothing else;
  #   pair-cfo-ownerother (WDBPAIR_TEST_OWNER_OTHER=1: the list checked as on the other card) must fail wrong_card (twin_missing allowed).
  cfo_split=(WDB_PAIR_SHADOW=1 WDB_PAIR_CONFLICT=all WDB_PAIR_SPLIT_WAIT=other WDB_PAIR_SPLIT=1 WDB_PAIR_SHOW_DEFAULTS=0 WDB_PAIR_QP_TS=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1)
  cfo_knob=(WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MIN=30 WDB_PAIR_CF_OTHER_TS=ts)
  cfo_small=(--gl-bufw conflict --gl-queries ts)
  cfo_game=(--gl-bufw conflict --gl-queries ts --gl-bufw-n 32 --gl-bufw-pipes 4)
  # (round 18d, REVIEW-BENCH4019 B4: the probe process's frames=0/1 line is left out; the logs are PID-named, so `ls` order is not time order)
  cfo_line() { pair_grep "$1" 'PAIR_CFOTHER .*why=destroy' | grep -v ' frames=[01] ' | tail -1; }
  # cfo_treated <label> [left key]: the knob placed the list on its owner in (nearly) every frame with its twin; the mock agrees. With a
  # left key (round 18d, split2: a second, small conflict left by size), that left_* is about 1 a frame instead of 0
  cfo_treated() {
    local lab=$1 lk=${2:-} cf st k
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_twin_ok "$lab" $((afr_frames - 1))
    cf=$(cfo_line "$lab"); st=$(pair_stats "$lab")
    [ -n "$cf" ] || { bad "$lab: no PAIR_CFOTHER why=destroy line"; return 0; }
    awk -v t="$(field "$cf" treated_f)" 'BEGIN{exit !(t >= 0.9)}' || bad "$lab: PAIR_CFOTHER treated_f=$(field "$cf" treated_f)"
    awk -v t="$(field "$cf" twin_sent_f)" -v r="$(field "$cf" treated_f)" 'BEGIN{exit !(t == r)}' || bad "$lab: PAIR_CFOTHER twin_sent_f=$(field "$cf" twin_sent_f) of treated_f=$(field "$cf" treated_f)"
    awk -v t="$(field "$cf" ts_f)" -v r="$(field "$cf" treated_f)" 'BEGIN{exit !(t == r)}' || bad "$lab: PAIR_CFOTHER ts_f=$(field "$cf" ts_f): the treated list has no timestamps"
    awk -v a="$(field "$cf" owner_a_f)" -v b="$(field "$cf" owner_b_f)" 'BEGIN{exit !(a >= 0.4 && b >= 0.4)}' || bad "$lab: PAIR_CFOTHER owner_a_f=$(field "$cf" owner_a_f) owner_b_f=$(field "$cf" owner_b_f): not both cards' frames"
    for k in left_size_f left_ts_f left_block_f left_twinbad_f; do
      if [ "$k" = "$lk" ]; then awk -v t="$(field "$cf" $k)" 'BEGIN{exit !(t >= 0.9)}' || bad "$lab: PAIR_CFOTHER $k=$(field "$cf" $k), expected about 1 a frame"
      else [ "$(field "$cf" $k)" = 0.000 ] || bad "$lab: PAIR_CFOTHER $k=$(field "$cf" $k)"; fi
    done
    for k in mz_hv_other mz_block mz_both mz_split mz_off; do [ "$(field "$cf" $k)" = 0 ] || bad "$lab: PAIR_CFOTHER $k=$(field "$cf" $k)"; done
    [ "$(field "$st" conflict)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict): not on the owner"
    [ "$(field "$pair_sm" cf_sized_owner)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock cf_sized_owner=$(field "$pair_sm" cf_sized_owner)"
    # (with a left key the second, small conflict is on both cards by design: the mock counts it in cf_sized_both, its caller checks it)
    [ -n "$lk" ] || [ "$(field "$pair_sm" cf_sized_both)" = 0 ] || bad "$lab: mock cf_sized_both=$(field "$pair_sm" cf_sized_both)"
    cfo_note="treated_f=$(field "$cf" treated_f) cand_f=$(field "$cf" cand_f)${lk:+ $lk=$(field "$cf" $lk)} twin_sent_f=$(field "$cf" twin_sent_f) ts_f=$(field "$cf" ts_f) a/b=$(field "$cf" owner_a_f)/$(field "$cf" owner_b_f) conflict=$(field "$st" conflict) mock_owner=$(field "$pair_sm" cf_sized_owner) twin_ok=$(field "$pair_sm" twin_ok)/$(field "$pair_sm" twin_batches) twin_ops=$(field "$pair_sm" twin_ops)"
  }
  # cfo_left <label> <reason key>: the list stayed whole on both cards for that reason; the mock (told so) is clean
  cfo_left() {
    local lab=$1 key=$2 cf k
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    cf=$(cfo_line "$lab")
    [ -n "$cf" ] || { bad "$lab: no PAIR_CFOTHER why=destroy line"; return 0; }
    [ "$(field "$cf" treated_f)" = 0.000 ] || bad "$lab: PAIR_CFOTHER treated_f=$(field "$cf" treated_f)"
    awk -v t="$(field "$cf" "$key")" 'BEGIN{exit !(t >= 0.9)}' || bad "$lab: PAIR_CFOTHER $key=$(field "$cf" "$key")"
    for k in mz_hv_other mz_block mz_both mz_split mz_off; do [ "$(field "$cf" $k)" = 0 ] || bad "$lab: PAIR_CFOTHER $k=$(field "$cf" $k)"; done
    [ "$(field "$(pair_stats "$lab")" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$(pair_stats "$lab")" conflict): a conflict on one card"
    cfo_note="$key=$(field "$cf" "$key")"
  }
  # cfo_ctrl <label> <fail regex>: the mock must fail with one of these checks, and with no other
  cfo_ctrl() {
    local lab=$1 re=$2 n other
    pair_mock_ok "$lab" 1
    n=$(grep -c "^WDBPAIR_FAIL \($re\) " "$logs/$lab/stderr.txt" || true)
    [ "${n:-0}" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail ($n WDBPAIR_FAIL $re, expected >= $((afr_frames - 1)))"
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v "^WDBPAIR_FAIL \($re\) " | head -1 || true)
    [ -z "$other" ] || bad "$lab: a failure other than $re: $(printf '%s' "$other" | cut -c1-200)"
    cfo_note="fails=$n"
  }
  pe_cf_other() {
    local note="" lab cf cfo_note
    local afr_smoke_extra
    # the block rule (the round-16 scene): the occlusion query keeps the list on both cards; the mock's default (all) agrees
    afr_smoke_extra=(--gl-bufw conflict); lab=pair-cfo-block
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_left "$lab" left_block_f; note="$note block:[$cfo_note]"
    # treated: the small list (1 dispatch, timestamps) against owner_small
    afr_smoke_extra=("${cfo_small[@]}"); lab=pair-cfo-twin
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDBPAIR_CONFLICT=owner_small
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_treated "$lab"; note="$note twin:[$cfo_note]"
    # treated: the game-like list with the game's selection against owner_big
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-game
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MIN=30 WDB_PAIR_CF_OTHER_TS=ts WDBPAIR_CONFLICT=owner_big
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw=conflict .*dispatches=32 pipes=4' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not report 32 dispatches of 4 pipelines"
    cfo_treated "$lab"
    case " $(pair_grep "$lab" 'PAIR_CFOTHER .*why=init' | tail -1) " in *" min=30 ts=ts count=1 "*) ;; *) bad "$lab: PAIR_CFOTHER why=init lacks 'min=30 ts=ts count=1'" ;; esac
    note="$note game:[$cfo_note]"
    # left by the selection
    afr_smoke_extra=("${cfo_small[@]}"); lab=pair-cfo-max1
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MAX=1 WDBPAIR_CONFLICT=owner_small WDB_PAIR_BIG_DISPATCHES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_left "$lab" left_size_f; note="$note max1:[$cfo_note]"
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-min33
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MIN=33 WDB_PAIR_CF_OTHER_TS=ts WDBPAIR_CONFLICT=owner_big WDB_PAIR_BIG_DISPATCHES=33
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_left "$lab" left_size_f; note="$note min33:[$cfo_note]"
    afr_smoke_extra=("${cfo_small[@]}"); lab=pair-cfo-nots
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_TS=nots
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_left "$lab" left_ts_f; note="$note nots:[$cfo_note]"
    # negative controls: the mock must fail when the placement is wrong
    afr_smoke_extra=("${cfo_small[@]}"); lab=pair-cfo-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDBPAIR_CONFLICT=owner_small
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_ctrl "$lab" 'cf_single\|side_both'; note="$note ctrl:[$cfo_note]"
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-ctrl-game
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDBPAIR_CONFLICT=owner_big
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_ctrl "$lab" 'cf_single\|side_both'; note="$note ctrl_game:[$cfo_note]"
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-ctrl-all
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MIN=30 WDB_PAIR_CF_OTHER_TS=ts
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_ctrl "$lab" 'cf_single'; note="$note ctrl_all:[$cfo_note]"
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-notwin
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_CF_OTHER=twin WDB_PAIR_CF_OTHER_MIN=30 WDB_PAIR_CF_OTHER_TS=ts WDBPAIR_CONFLICT=owner_big WDB_TEST_PAIR_NO_TWIN=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    cfo_ctrl "$lab" 'twin_missing'; note="$note notwin:[$cfo_note]"
    # round 18d (B1): the game's configuration (split, QP_TS, the abs words) on the spec-6 mock in its split mode
    local sl k n o
    afr_smoke_extra=("${cfo_game[@]}"); lab=pair-cfo-game-split
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "${cfo_knob[@]}" WDBPAIR_CONFLICT=owner_big
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw=conflict .*dispatches=32 pipes=4' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not report 32 dispatches of 4 pipelines"
    cfo_treated "$lab"
    pinit_has "$lab" shadow=on conflict=all split_wait=other spec=6 split=on qp_ts=1 show_defaults=0
    case " $(pair_grep "$lab" 'PAIR_CFOTHER .*why=init' | tail -1) " in *" mode=twin max=0 min=30 ts=ts count=1 "*) ;; *) bad "$lab: PAIR_CFOTHER why=init lacks 'mode=twin max=0 min=30 ts=ts count=1'" ;; esac
    sl_clean "$lab"
    for k in qp_mix qp_stop qp_xq; do [ "$(field "$sl_l" $k)" = 0 ] || bad "$lab: PAIR_SUBLIST $k=$(field "$sl_l" $k)"; done
    # the treated list is the frame's only both-card candidate: nothing in a frame is sent split, no owner on a one-card batch
    for k in split_batches split_onecard; do [ "$(field "$sl_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_s" $k) (an owner sent with the treated list)"; done
    pair_sync_ok "$lab"
    note="$note game_split:[$cfo_note split_f=$(field "$sl_l" split_f) qp_mix/stop/xq=$(field "$sl_l" qp_mix)/$(field "$sl_l" qp_stop)/$(field "$sl_l" qp_xq) mock_split_batches=$(field "$sl_s" split_batches) onecard=$(field "$sl_s" split_onecard) missed=$(field "$sl_s" split_missed) cls_calls=$(field "$sl_s" cls_calls)]"
    # its control: no knob, the mock's default (all): the same list split on both cards, one owner a frame
    lab=pair-cfo-game-split-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"; pinit_has "$lab" split=on qp_ts=1
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f), expected the list split about once a frame"
    [ "$(field "$sl_s" split_batches)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: mock split_batches=$(field "$sl_s" split_batches)"
    [ "$(field "$(pair_stats "$lab")" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$(pair_stats "$lab")" conflict): a conflict on one card without the knob"
    [ "$(field "$pair_sm" twin_batches)" = 0 ] || bad "$lab: mock twin_batches=$(field "$pair_sm" twin_batches) without the knob"
    note="$note game_split_ctrl:[split_f=$(field "$sl_l" split_f) mock_split_batches=$(field "$sl_s" split_batches) both=$(field "$pair_sm" both) twins=$(field "$pair_sm" twin_batches)]"
    # (item 2) a second, small conflict in the same batch: left by size and split, the big one treated
    afr_smoke_extra=("${cfo_game[@]}" --gl-bufw-split on); lab=pair-cfo-game-split2
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "${cfo_knob[@]}" WDBPAIR_CONFLICT=owner_big
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw_split=on' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not make the second list"
    cfo_treated "$lab" left_size_f
    sl_clean "$lab"
    for k in qp_mix qp_stop qp_xq; do [ "$(field "$sl_l" $k)" = 0 ] || bad "$lab: PAIR_SUBLIST $k=$(field "$sl_l" $k)"; done
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f), expected the small list split about once a frame"
    [ "$(field "$sl_s" split_batches)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: mock split_batches=$(field "$sl_s" split_batches)"
    [ "$(field "$sl_s" split_onecard)" = 0 ] || bad "$lab: mock split_onecard=$(field "$sl_s" split_onecard) (an owner on a one-card batch)"
    [ "$(field "$pair_sm" cf_both)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: mock cf_both=$(field "$pair_sm" cf_both) (the small conflict not on both cards)"
    # the mock's own size rule (owner_big): every small conflict on both cards (cf_sized_both), every big one on its owner (cf_sized_owner, checked
    # in cfo_treated): one of each a frame
    [ "$(field "$pair_sm" cf_sized_both)" -ge $((afr_frames - 1)) ] 2>/dev/null && [ "$(field "$pair_sm" cf_sized_both)" -le "$afr_frames" ] 2>/dev/null || bad "$lab: mock cf_sized_both=$(field "$pair_sm" cf_sized_both), expected one small conflict a frame"
    pair_sync_ok "$lab"
    note="$note game_split2:[$cfo_note split_f=$(field "$sl_l" split_f) mock_split_batches=$(field "$sl_s" split_batches) split_cbs=$(field "$sl_s" split_cbs) cf_both=$(field "$pair_sm" cf_both) cf_sized_both=$(field "$pair_sm" cf_sized_both) onecard=$(field "$sl_s" split_onecard)]"
    # (B2) the controls of "nothing of the list but its twin on the other card", in the game's configuration
    for k in twinfull ownerother; do
      lab=pair-cfo-$k; afr_smoke_extra=("${cfo_game[@]}")
      if [ "$k" = twinfull ]; then o=WDBPAIR_TEST_TWIN_FULL=1; else o=WDBPAIR_TEST_OWNER_OTHER=1; fi
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "${cfo_knob[@]}" WDBPAIR_CONFLICT=owner_big "$o"
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_mock_ok "$lab" 1
      sl=$(grep -h '^WDBPAIR_TEST_SUMMARY ' "$logs/$lab/stderr.txt" | tail -1 || true)
      [ "$(field "$sl" injected)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock WDBPAIR_TEST_SUMMARY '$sl' (the control changed fewer than $((afr_frames - 1)) batches)"
      if [ "$k" = twinfull ]; then
        cfo_ctrl "$lab" 'twin_render'
        [ "$(grep -c '^WDBPAIR_FAIL twin_mismatch ' "$logs/$lab/stderr.txt" || true)" = 0 ] || bad "$lab: twin_mismatch fired (the view did not carry the list's own twin-class operations)"
      else
        n=$(grep -c '^WDBPAIR_FAIL wrong_card ' "$logs/$lab/stderr.txt" || true)
        [ "${n:-0}" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail wrong_card ($n, expected >= $((afr_frames - 1)))"
        o=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL \(wrong_card\|twin_missing\) ' | head -1 || true)
        [ -z "$o" ] || bad "$lab: a failure other than wrong_card / twin_missing: $(printf '%s' "$o" | cut -c1-200)"
        cfo_note="wrong_card=$n twin_missing=$(grep -c '^WDBPAIR_FAIL twin_missing ' "$logs/$lab/stderr.txt" || true)"
      fi
      note="$note $k:[$cfo_note injected=$(field "$sl" injected)]"
    done
    sub_note=${note# }
  }
  # 40.20 (round 19, M19-PIPE-OWNER.md): WDB_PAIR_PIPE_OWNER / _KEEP (named buffer-writing pipelines handed OWNER at creation) and the
  # naming diagnostics, in the game's split configuration (cfo_split: the abs words + WDB_PAIR_SPLIT=1 WDB_PAIR_QP_TS=1 on the spec-6 mock
  # in its split mode). Scene: the game-like list of 40.19 (32 buffer-writing dispatches cycling through 4 pipelines, timestamps) with
  # --gl-bufw-variants on (each pipeline its own hash: a specialization entry the shader does not use). The mock computes the same hash
  # (pair_pipeown.h) from WDB_PAIR_PIPE_OWNER / _KEEP and lets exactly the named writers be OWNER; anything else OWNER that may write a
  # buffer is still seg_bufw_owner. skip_work = OWNER-class work commands of split lists in owner batches (what the other card skips).
  #   pair-po-ctrl     no knob                                 -> the list split once a frame, the baseline counts
  #   pair-po-name     WDB_PAIR_DIAG_PIPES=1                   -> 4 PAIR_PIPEHASH lines, PAIR_PIPESET big=4 (the value for the knob); the
  #                                                               batches and counts as the control (a diagnostic only)
  #   pair-po-one      OWNER = one of the four                 -> forced=1; mock po_skips = skip_work - control's, 8 dispatches a split
  #                                                               batch; PAIR_SUBLIST owner_work_f up / both_work_f down by move_disp_f
  #   pair-po-unknown  OWNER = a hash no pipeline has          -> matched=0 unused=1, every count as the control
  #   pair-po-keep     OWNER = the four, KEEP = one            -> forced=3 kept=1, 24 skipped dispatches a split batch
  #   pair-po-badmock  OWNER = one; the mock told another hash (WDBPAIR_PIPE_OWNER): the negative control -> seg_bufw_owner and nothing else
  #   pair-po-nosplit  OWNER = one without WDB_PAIR_SPLIT       -> refused (PAIR_KNOB), no PAIR_PIPEOWN
  #   pair-po-cfo      OWNER = one with WDB_PAIR_CF_OTHER=twin   -> refused (PAIR_KNOB), CF_OTHER as in 40.19
  #   pair-po-bad      OWNER = a malformed value               -> refused (PAIR_KNOB)
  #   pair-po-dry      DRY=1 with OWNER = one, WDB_PAIR_DIAG_SPV=1: card B executes nothing; forced=1 move_disp_f about 8; 4 .spv files
  # Round 19b (REVIEW-L19 L19-2 / L19-1), scene + --gl-bufw-split on|dispatch (bw_pipes[0] also bound in a second, small list):
  #   pair-po-xname    split on, DIAG_PIPES                    -> PAIR_PIPESET cross=1:<p0>, big=3 without p0, flip=0:-
  #   pair-po-cross    split on, OWNER = p0                    -> cross_pipes=1:<p0>, cross_lists_f / cross_work_f about 1, po_skips 9 x split batches
  #   pair-po-flipname split dispatch (the small list has no OWNER work: whole, reason 6), DIAG_PIPES -> flip=1:<p0>, cross=1:<p0>, big=3
  #   pair-po-flip     split dispatch, OWNER = p0              -> the knob splits that list (reason 6 drops), cross_pipes=1:<p0>, po_skips 9 x
  po_line() { pair_grep "$1" "$2 .*why=destroy" | grep -v ' frames=[01] ' | tail -1; }
  po_sm() { grep -h '^WDBPAIR_PIPEOWN_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  po_near() { awk -v a="$1" -v b="$2" -v t="${3:-0.15}" 'BEGIN { d = a - b; if (d < 0) d = -d; exit !(d <= t) }'; }
  pe_pipe_owner() {
    local note="" lab l s p0 h hs k n o base_skip base_ow base_bw base_sb sl_c
    local afr_smoke_extra=("${cfo_game[@]}" --gl-bufw-variants on)
    # the control
    lab=pair-po-ctrl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw_variants=on' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not make the pipeline variants"
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    s=$(po_sm "$lab"); base_skip=$(field "$s" skip_work); base_ow=$(field "$sl_l" owner_work_f); base_bw=$(field "$sl_l" both_work_f); base_sb=$(field "$sl_s" split_batches)
    [ "$(field "$s" po)" = 0 ] || bad "$lab: mock po=$(field "$s" po)"
    if pair_grep "$lab" 'PAIR_PIPEOWN \|PAIR_PIPEHASH \|PAIR_PIPESET \|PAIR_PIPEUSE \|PAIR_SPV \|pipe_owner_active=' | grep -q .; then bad "$lab: a round-19 line with every round-19 knob unset"; fi
    note="ctrl:[split_f=$(field "$sl_l" split_f) owner_work_f=$base_ow both_work_f=$base_bw split_batches=$base_sb skip_work=$base_skip]"
    # naming
    lab=pair-po-name
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_DIAG_PIPES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    n=$(pair_grep "$lab" 'PAIR_PIPEHASH .*kind=compute' | grep -c 'bind=s0.b0:ssbo:w' || true)
    [ "${n:-0}" = 4 ] || bad "$lab: $n PAIR_PIPEHASH lines of a compute pipeline writing s0.b0 (expected 4)"
    l=$(po_line "$lab" PAIR_PIPESET)
    hs=$(field "$l" big); hs=${hs#*:}
    [ "$(field "$l" big | cut -d: -f1)" = 4 ] || bad "$lab: PAIR_PIPESET big=$(field "$l" big) (expected the 4 pipelines)"
    [ "$(field "$l" cross | cut -d: -f1)" = 0 ] || bad "$lab: PAIR_PIPESET cross=$(field "$l" cross)"
    h=${hs%%+*}
    [ ${#h} = 16 ] || { bad "$lab: no hash in PAIR_PIPESET big=$(field "$l" big)"; sub_note="$note"; return 0; }
    [ "$(field "$(po_sm "$lab")" skip_work)" = "$base_skip" ] || bad "$lab: mock skip_work=$(field "$(po_sm "$lab")" skip_work), control $base_skip"
    [ "$(field "$sl_l" owner_work_f)" = "$base_ow" ] || bad "$lab: PAIR_SUBLIST owner_work_f=$(field "$sl_l" owner_work_f), control $base_ow"
    pair_grep "$lab" 'PAIR_PIPEUSE ' | grep -q "hash=$h " || bad "$lab: no PAIR_PIPEUSE line for $h"
    note="$note name:[hashes=$n big=$(field "$l" big | cut -c1-60)]"
    # one named pipeline
    lab=pair-po-one
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=$h"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pair_grep "$lab" 'PAIR_INIT .*pipe_owner=1 pipe_keep=0 pipe_owner_active=1' | grep -q . || bad "$lab: no round-19 PAIR_INIT line with pipe_owner=1 active=1"
    l=$(po_line "$lab" PAIR_PIPEOWN); s=$(po_sm "$lab")
    [ "$(field "$l" forced)" = 1 ] && [ "$(field "$l" matched)" = 1 ] && [ "$(field "$l" unused)" = 0:- ] || bad "$lab: PAIR_PIPEOWN '$(printf '%s' "$l" | cut -c1-200)'"
    [ "$(field "$l" cross_pipes)" = 0:- ] || bad "$lab: PAIR_PIPEOWN cross_pipes=$(field "$l" cross_pipes)"
    [ "$(field "$s" po_skips)" = $(( $(field "$s" skip_work) - base_skip )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips) skip_work=$(field "$s" skip_work) control $base_skip"
    [ "$(field "$s" po_skips)" = $(( 8 * $(field "$sl_s" split_batches) )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips), expected 8 x split_batches $(field "$sl_s" split_batches)"
    po_near "$(field "$sl_l" owner_work_f)" "$(awk -v a="$base_ow" -v m="$(field "$l" move_disp_f)" 'BEGIN{print a + m}')" || bad "$lab: PAIR_SUBLIST owner_work_f=$(field "$sl_l" owner_work_f), control $base_ow + move_disp_f $(field "$l" move_disp_f)"
    po_near "$(field "$sl_l" both_work_f)" "$(awk -v a="$base_bw" -v m="$(field "$l" move_disp_f)" 'BEGIN{print a - m}')" || bad "$lab: PAIR_SUBLIST both_work_f=$(field "$sl_l" both_work_f), control $base_bw - move_disp_f $(field "$l" move_disp_f)"
    po_near "$(field "$l" skip_disp_f)" "$(field "$l" move_disp_f)" || bad "$lab: skip_disp_f=$(field "$l" skip_disp_f) move_disp_f=$(field "$l" move_disp_f) (every list with the pipeline split on both cards)"
    sl_ge "$(field "$l" move_disp_f)" 7 || bad "$lab: PAIR_PIPEOWN move_disp_f=$(field "$l" move_disp_f), expected about 8"
    note="$note one:[forced=$(field "$l" forced) move_disp_f=$(field "$l" move_disp_f) skip_disp_f=$(field "$l" skip_disp_f) owner_work_f=$(field "$sl_l" owner_work_f) both_work_f=$(field "$sl_l" both_work_f) po_skips=$(field "$s" po_skips) skip_work=$(field "$s" skip_work)]"
    # an unknown hash changes nothing
    lab=pair-po-unknown
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_PIPE_OWNER=0123456789abcdef
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    l=$(po_line "$lab" PAIR_PIPEOWN); s=$(po_sm "$lab")
    [ "$(field "$l" matched)" = 0 ] && [ "$(field "$l" forced)" = 0 ] && [ "$(field "$l" unused)" = 1:0123456789abcdef ] || bad "$lab: PAIR_PIPEOWN '$(printf '%s' "$l" | cut -c1-200)'"
    [ "$(field "$s" skip_work)" = "$base_skip" ] && [ "$(field "$s" po_skips)" = 0 ] || bad "$lab: mock skip_work=$(field "$s" skip_work) po_skips=$(field "$s" po_skips), control $base_skip"
    [ "$(field "$sl_l" owner_work_f)" = "$base_ow" ] && [ "$(field "$sl_l" both_work_f)" = "$base_bw" ] || bad "$lab: PAIR_SUBLIST owner/both_work_f=$(field "$sl_l" owner_work_f)/$(field "$sl_l" both_work_f), control $base_ow/$base_bw"
    note="$note unknown:[unused=$(field "$l" unused) skip_work=$(field "$s" skip_work)]"
    # the keep-list form: the four named, one kept
    k=$(printf '%s' "$hs" | cut -d+ -f3)
    lab=pair-po-keep
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=$hs" "WDB_PAIR_PIPE_KEEP=$k"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    l=$(po_line "$lab" PAIR_PIPEOWN); s=$(po_sm "$lab")
    [ "$(field "$l" forced)" = 3 ] && [ "$(field "$l" kept)" = 1 ] && [ "$(field "$l" matched)" = 4 ] || bad "$lab: PAIR_PIPEOWN '$(printf '%s' "$l" | cut -c1-200)'"
    [ "$(field "$s" po_skips)" = $(( 24 * $(field "$sl_s" split_batches) )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips), expected 24 x split_batches $(field "$sl_s" split_batches)"
    [ "$(field "$s" po_skips)" = $(( $(field "$s" skip_work) - base_skip )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips) skip_work=$(field "$s" skip_work) control $base_skip"
    note="$note keep:[forced=$(field "$l" forced) kept=$(field "$l" kept) move_disp_f=$(field "$l" move_disp_f) po_skips=$(field "$s" po_skips)]"
    # the negative control: the mock believes another hash than the layer names -> the layer's OWNER writer is seg_bufw_owner
    lab=pair-po-badmock
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=$h" WDBPAIR_PIPE_OWNER=0123456789abcdef
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL seg_bufw_owner ' "$logs/$lab/stderr.txt" || true)
    [ "${n:-0}" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: the control did not fail seg_bufw_owner ($n)"
    o=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL seg_bufw_owner ' | head -1 || true)
    [ -z "$o" ] || bad "$lab: a failure other than seg_bufw_owner: $(printf '%s' "$o" | cut -c1-200)"
    note="$note badmock:[seg_bufw_owner=$n]"
    # refusals
    lab=pair-po-nosplit
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "WDB_PAIR_PIPE_OWNER=$h"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_PIPE_OWNER=.* is not used: it needs WDB_PAIR_SPLIT=1' | grep -q . || bad "$lab: not refused without the split"
    if pair_grep "$lab" 'PAIR_PIPEOWN ' | grep -q .; then bad "$lab: PAIR_PIPEOWN although refused"; fi
    lab=pair-po-cfo
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "${cfo_knob[@]}" WDBPAIR_CONFLICT=owner_big "WDB_PAIR_PIPE_OWNER=$h"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_PIPE_OWNER=.* is not used: WDB_PAIR_CF_OTHER is set too' | grep -q . || bad "$lab: not refused with WDB_PAIR_CF_OTHER"
    if pair_grep "$lab" 'PAIR_PIPEOWN ' | grep -q .; then bad "$lab: PAIR_PIPEOWN although refused"; fi
    lab=pair-po-bad
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=${h}0"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*is not used: malformed: WDB_PAIR_PIPE_OWNER .*is not a hash' | grep -q . || bad "$lab: a malformed value not refused"
    [ "$(field "$(po_sm "$lab")" skip_work)" = "$base_skip" ] || bad "$lab: mock skip_work=$(field "$(po_sm "$lab")" skip_work), control $base_skip"
    note="$note refusals:[nosplit cfo bad]"
    # DRY: counted with card B idle; the SPIR-V dump
    lab=pair-po-dry
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 "WDB_PAIR_PIPE_OWNER=$h" WDB_PAIR_DIAG_SPV=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    for o in b both present_b; do [ "$(field "$pair_sm" $o)" = 0 ] || bad "$lab: mock $o=$(field "$pair_sm" $o): card B got work in DRY"; done
    l=$(po_line "$lab" PAIR_PIPEOWN)
    [ "$(field "$l" forced)" = 1 ] || bad "$lab: PAIR_PIPEOWN forced=$(field "$l" forced) in DRY"
    sl_ge "$(field "$l" move_disp_f)" 7 || bad "$lab: PAIR_PIPEOWN move_disp_f=$(field "$l" move_disp_f) in DRY, expected about 8"
    l=$(po_line "$lab" PAIR_SPV)
    n=$(ls "$logs/$lab/spv/" 2>/dev/null | grep -c '^[0-9a-f]\{16\}\.comp\.spv$' || true)
    [ "$(field "$l" files)" = 4 ] && [ "${n:-0}" = 4 ] || bad "$lab: PAIR_SPV files=$(field "$l" files), $n files in spv/ (expected 4)"
    # the named pipeline's file is there, starts with the SPIR-V magic, and all four hold the same SPIR-V (one shader, four specialisations)
    [ "$(od -An -tx1 -N4 "$logs/$lab/spv/$h.comp.spv" 2>/dev/null | tr -d ' \n')" = 03022307 ] || bad "$lab: spv/$h.comp.spv missing or not SPIR-V"
    for o in "$logs/$lab"/spv/*.comp.spv; do cmp -s "$o" "$logs/$lab/spv/$h.comp.spv" || bad "$lab: $o differs from spv/$h.comp.spv"; done
    note="$note dry:[move_disp_f=$(field "$(po_line "$lab" PAIR_PIPEOWN)" move_disp_f) spv files=$n bytes=$(field "$l" bytes)]"
    # Round 19b (REVIEW-L19 L19-2): the scope-leak kill line with a non-zero value. --gl-bufw-split on binds bw_pipes[0] in a second, small
    # split list beside the big one: naming puts its hash in cross= (not big=); the knob naming it shows cross_pipes=1:<it>, and the other
    # card skips its 8 big-list dispatches and the small list's one (9 a split batch).
    local afr_smoke_extra=("${cfo_game[@]}" --gl-bufw-variants on --gl-bufw-split on)
    lab=pair-po-xname
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_DIAG_PIPES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw_split=on' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not make the second list"
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    l=$(po_line "$lab" PAIR_PIPESET)
    p0=$(field "$l" cross); p0=${p0#1:}
    [ "$(field "$l" cross)" = "1:$p0" ] && [ ${#p0} = 16 ] || { bad "$lab: PAIR_PIPESET cross=$(field "$l" cross) (expected 1:<bw_pipes[0]>)"; sub_note="$note"; return 0; }
    [ "$(field "$l" big | cut -d: -f1)" = 3 ] || bad "$lab: PAIR_PIPESET big=$(field "$l" big) (expected the 3 other pipelines)"
    case "$(field "$l" big)" in *"$p0"*) bad "$lab: the cross hash $p0 is in big=$(field "$l" big)" ;; esac
    [ "$(field "$l" flip)" = 0:- ] || bad "$lab: PAIR_PIPESET flip=$(field "$l" flip) (the small list is split without the knob)"
    note="$note xname:[big=$(field "$l" big | cut -d: -f1) cross=$(field "$l" cross) flip=$(field "$l" flip)]"
    lab=pair-po-cross
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=$p0"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    l=$(po_line "$lab" PAIR_PIPEOWN); s=$(po_sm "$lab")
    [ "$(field "$l" forced)" = 1 ] && [ "$(field "$l" unused)" = 0:- ] || bad "$lab: PAIR_PIPEOWN '$(printf '%s' "$l" | cut -c1-200)'"
    [ "$(field "$l" cross_pipes)" = "1:$p0" ] || bad "$lab: PAIR_PIPEOWN cross_pipes=$(field "$l" cross_pipes), expected 1:$p0"
    po_near "$(field "$l" cross_lists_f)" 1 || bad "$lab: PAIR_PIPEOWN cross_lists_f=$(field "$l" cross_lists_f), expected about 1"
    po_near "$(field "$l" cross_work_f)" 1 || bad "$lab: PAIR_PIPEOWN cross_work_f=$(field "$l" cross_work_f), expected about 1"
    [ "$(field "$s" po_skips)" = $(( 9 * $(field "$sl_s" split_batches) )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips), expected 9 x split_batches $(field "$sl_s" split_batches) (8 big + 1 small)"
    note="$note cross:[forced=$(field "$l" forced) cross_pipes=$(field "$l" cross_pipes) cross_lists_f=$(field "$l" cross_lists_f) cross_work_f=$(field "$l" cross_work_f) skip_disp_f=$(field "$l" skip_disp_f) po_skips=$(field "$s" po_skips) split_batches=$(field "$sl_s" split_batches)]"
    # Round 19b (L19-1): --gl-bufw-split dispatch: the same small list without its copy has no OWNER work, so the driver leaves it whole
    # (reason 6). Naming must still keep its pipeline out of big= (flip=1, cross=1; round 19 listed it in big=4); the knob naming it splits
    # that list (reason 6 drops by about 1 a frame) and the kill line shows it.
    local afr_smoke_extra=("${cfo_game[@]}" --gl-bufw-variants on --gl-bufw-split dispatch)
    local r6a r6b
    lab=pair-po-flipname
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_DIAG_PIPES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    grep -q 'bufw_split=dispatch' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not make the second list"
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    r6a=$(field "$sl_l" reasons | cut -d, -f6)
    l=$(po_line "$lab" PAIR_PIPESET)
    [ "$(field "$l" flip)" = "1:$p0" ] || bad "$lab: PAIR_PIPESET flip=$(field "$l" flip), expected 1:$p0"
    [ "$(field "$l" cross)" = "1:$p0" ] || bad "$lab: PAIR_PIPESET cross=$(field "$l" cross), expected 1:$p0 (L19-1)"
    [ "$(field "$l" big | cut -d: -f1)" = 3 ] || bad "$lab: PAIR_PIPESET big=$(field "$l" big) (expected 3: the flip-exposed hash out of big=)"
    case "$(field "$l" big)" in *"$p0"*) bad "$lab: the flip-exposed hash $p0 is in big=$(field "$l" big)" ;; esac
    note="$note flipname:[big=$(field "$l" big | cut -d: -f1) cross=$(field "$l" cross) flip=$(field "$l" flip) reason6=$r6a]"
    lab=pair-po-flip
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" "WDB_PAIR_PIPE_OWNER=$p0"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    r6b=$(field "$sl_l" reasons | cut -d, -f6)
    l=$(po_line "$lab" PAIR_PIPEOWN); s=$(po_sm "$lab")
    [ "$(field "$l" forced)" = 1 ] && [ "$(field "$l" unused)" = 0:- ] || bad "$lab: PAIR_PIPEOWN '$(printf '%s' "$l" | cut -c1-200)'"
    [ "$(field "$l" cross_pipes)" = "1:$p0" ] || bad "$lab: PAIR_PIPEOWN cross_pipes=$(field "$l" cross_pipes), expected 1:$p0 (the list the knob split)"
    po_near "$(field "$l" cross_lists_f)" 1 || bad "$lab: PAIR_PIPEOWN cross_lists_f=$(field "$l" cross_lists_f), expected about 1"
    [ "${r6b:-x}" -lt "${r6a:-0}" ] 2>/dev/null || bad "$lab: PAIR_SUBLIST reasons entry 6 = $r6b, naming run $r6a: the knob did not split the list"
    [ "$(field "$s" po_skips)" = $(( 9 * $(field "$sl_s" split_batches) )) ] 2>/dev/null || bad "$lab: mock po_skips=$(field "$s" po_skips), expected 9 x split_batches $(field "$sl_s" split_batches)"
    note="$note flip:[cross_pipes=$(field "$l" cross_pipes) cross_lists_f=$(field "$l" cross_lists_f) reason6=$r6a->$r6b po_skips=$(field "$s" po_skips) split_batches=$(field "$sl_s" split_batches)]"
    sub_note=${note# }
  }
  # 40.21 (SN2-IMAGE-STATE-PLAN.md P2): WDB_PAIR_IMG_BOTH=all. The mock's own model of image writes (CbRec::imgw / swapw: img_single,
  # img_swap_both) is on with the layer's knob. afr_gamelike --gl-queries ts --gl-ring off --gl-split late --gl-batch one is the image-only
  # timestamped list (it must be on both cards: zero mock failures); afr_vkd3d writes swapchain images with blits (they keep today's
  # placement, img_swap_both). The control: the layer's knob off and the mock told (WDBPAIR_IMG_BOTH=all): img_single fails on that list.
  pe_img_both() {
    local note="" lab n other
    local afr_smoke_extra=(--gl-queries ts --gl-ring off --gl-split late --gl-batch one)
    lab=pair-imgboth-gl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    note="$note gl:[mock fails=$(field "$pair_sm" fails)]"
    lab=pair-imgboth-ctl
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=off WDBPAIR_IMG_BOTH=all
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok
    pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL img_single ' "$logs/$lab/stderr.txt" || true)
    [ "${n:-0}" -ge 1 ] 2>/dev/null || bad "$lab: the control did not fail (no WDBPAIR_FAIL img_single)"
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL img_single ' | head -1 || true)
    [ -z "$other" ] || bad "$lab: a failure other than img_single: $(printf '%s' "$other" | cut -c1-200)"
    note="$note ctl:[img_single=$n]"
    afr_smoke_extra=()
    lab=pair-imgboth-vkd3d
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all
    if grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then
      note="$note vkd3d:skipped"
    else
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      note="$note vkd3d:[mock fails=$(field "$pair_sm" fails)]"
    fi
    sub_note=${note# }
  }
  # 40.22 (SN2-IMAGE-STATE-PLAN.md P3): WDB_PAIR_IMG_OWNER, the demotion list. Pass 1 names the image pipelines (WDB_PAIR_DIAG_PIPES under
  # WDB_PAIR_IMG_BOTH=all: PAIR_PIPEHASH imgpipe=1 lines); pass 2 demotes them all (mock told: WDBPAIR_IMG_DEMOTED=1, img_single is not asked): the lists
  # that bound only those pipelines go back to one card (WDBPAIR_IMG_SUMMARY img_lists_both=0), the layer counts them (img_demoted_lists / _binds) and
  # PAIR_PIPEUSE imgpipe=1 shows the frames-bound ratio; pass 3 demotes one pipeline only (the other lists stay Both: img_mixed_lists counted when a
  # list binds both kinds); controls: the knob without IMG_BOTH is ignored (PAIR_KNOB), a bad hash is refused (PAIR_KNOB) and P2 stays.
  pe_img_owner() {
    local note="" lab n l hs h1 s sm
    local afr_smoke_extra=(--gl-queries ts --gl-ring off --gl-split late --gl-batch one)
    lab=pair-imgown-name
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all WDB_PAIR_DIAG_PIPES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    hs=$(pair_grep "$lab" 'PAIR_PIPEHASH .* imgpipe=1 ' | grep ' demoted=0' | sed 's/.* hash=\([0-9a-f]*\) .*/\1/' | sort -u | tr '\n' '+' | sed 's/+$//')
    n=$(printf '%s' "$hs" | tr '+' '\n' | grep -c . || true)
    [ "${n:-0}" -ge 1 ] 2>/dev/null || { bad "$lab: no PAIR_PIPEHASH imgpipe=1 line"; return 0; }
    pair_grep "$lab" 'PAIR_PIPEUSE .* imgpipe=1 ' | grep -q . || bad "$lab: no PAIR_PIPEUSE imgpipe=1 line"
    l=$(pair_grep "$lab" 'PAIR_STATS dev=' | tail -1)
    [ "$(field "$l" img_demoted_binds)" = 0 ] && [ "$(field "$l" img_demoted_lists)" = 0 ] || bad "$lab: demotion counters without a list: $(field "$l" img_demoted_binds) $(field "$l" img_demoted_lists)"
    pair_grep "$lab" 'PAIR_INIT dev=.* state=.* img_owner=0' | grep -q . || bad "$lab: PAIR_INIT lacks img_owner=0"
    note="$note name:[image pipelines=$n]"
    lab=pair-imgown-all
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all WDB_PAIR_DIAG_PIPES=1 "WDB_PAIR_IMG_OWNER=$hs" WDBPAIR_IMG_DEMOTED=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" "PAIR_INIT dev=.* state=.* img_owner=$n" | grep -q . || bad "$lab: PAIR_INIT lacks img_owner=$n"
    sm=$(grep -h '^WDBPAIR_IMG_SUMMARY ' "$logs/$lab/stderr.txt" | tail -1 || true)
    [ -n "$sm" ] || bad "$lab: no WDBPAIR_IMG_SUMMARY"
    [ "$(field "$sm" img_lists)" -gt 0 ] && [ "$(field "$sm" img_lists_both)" = 0 ] 2>/dev/null || bad "$lab: mock img_lists=$(field "$sm" img_lists) img_lists_both=$(field "$sm" img_lists_both) (expected lists, none on both cards)"
    l=$(pair_grep "$lab" 'PAIR_STATS dev=' | tail -1)
    [ "$(field "$l" img_demoted_lists)" -gt 0 ] && [ "$(field "$l" img_demoted_binds)" -gt 0 ] && [ "$(field "$l" img_mixed_lists)" = 0 ] 2>/dev/null \
      || bad "$lab: img_demoted_lists=$(field "$l" img_demoted_lists) img_demoted_binds=$(field "$l" img_demoted_binds) img_mixed_lists=$(field "$l" img_mixed_lists)"
    [ "$(field "$l" img_own_pipes)" -ge "$n" ] && [ "$(field "$l" img_over)" = 0 ] 2>/dev/null || bad "$lab: img_own_pipes=$(field "$l" img_own_pipes) img_over=$(field "$l" img_over)"
    pair_grep "$lab" "PAIR_IMGOWN .* listed=$n .* unused=0:-" | grep -q . || bad "$lab: no PAIR_IMGOWN line with every entry matched"
    pair_grep "$lab" 'PAIR_PIPEHASH .* imgpipe=1 .* demoted=1' | grep -q . || bad "$lab: no demoted=1 PAIR_PIPEHASH"
    pair_grep "$lab" 'PAIR_PIPEUSE .* imgpipe=1 .* demoted=1 frames_bound=' | grep -q . || bad "$lab: no demoted=1 PAIR_PIPEUSE"
    note="$note all:[img_lists=$(field "$sm" img_lists) both=$(field "$sm" img_lists_both) demoted_lists=$(field "$l" img_demoted_lists) demoted_binds=$(field "$l" img_demoted_binds)]"
    h1=${hs%%+*}
    if [ "$n" -ge 2 ]; then
      lab=pair-imgown-one
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all "WDB_PAIR_IMG_OWNER=$h1"
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      l=$(pair_grep "$lab" 'PAIR_STATS dev=' | tail -1)
      [ "$(field "$l" img_demoted_binds)" -gt 0 ] 2>/dev/null || bad "$lab: img_demoted_binds=$(field "$l" img_demoted_binds)"
      [ "$(field "$l" img_mixed_lists)" -gt 0 ] 2>/dev/null || bad "$lab: img_mixed_lists=$(field "$l" img_mixed_lists) (a list binds the demoted and another pipeline)"
      note="$note one:[mixed=$(field "$l" img_mixed_lists) demoted_lists=$(field "$l" img_demoted_lists)]"
    fi
    lab=pair-imgown-off
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=off "WDB_PAIR_IMG_OWNER=$hs"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_IMG_OWNER=.* is not used: WDB_PAIR_IMG_BOTH is not on' | grep -q . || bad "$lab: the list without WDB_PAIR_IMG_BOTH was not reported"
    l=$(pair_grep "$lab" 'PAIR_STATS dev=' | tail -1)
    [ "$(field "$l" img_demoted_binds)" = 0 ] || bad "$lab: demoted binds with the knob ignored"
    lab=pair-imgown-bad
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_IMG_BOTH=all WDB_PAIR_IMG_OWNER=nothex
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_IMG_OWNER=.* is not used: malformed' | grep -q . || bad "$lab: the malformed list was not reported"
    afr_smoke_extra=()
    sub_note=${note# }
  }
  # 40.23 (P4-DIAG G, SN2-FASTER-AFR.md C6b): ghost mode, WDB_PAIR_DRY=3. DRY=2's plan with card B's command buffers dropped, so one card runs
  # card A's real stream. (1) afr_gamelike ab without queries: card A's stream of a real two-card run (the mock's WDBPAIR_STREAM lines, tags a
  # and both, per queue) equals the ghost run's (every tag a); the placement counters equal DRY=2's (ghost changes routing only); PAIR_STATS
  # ghost=1 and ghost_dropped_cbs > 0, nothing kept for a side effect. (2) the same scene with its occlusion query and timestamps: card B's
  # lists are kept on A (ghost_kept_side > 0), the mock's wait checker is clean, GPUTIME gives ghost_kept_side_ms_f. (3) afr_xwait query / event:
  # the wait checker has waits to judge (qwaits / ewaits > 0) and none fails; the negative control WDB_TEST_PAIR_GHOST_DROP_SIDE=1 drops the
  # timestamp list: the mock's ghost_wait fires. (4) refusals (PAIR_KNOB, ghost=0, DRY=2 stays): a one-card pattern, WDB_PAIR_GPUWAIT_B,
  # WDB_PAIR_SPLIT active. (5) DRY=2 and DRY=1 carry ghost=0 and drop nothing.
  gh_stream() { grep -h '^WDBPAIR_STREAM ' "$logs/$1/stderr.txt" || true; }
  gh_sum() { grep -h '^WDBPAIR_GHOST_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  pe_ghost() {
    local note="" lab st g r2 r3 d2 d3 ck wk qk qs gsc=afr_gamelike
    local keys="cbs cb_owner cb_twin cb_both cb_conflict cb_unknown cbs_side cbs_ts frames_a frames_b batches_a batches_b batches_both batches_twin twins both_loading both_exec both_bufw_bind both_bufw_dst both_bufw_xfb both_twin_bad ts_both"
    local afr_smoke_extra=()
    [ $gsc = afr_gamelike ] && afr_smoke_extra=(--gl-queries off)
    local g3=(WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_DRY=3 WDBPAIR_ALL_A=1 WDBPAIR_GHOST=1 WDBPAIR_STREAM=1)
    lab=pair-ghost-real
    pair_run "$lab" $gsc WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_STREAM=1 WDB_SMOKE_SELFCHECK=0  # (the self-check's readback is a host-visible write: kept)
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $gsc; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    r2=$(gh_stream "$lab" | awk '$4=="tag=a"||$4=="tag=both"{print $2,$3,$5}' | md5sum | cut -d' ' -f1)
    [ "$(gh_stream "$lab" | awk '$4=="tag=b"' | wc -l)" -gt 0 ] || bad "$lab: the real run sent no list to card B (the scene shows nothing to drop)"
    lab=pair-ghost-dry2
    pair_run "$lab" $gsc WDB_AFR_PATTERN=ab WDB_PAIR_DRY=2 WDBPAIR_ALL_A=1 WDB_SMOKE_SELFCHECK=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $gsc; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    d2=$(pair_stats "$lab")
    [ "$(field "$d2" ghost)" = 0 ] && [ "$(field "$d2" ghost_dropped_cbs)" = 0 ] && [ "$(field "$d2" ghost_kept_side)" = 0 ] && [ "$(field "$d2" ghost_twin_a)" = 0 ] \
      || bad "$lab: DRY=2 carries ghost counters: ghost=$(field "$d2" ghost) dropped=$(field "$d2" ghost_dropped_cbs) kept=$(field "$d2" ghost_kept_side) twin_a=$(field "$d2" ghost_twin_a)"
    lab=pair-ghost-dry3
    pair_run "$lab" $gsc "${g3[@]}" WDB_SMOKE_SELFCHECK=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $gsc; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    d3=$(pair_stats "$lab")
    [ "$(field "$d3" ghost)" = 1 ] || bad "$lab: PAIR_STATS ghost=$(field "$d3" ghost)"
    [ "$(field "$d3" ghost_dropped_cbs)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_STATS ghost_dropped_cbs=$(field "$d3" ghost_dropped_cbs): nothing dropped"
    [ "$(field "$d3" ghost_kept_side)" = 0 ] || bad "$lab: PAIR_STATS ghost_kept_side=$(field "$d3" ghost_kept_side) in a scene without side effects"
    for ck in $keys; do [ "$(field "$d3" $ck)" = "$(field "$d2" $ck)" ] || bad "$lab: placement counter $ck=$(field "$d3" $ck), DRY=2 gave $(field "$d2" $ck): ghost must change routing only"; done
    [ "$(gh_stream "$lab" | awk '$4!="tag=a"' | wc -l)" = 0 ] || bad "$lab: a list not tagged a"
    r3=$(gh_stream "$lab" | awk '{print $2,$3,$5}' | md5sum | cut -d' ' -f1)
    [ "$r2" = "$r3" ] || { diff <(gh_stream pair-ghost-real | awk '$4=="tag=a"||$4=="tag=both"{print $2,$3,$5}') <(gh_stream "$lab" | awk '{print $2,$3,$5}') | head -6; bad "$lab: card A's stream differs from the real two-card run's (command buffer sequence)"; }
    [ "$(gh_stream "$lab" | wc -l)" -gt 0 ] || bad "$lab: no WDBPAIR_STREAM line"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_DRY' | grep -q . && bad "$lab: a PAIR_KNOB line for WDB_PAIR_DRY=3"
    note="stream:[lists=$(gh_stream "$lab" | wc -l) dropped=$(field "$d3" ghost_dropped_cbs) twin_a=$(field "$d3" ghost_twin_a)]"
    # (2) with the occlusion query and timestamps: card B's lists are kept on A; GPUTIME times them
    afr_smoke_extra=()
    lab=pair-ghost-side
    pair_run "$lab" afr_gamelike "${g3[@]}" WDB_PAIR_DIAG_GPUTIME=1 WDB_PAIR_DIAG_PIPES=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    st=$(pair_stats "$lab"); g=$(gh_sum "$lab")
    [ "$(field "$st" ghost_kept_side)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS ghost_kept_side=$(field "$st" ghost_kept_side) (one list in each card-B frame)"
    [ -n "$g" ] && [ "$(field "$g" wait_fail)" = 0 ] || bad "$lab: mock ghost summary '$g'"
    [ "$(field "$st" ghost_twin_a)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_STATS ghost_twin_a=$(field "$st" ghost_twin_a) (the streamed texture's twins for card A)"
    pair_grep "$lab" 'PAIR_GPUTOP ' | grep -q ' pipes=[0-9a-f-]' || bad "$lab: no PAIR_GPUTOP pipes= with GPUTIME and the pipeline hashing on"
    [ -n "$(field "$st" ghost_kept_side_ms_f)" ] || bad "$lab: PAIR_STATS lacks ghost_kept_side_ms_f"
    [ "$(field "$st" ghost_ts_nostub)" = 0 ] && [ -n "$(field "$st" ghost_stub_ms_f)" ] || bad "$lab: ghost_ts_nostub=$(field "$st" ghost_ts_nostub) ghost_stub_ms_f=$(field "$st" ghost_stub_ms_f)"
    note="$note side:[kept=$(field "$st" ghost_kept_side) dropped=$(field "$st" ghost_dropped_cbs) ms_f=$(field "$st" ghost_kept_side_ms_f)]"
    # (3) the wait checker on the game's shape (a timestamp written in frame k, WAIT-copied in k + 1; an event set in k, waited in k + 1)
    for wk in query event; do
      lab=pair-ghost-wait-$wk
      pair_run "$lab" afr_xwait "${g3[@]}" WDB_SMOKE_XWAIT=$wk
      if grep -q '^SMOKE scenario=afr_xwait result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: skipped: $(grep -h '^SMOKE scenario=afr_xwait' "$logs/$lab/stdout.txt" | cut -c1-200)"; return 0; fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      st=$(pair_stats "$lab"); g=$(gh_sum "$lab")
      if [ $wk = query ]; then [ "$(field "$g" qwaits)" -gt 0 ] 2>/dev/null || bad "$lab: the checker saw no query wait: '$g'"
      else [ "$(field "$g" ewaits)" -gt 0 ] 2>/dev/null || bad "$lab: the checker saw no event wait: '$g'"; fi
      [ "$(field "$g" wait_fail)" = 0 ] || bad "$lab: ghost_wait failures: '$g'"
      [ "$(field "$st" ghost_kept_side)" -gt 0 ] 2>/dev/null || bad "$lab: ghost_kept_side=$(field "$st" ghost_kept_side)"
      [ "$(field "$st" ghost_ts_nostub)" = 0 ] || bad "$lab: ghost_ts_nostub=$(field "$st" ghost_ts_nostub)"
      [ $wk = query ] && { qk=$(field "$st" ghost_kept_side); qs=$(field "$st" ghost_ts_stub); [ "$qs" -gt 0 ] 2>/dev/null || bad "$lab: ghost_ts_stub=$qs: the timestamp list was not replaced by its stub"; }
      note="$note $wk:[kept=$(field "$st" ghost_kept_side) $(printf '%s' "$g" | cut -d' ' -f4-6)]"
    done
    lab=pair-ghost-wait-drop
    pair_run "$lab" afr_xwait "${g3[@]}" WDB_SMOKE_XWAIT=query WDB_TEST_PAIR_GHOST_DROP_SIDE=1
    g=$(gh_sum "$lab")
    [ "$(field "$g" wait_fail)" -gt 0 ] 2>/dev/null || bad "$lab: the negative control: the mock's wait checker did not fail ('$g')"
    grep -q '^WDBPAIR_FAIL ghost_wait ' "$logs/$lab/stderr.txt" || bad "$lab: no WDBPAIR_FAIL ghost_wait"
    st=$(pair_stats "$lab")
    [ "$(field "$st" ghost_ts_stub)" -lt "$qs" ] 2>/dev/null || bad "$lab: the control replaced $(field "$st" ghost_ts_stub) timestamp lists by stubs, the run without it $qs"
    note="$note drop:[wait_fail=$(field "$g" wait_fail)]"
    # (3b) a timestamp pair (and the pool reset) in EVERY list, no occlusion query: card B's lists are replaced by their replay stubs, not kept
    # whole. Card A's stream of the real two-card run equals the ghost run's apart from the stubs (ts_only=1 lines, one per replaced list); the
    # mock's checker (host reads of the timestamp slots; a reset forgets a slot) finds every slot read written; the overflow control: more than
    # 64 timestamps in a list keep it whole (ghost_ts_overflow, nothing replaced); the negative control drops the timestamp lists: the checker fires
    afr_smoke_extra=(--gl-queries ts)
    lab=pair-ghost-ts-real
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_STREAM=1 WDB_SMOKE_SELFCHECK=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    r2=$(gh_stream "$lab" | awk '$4=="tag=a"||$4=="tag=both"{print $2,$3,$5}' | md5sum | cut -d' ' -f1)
    lab=pair-ghost-ts
    pair_run "$lab" afr_gamelike "${g3[@]}" WDB_SMOKE_SELFCHECK=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    st=$(pair_stats "$lab"); g=$(gh_sum "$lab")
    [ "$(field "$st" ghost)" = 1 ] && [ "$(field "$st" ghost_fallback)" = 0 ] || bad "$lab: PAIR_STATS ghost=$(field "$st" ghost) ghost_fallback=$(field "$st" ghost_fallback)"
    [ "$(field "$st" ghost_ts_stub)" -gt 0 ] 2>/dev/null || bad "$lab: ghost_ts_stub=$(field "$st" ghost_ts_stub): no list was replaced by its replay stub"
    [ "$(field "$st" ghost_ts_writes)" -ge "$(field "$st" ghost_ts_stub)" ] 2>/dev/null || bad "$lab: ghost_ts_writes=$(field "$st" ghost_ts_writes) < stubs"
    [ "$(field "$st" ghost_ts_nostub)" = 0 ] || bad "$lab: ghost_ts_nostub=$(field "$st" ghost_ts_nostub): a list whose stub was not built was classed stub-able"
    [ -n "$(field "$st" ghost_stub_ms_f)" ] || bad "$lab: PAIR_STATS lacks ghost_stub_ms_f"
    [ "$(field "$st" ghost_kept_side)" = 0 ] && [ "$(field "$st" ghost_ts_overflow)" = 0 ] || bad "$lab: kept=$(field "$st" ghost_kept_side) overflow=$(field "$st" ghost_ts_overflow): a timestamp list was kept whole"
    [ "$(field "$st" ghost_dropped_cbs)" = 0 ] || bad "$lab: ghost_dropped_cbs=$(field "$st" ghost_dropped_cbs): the scene's only card-B list per frame holds the timestamps, so it is replaced, not dropped"
    [ -n "$g" ] && [ "$(field "$g" wait_fail)" = 0 ] && [ "$(field "$g" hostreads)" -gt 0 ] 2>/dev/null || bad "$lab: mock ghost summary '$g' (no timestamp slot read, or one unwritten)"
    [ "$(gh_stream "$lab" | awk '$6=="ts_only=1"' | wc -l)" -gt 0 ] || bad "$lab: the mock saw no replay stub"
    [ "$(gh_stream "$lab" | awk '$4!="tag=a"' | wc -l)" = 0 ] || bad "$lab: a list not tagged a"
    r3=$(gh_stream "$lab" | awk '$6!="ts_only=1"{print $2,$3,$5}' | md5sum | cut -d' ' -f1)
    [ "$r2" = "$r3" ] || { diff <(gh_stream pair-ghost-ts-real | awk '$4=="tag=a"||$4=="tag=both"{print $2,$3,$5}') <(gh_stream "$lab" | awk '$6!="ts_only=1"{print $2,$3,$5}') | head -6; bad "$lab: card A's stream differs from the real two-card run's apart from the stubs"; }
    note="$note ts:[stub=$(field "$st" ghost_ts_stub) writes=$(field "$st" ghost_ts_writes) dropped=$(field "$st" ghost_dropped_cbs) hostreads=$(field "$g" hostreads)]"
    lab=pair-ghost-ts-over
    pair_run "$lab" afr_gamelike "${g3[@]}" WDB_SMOKE_SELFCHECK=0 WDB_SMOKE_GL_TS_EXTRA=70
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    st=$(pair_stats "$lab"); g=$(gh_sum "$lab")
    [ "$(field "$st" ghost_ts_stub)" = 0 ] && [ "$(field "$st" ghost_ts_overflow)" -gt 0 ] 2>/dev/null || bad "$lab: stub=$(field "$st" ghost_ts_stub) overflow=$(field "$st" ghost_ts_overflow): the over-long note must keep the list whole"
    [ "$(field "$g" wait_fail)" = 0 ] || bad "$lab: mock ghost summary '$g'"
    [ "$(gh_stream "$lab" | awk '$6=="ts_only=1"' | wc -l)" = 0 ] || bad "$lab: a replay stub reached the mock with an over-long note"
    note="$note ts_over:[overflow=$(field "$st" ghost_ts_overflow) kept=$(field "$st" ghost_kept_side)]"
    lab=pair-ghost-ts-drop
    pair_run "$lab" afr_gamelike "${g3[@]}" WDB_SMOKE_SELFCHECK=0 WDB_TEST_PAIR_GHOST_DROP_SIDE=1
    g=$(gh_sum "$lab")
    [ "$(field "$g" wait_fail)" -gt 0 ] 2>/dev/null || bad "$lab: the negative control: the checker did not fail on the dropped timestamp lists ('$g')"
    pair_grep "$lab" 'PAIR_INIT .*WDB_TEST_PAIR_GHOST_DROP_SIDE=1 is active' | grep -q . || bad "$lab: no WARN for the test knob"
    note="$note ts_drop:[wait_fail=$(field "$g" wait_fail)]"
    afr_smoke_extra=()
    # (4) refusals: ghost off (DRY=2 stays), one PAIR_KNOB line each
    local afr_smoke_extra=()
    lab=pair-ghost-refuse-b
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=b WDB_PAIR_DRY=3 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_DRY=3 refused' | grep -q . || bad "$lab: no PAIR_KNOB refusal under a one-card pattern"
    [ "$(field "$(pair_stats "$lab")" ghost)" = 0 ] || bad "$lab: ghost=1 under a one-card pattern"
    lab=pair-ghost-refuse-gwb
    pair_run "$lab" afr_xwait WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_SMOKE_XWAIT=query WDB_PAIR_DRY=3 WDBPAIR_ALL_A=1 WDB_PAIR_GPUWAIT_B=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_DRY=3 refused.*GPUWAIT_B' | grep -q . || bad "$lab: no PAIR_KNOB refusal with WDB_PAIR_GPUWAIT_B"
    [ "$(field "$(pair_stats "$lab")" ghost)" = 0 ] || bad "$lab: ghost=1 with WDB_PAIR_GPUWAIT_B"
    lab=pair-ghost-refuse-split
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab "${cfo_split[@]}" WDB_PAIR_DRY=3 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_DRY=3 refused.*WDB_PAIR_SPLIT' | grep -q . || bad "$lab: no PAIR_KNOB refusal with WDB_PAIR_SPLIT active"
    [ "$(field "$(pair_stats "$lab")" ghost)" = 0 ] || bad "$lab: ghost=1 with WDB_PAIR_SPLIT active"
    note="$note refused:[b gwb split]"
    sub_note=${note# }
  }
  pe_split() {
    local note="" lab sp m acc=1 tr=0 st a b r k
    local seg=(WDB_AFR_PATTERN=ab WDB_PAIR_SEGMODEL=1 WDBPAIR_SEG=1)
    # 1. afr_split, plain: one BOTH -> OWNER change a frame; SEGTIME asked outside DRY: refused, the model stays on
    lab=pair-split
    pair_run "$lab" afr_split "${seg[@]}" WDB_PAIR_DIAG_SEGTIME=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" bad)" = 0 ] && [ "$(field "$sp" checked)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: $sp"
    seg_near "$(field "$seg_m" changes_f)" 1 || bad "$lab: PAIR_SEGMODEL changes_f=$(field "$seg_m" changes_f), expected 1 a frame"
    seg_near "$(field "$seg_m" lists_mixed_f)" 1 || bad "$lab: PAIR_SEGMODEL lists_mixed_f=$(field "$seg_m" lists_mixed_f)"
    [ "$(field "$seg_s" owner)" -gt 0 ] && [ "$(field "$seg_s" both)" -gt 0 ] 2>/dev/null || bad "$lab: mock owner=$(field "$seg_s" owner) both=$(field "$seg_s" both)"
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_DIAG_SEGTIME needs WDB_PAIR_DRY' | grep -q . || bad "$lab: SEGTIME outside DRY was not refused"
    case " $pair_init " in *" segtime=0 "*) ;; *) bad "$lab: PAIR_INIT lacks segtime=0" ;; esac
    if pair_grep "$lab" 'PAIR_SEGTIME ' | grep -q .; then bad "$lab: PAIR_SEGTIME lines outside DRY"; fi
    note="split:[changes_f=$(field "$seg_m" changes_f) mock cmds=$(field "$seg_s" cmds) owner=$(field "$seg_s" owner) both=$(field "$seg_s" both) layer_cmds=$(field "$seg_s" seg_layer_cmds)]"
    # 2. with the occlusion query: a BOTH draw inside it (three changes a frame, all in the render scope, two inside the query)
    lab=pair-split-query
    pair_run "$lab" afr_split "${seg[@]}" WDB_SMOKE_SPLIT_QUERY=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
    seg_near "$(field "$seg_m" changes_f)" 3 || bad "$lab: PAIR_SEGMODEL changes_f=$(field "$seg_m" changes_f), expected 3"
    seg_near "$(field "$seg_m" in_render_changes_f)" 3 || bad "$lab: PAIR_SEGMODEL in_render_changes_f=$(field "$seg_m" in_render_changes_f), expected 3"
    seg_near "$(field "$seg_m" in_query_changes_f)" 2 || bad "$lab: PAIR_SEGMODEL in_query_changes_f=$(field "$seg_m" in_query_changes_f), expected 2"
    note="$note query:[changes_f=$(field "$seg_m" changes_f) in_render=$(field "$seg_m" in_render_changes_f) in_query=$(field "$seg_m" in_query_changes_f)]"
    # 3. with the structures (ray tracing shown): the BOTH update, the OWNER ray-query dispatch, the trace through an image-only ray-tracing
    # pipeline (reflected: rt_pipes_write=0); the mock's split world: no card reads a structure it did not build
    lab=pair-split-accel
    pair_run "$lab" afr_split "${seg[@]}" WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    if grep -q '^SMOKE scenario=afr_split result=skip' "$logs/$lab/stdout.txt"; then
      acc=0; sub_warn=1; bad "$lab: afr_split with structures skipped on this lavapipe: $(grep -h '^SMOKE scenario=afr_split' "$logs/$lab/stdout.txt" | cut -c1-200)"
    else
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
      sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
      tr=$(field "$sp" trace)
      seg_near "$(field "$seg_m" changes_f)" 3 || bad "$lab: PAIR_SEGMODEL changes_f=$(field "$seg_m" changes_f), expected 3"
      [ "$(field "$seg_s" as_reads)" -gt 0 ] 2>/dev/null || bad "$lab: the mock's split world read no structure (as_reads=$(field "$seg_s" as_reads))"
      printf '%s' "$seg_m" | grep -qE ' accel_build=0\.0/(0\.9|1\.0)' || bad "$lab: PAIR_SEGMODEL: the update is not BOTH once a frame: $(printf '%s' "$seg_m" | grep -oE 'accel_build=[^ ]*')"
      if [ "$tr" = 1 ]; then
        [ "$(field "$seg_m" rt_pipes)" -ge 1 ] && [ "$(field "$seg_m" rt_pipes_write)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SEGMODEL rt_pipes=$(field "$seg_m" rt_pipes) rt_pipes_write=$(field "$seg_m" rt_pipes_write) (the image-only ray-tracing pipeline)"
        [ "$(field "$seg_s" rt_pipes)" -ge 1 ] && [ "$(field "$seg_s" rt_pipes_write)" = 0 ] 2>/dev/null || bad "$lab: mock rt_pipes=$(field "$seg_s" rt_pipes) rt_pipes_write=$(field "$seg_s" rt_pipes_write)"
        printf '%s' "$seg_m" | grep -qE ' trace=(0\.9|1\.0)[0-9]*/0\.0' || bad "$lab: PAIR_SEGMODEL: the trace is not OWNER once a frame: $(printf '%s' "$seg_m" | grep -oE 'trace=[^ ]*')"
      fi
      note="$note accel:[trace=$tr changes_f=$(field "$seg_m" changes_f) rt_pipes=$(field "$seg_m" rt_pipes)/$(field "$seg_m" rt_pipes_write) as_reads=$(field "$seg_s" as_reads)]"
    fi
    # 4. the other scenes: clean
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    lab=pair-split-gamelike; pair_run "$lab" afr_gamelike "${seg[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
    note="$note gamelike:[cmds=$(field "$seg_s" cmds) changes_f=$(field "$seg_m" changes_f) both_extra=$(field "$seg_s" seg_both_extra)]"
    afr_smoke_extra=()
    lab=pair-split-vkd3d; pair_run "$lab" afr_vkd3d "${seg[@]}" WDB_PAIR_SHADOW=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
    note="$note vkd3d:[cmds=$(field "$seg_s" cmds) changes_f=$(field "$seg_m" changes_f)]"
    if [ "$acc" = 1 ]; then
      lab=pair-split-vkd3d-accel; pair_run "$lab" afr_vkd3d "${seg[@]}" WDB_PAIR_SHADOW=1 WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
      lab=pair-split-afr-accel; pair_run "$lab" afr_accel "${seg[@]}" WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; seg_clean "$lab"
      note="$note afr_accel:[cmds=$(field "$seg_s" cmds) as_reads=$(field "$seg_s" as_reads) as_writes=$(field "$seg_s" as_writes)]"
    fi
    # 5. the control: every class inverted; each check must fire (the structure ones with the structures)
    lab=pair-split-wrong
    if [ "$acc" = 1 ]; then pair_run "$lab" afr_split "${seg[@]}" WDB_TEST_PAIR_SEG_WRONGCLASS=1 WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    else pair_run "$lab" afr_split "${seg[@]}" WDB_TEST_PAIR_SEG_WRONGCLASS=1; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_mock_ok "$lab" 1
    case " $pair_init " in *" segmodel=wrongclass "*) ;; *) pair_init_is "$lab" on ok; case " $pair_init " in *" segmodel=wrongclass "*) ;; *) bad "$lab: PAIR_INIT lacks segmodel=wrongclass" ;; esac ;; esac
    local ks="seg_bufw_owner seg_side_both"; [ "$acc" = 1 ] && ks="$ks seg_accel_owner seg_trace_unbuilt"
    local cn=""
    for k in $ks; do
      a=$(grep -c "^WDBPAIR_FAIL $k " "$logs/$lab/stderr.txt" || true)
      [ "${a:-0}" -ge 1 ] || bad "$lab: the control did not fail $k"
      cn="$cn $k=$a"
    done
    note="$note control:[${cn# }]"
    # 6. SEGTIME in DRY (card B executes nothing; the stamps go into the application's command buffers) against WDB_PAIR_DIAG_GPUTIME in
    # the same run (GPUTIME brackets each command buffer from outside; SEGTIME's spans sit inside it). The design asked for 10 %; on lavapipe
    # round 7 measured SEGTIME at 0.81 of GPUTIME in the same run (a constant ~0.6 ms a list, whatever the number of SEGTIME stamps; cause
    # not established): 0.9-1.1 is a WARNING, outside 0.7-1.1 a failure. A run without SEGTIME (GPUTIME only) is reported for SEGTIME's own
    # cost (seg_cost); lavapipe's run-to-run spread is too large (2.1-2.6 ms for the same list) to check it.
    local afr_frames=300
    gt_ms() {  # <label>: GPUTIME's card-A ms per frame over the whole run (every interval line, weighted by its frames)
      pair_grep "$1" 'PAIR_GPUTIME dev=' | awk '{ ms = ""; fr = ""; for (i = 1; i <= NF; ++i) { if ($i ~ /^ms_f_a=/) ms = substr($i, 8); if ($i ~ /^frames=/) fr = substr($i, 8) } if (ms != "" && fr != "") { s += ms * fr; n += fr } } END { if (n > 0) printf "%.3f", s / n; else print "nan" }'
    }
    local dryq=(WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_DIAG_GPUTIME=1 WDBPAIR_LAYER_DIAG=1 WDB_SMOKE_SPLIT_QUERY=1)
    lab=pair-split-gputime
    pair_run "$lab" afr_split "${dryq[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab" 0 1
    local g0; g0=$(gt_ms "$lab")
    lab=pair-split-segtime
    pair_run "$lab" afr_split "${dryq[@]}" WDB_PAIR_DIAG_SEGTIME=1 WDBPAIR_SEG=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab" 0 1; seg_clean "$lab"
    case " $pair_init " in *" segtime=1 "*) ;; *) bad "$lab: PAIR_INIT lacks segtime=1" ;; esac
    st=$(pair_grep "$lab" 'PAIR_SEGTIME .*why=total' | tail -1)
    [ -n "$st" ] || { bad "$lab: no PAIR_SEGTIME why=total line"; sub_note="$note"; return 0; }
    for k in ms_f ms_f_owner ms_f_both f_all changes_f lost incomplete nochunk; do [ -n "$(field "$st" $k)" ] || bad "$lab: PAIR_SEGTIME lacks $k"; done
    [ "$(field "$st" lost)" = 0 ] && [ "$(field "$st" nochunk)" = 0 ] && [ "$(field "$st" incomplete)" = 0 ] || bad "$lab: PAIR_SEGTIME lost=$(field "$st" lost) nochunk=$(field "$st" nochunk) incomplete=$(field "$st" incomplete)"
    awk -v o="$(field "$st" ms_f_owner)" -v b="$(field "$st" ms_f_both)" 'BEGIN { exit !(o > 0 && b > 0) }' || bad "$lab: PAIR_SEGTIME ms_f_owner=$(field "$st" ms_f_owner) ms_f_both=$(field "$st" ms_f_both)"
    seg_near "$(field "$st" changes_f)" 3 || bad "$lab: PAIR_SEGTIME changes_f=$(field "$st" changes_f), expected 3"
    pair_grep "$lab" 'PAIR_SEG dev=.* why=total rank=1 .*class=conflict' | grep -q . || bad "$lab: no PAIR_SEG rank=1 line (the afr_split list, class conflict) in the total"
    a=$(field "$st" ms_f); b=$(gt_ms "$lab")
    r=$(awk -v a="$a" -v b="$b" 'BEGIN { if (b + 0 > 0) printf "%.3f", a / b; else print "nan" }')
    if ! awk -v r="$r" 'BEGIN { exit !(r != "nan" && r >= 0.7 && r <= 1.1) }'; then bad "$lab: SEGTIME ${a} ms a frame against GPUTIME's ${b} ms in the same run (ratio $r, outside 0.7-1.1)"
    elif ! awk -v r="$r" 'BEGIN { exit !(r >= 0.9) }'; then sub_warn=1; bad "$lab: SEGTIME ${a} ms a frame against GPUTIME's ${b} ms in the same run: ratio $r, below the design's 0.9 (lavapipe; a warning)"; fi
    note="$note segtime:[ms_f=$a ms_f_owner=$(field "$st" ms_f_owner) ms_f_both=$(field "$st" ms_f_both) f_all=$(field "$st" f_all) gputime_ms_f=$b ratio=$r gputime_without_segtime=$g0 seg_cost=$(awk -v x="$b" -v y="$g0" 'BEGIN { printf "%.3f", x - y }') changes_f=$(field "$st" changes_f)]"
    afr_frames=30
    # 7. the model's processor cost on the mock: PAIR_STATS us_hooks (per frame) with and without it, afr_gamelike (the most commands)
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    pair_run pair-split-cost0 afr_gamelike WDB_AFR_PATTERN=ab
    pair_run pair-split-cost1 afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SEGMODEL=1
    afr_smoke_extra=()
    a=$(field "$(pair_stats pair-split-cost0)" us_hooks); b=$(field "$(pair_stats pair-split-cost1)" us_hooks)
    m=$(seg_line pair-split-cost1)
    k=$(printf '%s' "$m" | grep -oE ' (draw|dispatch|xfer_buf|xfer_img|i2b|ts|query|query_copy|trace|accel_build|accel_copy|clear_att)=[0-9.]+/[0-9.]+' | awk -F'[=/]' '{ s += $2 + $3 } END { printf "%.1f", s }')
    r=$(awk -v a="$a" -v b="$b" -v k="$k" 'BEGIN { if (k > 0) printf "%.3f", (b - a) / k; else print "nan" }')
    awk -v r="$r" 'BEGIN { exit !(r != "nan" && r <= 1.0) }' || { sub_warn=1; bad "pair-split-cost: the class model adds $r us per classed command (us_hooks $a -> $b per frame, $k classed commands a frame); expected well under 1 us (a warning: timing on a shared Docker host)"; }
    note="$note cost:[us_hooks_f off=$a on=$b classed_f=$k us_per_cmd=$r]"
    # 8. PM-2: WDB_PAIR_XWAIT=1 only adds card-B waits (the mock's ordering model clean, the scene passes)
    lab=pair-split-xwait
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_XWAIT=1
    afr_smoke_extra=()
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    case " $pair_init " in *" xwait=1 "*) ;; *) bad "$lab: PAIR_INIT lacks xwait=1" ;; esac
    m=$(pair_grep "$lab" 'PAIR_XWAIT .*why=destroy' | tail -1)
    [ "$(field "$m" marks)" -gt 0 ] 2>/dev/null && [ $(( $(field "$m" flags) + $(field "$m" sinks) + $(field "$m" had) )) -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XWAIT '$(printf '%s' "$m" | cut -c1-200)'"
    note="$note xwait:[marks=$(field "$m" marks) flags=$(field "$m" flags) sinks=$(field "$m" sinks) had=$(field "$m" had)]"
    # ... and under the shadow plan (per-card waits: card-B batches without waitOtherCard of their own, so the knob adds them)
    lab=pair-split-xwait-shadow
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_XWAIT=1 WDB_PAIR_SHADOW=1
    afr_smoke_extra=()
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    m=$(pair_grep "$lab" 'PAIR_XWAIT .*why=destroy' | tail -1)
    [ "$(field "$m" marks)" -gt 0 ] 2>/dev/null && [ $(( $(field "$m" flags) + $(field "$m" sinks) )) -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XWAIT added no wait: '$(printf '%s' "$m" | cut -c1-200)'"
    note="$note xwait_shadow:[marks=$(field "$m" marks) flags=$(field "$m" flags) sinks=$(field "$m" sinks) had=$(field "$m" had)]"
    sub_note=${note# }
  }
  step40() {
    [ -f "$pair_icd_json" ] || { bad "the pair mock was not built ($pair_icd_json)"; return 1; }
    run_sub 40.1 "entry and refusal lines, the backend switch, what the application sees" pe_entry
    run_sub 40.2 "afr_gpuload ab / b / aab and afr_gamelike ab through pair mode: every submit and present tagged with its frame's owner" pe_tags
    run_sub 40.3 "an injected driver fallback is fatal; its negative control; WDB_TEST_PAIR_OFF_AT" pe_fallback
    run_sub 40.4 "the two-device mode unchanged: 5.1 again with WDB_AFR_BACKEND=devices, no pair-mode line" pe_devices
    run_sub 40.5 "the transfer twin: the streamed-texture scene and its variants, every twin equal to its command buffer's operations" pe_twin
    run_sub 40.6 "negative control: WDB_TEST_PAIR_NO_TWIN=1, the mock reports twin_missing" pe_notwin
    run_sub 40.7 "DRY mode: card B gets nothing, the plan is still counted" pe_dry
    run_sub 40.8 "ruling 60 / PMR-1 placement: buffer writes on both cards, timestamps only on both, conflicts counted" pe_bufw
    run_sub 40.9 "PAIR_STATS once a second with the timing columns; WDB_PAIR_TIMING=0" pe_stats
    run_sub 40.10 "G1: WDB_PAIR_CONFLICT=all (the default for ab): every conflict on both cards except one with events; the control; b keeps both" pe_conflict_all
    run_sub 40.11 "ruling 89d: WDB_PAIR_CONFLICT=owner_big / owner_small: a conflict placed by its size (dispatches, draws, timestamps); the control" pe_conflict_sized
    run_sub 40.12 "round 5: a list that builds / updates / copies an acceleration structure runs on both cards under every conflict setting; the control; ray tracing hidden by default" pe_accel
    run_sub 40.13 "round 5: a one-card pattern under WDB_PAIR_ONECARD=solo: no twin, nothing on the other card; the control (twins)" pe_onecard
    run_sub 40.14 "round 6 (F1): after a fatal stop the card that has everything keeps the work (b: card B; a driver-side loss: no command buffers); the control" pe_offroute
    run_sub 40.15 "round 6 (F2): ray tracing shown: conflict=all whatever was asked, no buffer writer on one card, an event conflict stops; the control" pe_rt_rule
    run_sub 40.16 "round 6 (F4 / F9): a structure, scratch or serialization in host-visible memory never on both cards (pair mode stops); the control" pe_accel_hv
    run_sub 40.17 "round 6 (F3): WDB_PAIR_DIAG_ASCMP compares each card's compacted size; the mock's skew control" pe_ascmp
    run_sub 40.18 "round 7 (stage 0): the per-command class model against the mock's own; the wrong-class control; SEGTIME against GPUTIME in DRY; the model's cost; PM-2's WDB_PAIR_XWAIT" pe_split
    run_sub 40.19 "round 16 / 18c / 18d (M16-PICTURE.md): WDB_PAIR_CF_OTHER=twin on treatable lists (small; game-like MIN=30 TS=ts) against the mock's owner_small / owner_big; the block rule; the size and timestamp selection; four controls; 18d: the game's configuration (split, QP_TS, abs words) on the spec-6 mock, its no-knob control, a split list beside the treated one, the twin_render / wrong_card controls" pe_cf_other
    run_sub 40.20 "round 19 (M19-PIPE-OWNER.md): WDB_PAIR_PIPE_OWNER / _KEEP in the game's split configuration on the spec-6 mock: naming (PAIR_PIPEHASH / PAIR_PIPESET), one named writer skipped on the other card, an unknown hash, the keep-list form, the mock's negative control, three refusals, DRY with the SPIR-V dump; 19b: the cross case (L19-2) and the flip case (L19-1)" pe_pipe_owner
    run_sub 40.21 "SN2-IMAGE-STATE-PLAN.md P2: WDB_PAIR_IMG_BOTH=all, image-only timestamped lists on both cards and swapchain blits as before, the mock's image model clean; the control (knob off, mock told): img_single" pe_img_both
    run_sub 40.22 "SN2-IMAGE-STATE-PLAN.md P3: WDB_PAIR_IMG_OWNER, the demotion list: the image pipelines named (PAIR_PIPEHASH imgpipe=1), all demoted -> their lists single again and counted, one demoted -> mixed lists stay Both, the list without IMG_BOTH and a malformed one reported" pe_img_owner
    run_sub 40.23 "P4-DIAG G: ghost mode WDB_PAIR_DRY=3: card A's stream equals a real run's, placement as DRY=2, side-effect lists kept, the wait checker and its negative control, refusals" pe_ghost
  }

  # ---- Step 41: pair mode, milestone 1 stage 3 (what a Direct3D 12 game's queues and semaphores need, ruling 76c item 3) ----------
  # The pair mock's ordering model (WDBPAIR_SYNC, on by default): vector clocks per (queue, card); cross_wait / lost_wait /
  # signal_place / fence_scope / early_wait are WDBPAIR_FAIL lines (pair_mock_ok fails on any).
  pair_msync() { grep -h '^WDBPAIR_SYNC_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  pair_mxq() { grep -h "^WDBPAIR_XQ q=$2 " "$logs/$1/stderr.txt" | tail -1 || true; }
  pair_sync() { pair_grep "$1" 'PAIR_SYNC .*why=destroy' | tail -1; }
  pair_xq() { pair_grep "$1" "PAIR_XQ .*why=destroy q=$2 " | tail -1; }
  # pair_sync_ok <label>: the model ran (groups and waits checked) and found nothing
  pair_sync_ok() {
    local ms; ms=$(pair_msync "$1")
    [ -n "$ms" ] || { bad "$1: no WDBPAIR_SYNC_SUMMARY"; return 0; }
    [ "$(field "$ms" sync)" = 1 ] || bad "$1: mock sync=$(field "$ms" sync)"
    for k in lost_wait lost_inherited signal_place fence_scope early_wait; do [ "$(field "$ms" $k)" = 0 ] || bad "$1: mock $k=$(field "$ms" $k)"; done
    [ "$(field "$ms" inherited_checks)" -gt 0 ] 2>/dev/null || bad "$1: mock inherited_checks=$(field "$ms" inherited_checks): the inherited-wait clock (G3) did not run"
    # cross-card waits are what the shadow timelines remove: zero only when they are on (with them off, ruling 81e's default, counted)
    if [ "$(field "$(pair_sync "$1")" shadow)" = on ]; then [ "$(field "$ms" cross_wait)" = 0 ] || bad "$1: mock cross_wait=$(field "$ms" cross_wait) with shadows on"; fi
    [ "$(field "$ms" groups)" -gt 0 ] 2>/dev/null || bad "$1: mock groups=$(field "$ms" groups): no program batch stated its waits"
    pair_ms=$ms
  }
  ps_vkd3d() {
    local note="" p st sy x0 x1 m1 lab
    for p in ab aab; do
      lab=pair-vkd3d-$p
      pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=$p WDB_PAIR_SHADOW=1
      if grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then
        sub_skip=1; sub_note="afr_vkd3d skipped: $(grep -h '^SMOKE scenario=afr_vkd3d' "$logs/$lab/stdout.txt" | cut -c1-200)"; return 0
      fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      local v; v=$(grep -h '^AFR_VKD3D ' "$logs/$lab/stdout.txt" | tail -1)
      [ -n "$v" ] || bad "$lab: no AFR_VKD3D line"
      for k in compute_gpu compute_cpu unanchored compute_counter; do [ "$(field "$v" $k)" -gt 0 ] 2>/dev/null || bad "$lab: AFR_VKD3D $k=$(field "$v" $k)"; done
      [ "$(field "$v" main_submits)" = $((6 * afr_frames)) ] || bad "$lab: AFR_VKD3D main_submits=$(field "$v" main_submits)"
      [ "$(field "$pair_ms" waits_known)" -gt "$afr_frames" ] 2>/dev/null || bad "$lab: mock waits_known=$(field "$pair_ms" waits_known): the model checked too few waits"
      [ "$(field "$pair_ms" wait_card_checks)" -gt 0 ] 2>/dev/null || bad "$lab: mock wait_card_checks=0"
      sy=$(pair_sync "$lab")
      [ "$(field "$sy" shadow)" = on ] || bad "$lab: PAIR_SYNC shadow=$(field "$sy" shadow)"
      [ "$(field "$sy" sh_waits)" -gt "$afr_frames" ] 2>/dev/null || bad "$lab: PAIR_SYNC sh_waits=$(field "$sy" sh_waits)"
      [ $(( $(field "$sy" bin_b) + $(field "$sy" bin_both) + $(field "$sy" bin_sink) )) -ge $((5 * afr_frames)) ] 2>/dev/null || bad "$lab: the serialising binary was not consumed once per main submit (bin_b=$(field "$sy" bin_b) bin_both=$(field "$sy" bin_both) bin_sink=$(field "$sy" bin_sink))"
      [ "$(field "$sy" bin_kept)" -ge "$afr_frames" ] 2>/dev/null || bad "$lab: PAIR_SYNC bin_kept=$(field "$sy" bin_kept) (the acquire waits)"
      [ "$(field "$sy" empty_app)" -ge $((2 * afr_frames)) ] 2>/dev/null || bad "$lab: PAIR_SYNC empty_app=$(field "$sy" empty_app) (the blit's second batch and the frame-complete submit)"
      [ "$(field "$sy" counter_reads)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC counter_reads=$(field "$sy" counter_reads)"
      [ "$(field "$sy" cpu_wait_edges)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC cpu_wait_edges=$(field "$sy" cpu_wait_edges)"
      [ "$(field "$sy" queues)" = 2 ] || bad "$lab: PAIR_SYNC queues=$(field "$sy" queues)"
      x0=$(pair_xq "$lab" 0); x1=$(pair_xq "$lab" 1)
      [ -n "$x0" ] && [ -n "$x1" ] || { bad "$lab: PAIR_XQ lines missing"; continue; }
      [ "$(field "$x0" presenter)" -ge $(( 8 * (afr_frames - 1) )) ] 2>/dev/null || bad "$lab: PAIR_XQ q=0 presenter=$(field "$x0" presenter): the presenting thread's submits not by rule 1"
      [ "$(field "$x0" unanchored)" = 0 ] || bad "$lab: PAIR_XQ q=0 unanchored=$(field "$x0" unanchored)"
      [ "$(field "$x1" presenter)" = 0 ] || bad "$lab: PAIR_XQ q=1 presenter=$(field "$x1" presenter): the compute thread does not present"
      [ "$(field "$x1" gpu_wait)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 gpu_wait=$(field "$x1" gpu_wait)"
      [ "$(field "$x1" cpu_wait)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 cpu_wait=$(field "$x1" cpu_wait)"
      [ "$(field "$x1" counter_read)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 counter_read=$(field "$x1" counter_read) (AFR_VKD3D compute_counter_reached=$(field "$v" compute_counter_reached))"
      [ "$(field "$x1" unanchored)" -ge "$(field "$v" unanchored)" ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 unanchored=$(field "$x1" unanchored), the program made $(field "$v" unanchored)"
      [ "$(field "$x1" both_unanchored)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 both_unanchored=$(field "$x1" both_unanchored)"
      [ "$(field "$x1" ahead)" = 0 ] || bad "$lab: PAIR_XQ q=1 ahead=$(field "$x1" ahead) (a producer above the present count)"
      m1=$(pair_mxq "$lab" 1)
      [ "$(field "$m1" both)" -gt 0 ] 2>/dev/null || bad "$lab: mock q=1 both=$(field "$m1" both): the unanchored work did not run on both cards"
      [ $(( $(field "$m1" a) + $(field "$m1" b) )) -gt 0 ] 2>/dev/null || bad "$lab: mock q=1 a=$(field "$m1" a) b=$(field "$m1" b): the anchored work did not run on its owner"
      st=$(pair_stats "$lab")
      [ "$(field "$st" state)" = on ] && [ "$(field "$st" fatal)" = 0 ] || bad "$lab: final PAIR_STATS state=$(field "$st" state) fatal=$(field "$st" fatal)"
      note="$note $p:[sh_waits=$(field "$sy" sh_waits) bin_b=$(field "$sy" bin_b) bin_sink=$(field "$sy" bin_sink) sinks=$(field "$sy" sinks) empty_sig=$(field "$sy" empty_sig) q1:gpu=$(field "$x1" gpu_wait),cpu=$(field "$x1" cpu_wait),read=$(field "$x1" counter_read),unanch=$(field "$x1" unanchored),both_cbs=$(field "$x1" both_unanchored) mock:groups=$(field "$pair_ms" groups),waits=$(field "$pair_ms" waits_known),checks=$(field "$pair_ms" wait_card_checks),q1_a/b/both=$(field "$m1" a)/$(field "$m1" b)/$(field "$m1" both) us_total=$(field "$st" us_total)]"
    done
    sub_note=${note# }
  }
  ps_controls() {
    local note="" ms other lab
    # every wait kept as the application made it: one card waits for the other's work (the rule's negative control)
    lab=pair-vkd3d-keep
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_TEST_PAIR_KEEP_WAITS=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_mock_ok "$lab" 1; ms=$(pair_msync "$lab")
    [ "$(field "$ms" cross_wait)" -ge "$afr_frames" ] 2>/dev/null || bad "$lab: mock cross_wait=$(field "$ms" cross_wait): the negative control did not fail"
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL cross_wait ' | head -1 || true)
    [ -z "$other" ] || bad "$lab: a failure other than cross_wait: $other"
    note="keep_waits: cross_wait=$(field "$ms" cross_wait)"
    # the rewritten waits left out: waits are lost (the rewrite's negative control)
    lab=pair-vkd3d-drop
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_TEST_PAIR_DROP_WAITS=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d  # lavapipe runs it right anyway
    pair_mock_ok "$lab" 1; ms=$(pair_msync "$lab")
    [ "$(field "$ms" lost_wait)" -gt 0 ] 2>/dev/null || bad "$lab: mock lost_wait=$(field "$ms" lost_wait): the negative control did not fail"
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL lost_wait \|^WDBPAIR_FAIL lost_inherited ' | head -1 || true)
    [ -z "$other" ] || bad "$lab: a failure other than lost_wait / lost_inherited: $other"
    note="$note; drop_waits: lost_wait=$(field "$ms" lost_wait)"
    # the lean plan (WDB_PAIR_SHADOW=0): every wait the application's own; the model shows (counts) the cross-card waits it leaves
    lab=pair-vkd3d-noshadow
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=0 WDBPAIR_CROSS=fail
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_mock_ok "$lab" 1; ms=$(pair_msync "$lab")
    [ "$(field "$(pair_sync "$lab")" shadow)" = off_knob ] || bad "$lab: PAIR_SYNC shadow=$(field "$(pair_sync "$lab")" shadow), expected off_knob"
    [ "$(field "$ms" cross_wait)" -gt 0 ] 2>/dev/null || bad "$lab: mock cross_wait=$(field "$ms" cross_wait): the stage-2 plan should leave cross-card waits"
    [ "$(field "$ms" lost_wait)" = 0 ] || bad "$lab: mock lost_wait=$(field "$ms" lost_wait) (the application's own waits lose nothing)"
    [ "$(field "$ms" lost_inherited)" = 0 ] || bad "$lab: mock lost_inherited=$(field "$ms" lost_inherited) (G2: an unreached card owes the waits)"
    note="$note; shadow=off: cross_wait=$(field "$ms" cross_wait) lost_wait=$(field "$ms" lost_wait) lost_inherited=$(field "$ms" lost_inherited)"
    sub_note=$note
  }
  ps_queues() {
    local note="" lab sy x1 m1
    # the second-queue upload (the frame waits for it with a binary semaphore), made by the presenting thread: rule 1 (the thread's
    # call order is exact on every queue), so its owner plus the twin
    lab=pair-upload-second
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2 --gl-upload-queue second)
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    if grep -q 'no second queue of the graphics family' "$logs/$lab/stdout.txt"; then
      note="upload: no second queue on this ICD (not exercised)"; sub_warn=1
    else
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      x1=$(pair_xq "$lab" 1); m1=$(pair_mxq "$lab" 1)
      [ "$(field "$x1" submits)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 submits=$(field "$x1" submits)"
      [ "$(field "$x1" presenter)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 presenter=$(field "$x1" presenter) (the presenting thread's upload)"
      [ "$(field "$x1" unanchored)" = 0 ] || bad "$lab: PAIR_XQ q=1 unanchored=$(field "$x1" unanchored)"
      [ $(( $(field "$m1" a) + $(field "$m1" b) )) -gt 0 ] 2>/dev/null || bad "$lab: mock q=1 a=$(field "$m1" a) b=$(field "$m1" b): the upload did not run on its owner"
      [ "$(field "$pair_ms" waits_known)" -gt 0 ] 2>/dev/null || bad "$lab: mock waits_known=0: the frame's wait for the upload was not checked"
      note="upload: q1 submits=$(field "$x1" submits) presenter=$(field "$x1" presenter) mock q1 a/b/both=$(field "$m1" a)/$(field "$m1" b)/$(field "$m1" both) waits_known=$(field "$pair_ms" waits_known)"
    fi
    # the stall lane's poll pattern: an empty batch signals the frame-end timeline, the program waits for it and reads its counter
    lab=pair-token
    local afr_smoke_extra=(--token --poll-counter --poll-delay-us 1000)
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    grep -q '^AFR_POLL scenario=afr_gpuload polls=' "$logs/$lab/stdout.txt" || bad "$lab: no AFR_POLL line (the poll did not run)"
    sy=$(pair_sync "$lab")
    [ "$(field "$sy" counter_reads)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC counter_reads=$(field "$sy" counter_reads)"
    [ "$(field "$sy" empty_signals)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_SYNC empty_signals=$(field "$sy" empty_signals) (the token batch)"
    [ "$(field "$sy" cpu_waits)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC cpu_waits=$(field "$sy" cpu_waits)"
    note="$note; token: polls=$(grep -h '^AFR_POLL ' "$logs/$lab/stdout.txt" | grep -oE 'polls=[0-9]+ below=[0-9]+') counter_reads=$(field "$sy" counter_reads) empty_signals=$(field "$sy" empty_signals) sinks=$(field "$sy" sinks)"
    sub_note=$note
  }
  ps_idle_recreate() {
    local note="" lab sy
    local afr_smoke_extra=()
    lab=pair-idle
    pair_run "$lab" afr_idle WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_idle
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    sy=$(pair_sync "$lab")
    [ "$(field "$sy" wait_idle_q)" -gt 0 ] 2>/dev/null && [ "$(field "$sy" wait_idle_dev)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC wait_idle_q=$(field "$sy" wait_idle_q) wait_idle_dev=$(field "$sy" wait_idle_dev)"
    note="idle: q=$(field "$sy" wait_idle_q) dev=$(field "$sy" wait_idle_dev)"
    # swapchain recreation: with oldSwapchain at frame 15, destroyed right after a present at frame 30 (needs 40 frames)
    lab=pair-recreate
    local afr_frames=40
    pair_run "$lab" afr_recreate WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_recreate
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    [ "$(field "$pair_sm" presents)" -eq 40 ] 2>/dev/null || bad "$lab: mock presents=$(field "$pair_sm" presents), expected 40"
    note="$note; recreate: presents=$(field "$pair_sm" presents) twin_ok=$(field "$pair_sm" twin_ok)/$(field "$pair_sm" twin_batches) acquire_forgets=$(field "$(pair_sync "$lab")" acquire_forgets)"
    lab=pair-late
    pair_run "$lab" afr_late WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_late
    pair_mock_ok "$lab"; pair_sync_ok "$lab"
    note="$note; late: $(grep -c 'present=VK_ERROR_OUT_OF_DATE_KHR' "$logs/$lab/stdout.txt" || true) out-of-date presents"
    sub_note=$note
  }
  ps_dry() {
    local lab=pair-vkd3d-dry st x1 sy
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    for k in b both present_b twin_batches; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k): card B got work in DRY mode"; done
    st=$(pair_stats "$lab"); x1=$(pair_xq "$lab" 1); sy=$(pair_sync "$lab")
    for k in sent_b sent_both present_b; do [ "$(field "$st" $k)" = 0 ] || bad "$lab: PAIR_STATS $k=$(field "$st" $k)"; done
    [ "$(field "$st" batches_b)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_STATS batches_b=$(field "$st" batches_b) (the plan)"
    [ "$(field "$x1" unanchored)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XQ q=1 unanchored=$(field "$x1" unanchored) (the attribution is still made in DRY)"
    [ "$(field "$sy" kept_known)" -gt "$afr_frames" ] 2>/dev/null || bad "$lab: PAIR_SYNC kept_known=$(field "$sy" kept_known) (DRY keeps the waits a real run rewrites)"
    [ "$(field "$pair_sm" batches)" = "$(field "$st" app_batches)" ] || bad "$lab: mock batches=$(field "$pair_sm" batches), application batches $(field "$st" app_batches) (DRY=1 sends each as it is)"
    sub_note="planned b=$(field "$st" batches_b) both=$(field "$st" batches_both) sent_b=$(field "$st" sent_b); q1 unanchored=$(field "$x1" unanchored) gpu=$(field "$x1" gpu_wait); sinks=$(field "$sy" sinks) kept_known=$(field "$sy" kept_known); sent $(field "$pair_sm" batches) = application batches"
  }
  # 41.7 (ruling 81e/81f): WDB_PAIR_SHADOW=0, the default: no shadow signal, no sink, no owed wait; the driver batches are the
  # application's plus the twins (plus a wait batch only where a split cannot put card A first)
  ps_lean() {
    local lab=pair-vkd3d-lean st sy note="" sw
    for sw in other batch; do
      lab=pair-vkd3d-lean-$sw
      pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SPLIT_WAIT=$sw
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      case " $pair_init " in *" shadow=off_knob "*) ;; *) bad "$lab: PAIR_INIT not shadow=off_knob (the default)" ;; esac
      st=$(pair_stats "$lab"); sy=$(pair_sync "$lab")
      for k in sinks shadow_sigs owed owed_used empty_sig sh_waits; do [ "$(field "$sy" $k)" = 0 ] || bad "$lab: PAIR_SYNC $k=$(field "$sy" $k) with shadows off"; done
      for k in drv_sig drv_fence; do [ "$(field "$st" $k)" = 0 ] || bad "$lab: PAIR_STATS $k=$(field "$st" $k) with shadows off"; done
      # G2: the only sinks with shadows off are card B's waitOtherCard carriers before a both-card batch (owe_other_sink)
      local osk; osk=$(field "$sy" owe_other_sink)
      [ "$(field "$st" drv_sink)" = "$osk" ] || bad "$lab: PAIR_STATS drv_sink=$(field "$st" drv_sink), PAIR_SYNC owe_other_sink=$osk"
      [ "$(field "$(pair_msync "$lab")" sinks)" = "$osk" ] || bad "$lab: mock sinks=$(field "$(pair_msync "$lab")" sinks), PAIR_SYNC owe_other_sink=$osk"
      local want=$(( $(field "$st" app_batches) + $(field "$st" batches_twin) + $(field "$sy" lean_w) + osk ))
      [ "$(field "$pair_sm" batches)" = "$want" ] || bad "$lab: mock batches=$(field "$pair_sm" batches), expected application $(field "$st" app_batches) + twins $(field "$st" batches_twin) + wait batches $(field "$sy" lean_w) + G2 sinks $osk = $want"
      [ "$(field "$sy" kept_unreached)" = 0 ] || [ "$(( $(field "$sy" lean_owed) + $(field "$sy" owe_other) + $(field "$sy" lean_w_one) ))" -gt 0 ] || bad "$lab: kept_unreached=$(field "$sy" kept_unreached) but nothing owed (G2)"
      if [ $sw = other ]; then
        [ "$(( $(field "$sy" lean_w) - $(field "$sy" lean_w_one) ))" = 0 ] || bad "$lab: PAIR_SYNC lean_w=$(field "$sy" lean_w) lean_w_one=$(field "$sy" lean_w_one): afr_vkd3d's splits should all put card A first"
        [ "$(field "$sy" wait_other)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC wait_other=$(field "$sy" wait_other)"
        local mwo lwo luo; mwo=$(field "$pair_sm" wait_other); lwo=$(field "$sy" wait_other); luo=$(field "$sy" owe_other_used)
        [ "$mwo" -ge "$lwo" ] 2>/dev/null && [ "$mwo" -le $((lwo + luo)) ] || bad "$lab: mock wait_other=$mwo, layer wait_other=$lwo + owe_other_used=$luo"
      else
        [ "$(field "$sy" lean_w)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC lean_w=$(field "$sy" lean_w) under batch"
        [ "$(field "$pair_sm" wait_other)" = 0 ] || bad "$lab: mock wait_other=$(field "$pair_sm" wait_other) under batch"
      fi
      note="$note $sw:[driver=$(field "$pair_sm" batches) app=$(field "$st" app_batches) twins=$(field "$st" batches_twin) wait_batches=$(field "$sy" lean_w) (one-card $(field "$sy" lean_w_one)) wait_other=$(field "$sy" wait_other) owed: tl=$(field "$sy" lean_owed)/$(field "$sy" lean_owed_used) other=$(field "$sy" owe_other)/$(field "$sy" owe_other_used) sinks=$osk; cross_wait(counted)=$(field "$(pair_msync "$lab")" cross_wait)]"
    done
    sub_note=${note# }
  }
  # 41.8 (ruling 81e): DRY=2 keeps the shadow rewrite active with every batch on card A, waiting for both lanes' values
  ps_dry2() {
    local lab=pair-vkd3d-dry2 st sy
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_DRY=2 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    case " $pair_init " in *" dry=2 "*) ;; *) bad "$lab: PAIR_INIT lacks dry=2" ;; esac
    case " $pair_init " in *" shadow=on "*) ;; *) bad "$lab: PAIR_INIT not shadow=on under DRY=2" ;; esac
    for k in b both present_b twin_batches; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k): card B got work in DRY=2"; done
    st=$(pair_stats "$lab"); sy=$(pair_sync "$lab")
    [ "$(field "$sy" sh_waits)" -gt "$afr_frames" ] 2>/dev/null || bad "$lab: PAIR_SYNC sh_waits=$(field "$sy" sh_waits): the rewrite was not active"
    [ "$(field "$sy" kept_known)" = 0 ] || bad "$lab: PAIR_SYNC kept_known=$(field "$sy" kept_known): DRY=2 must not keep known waits"
    [ "$(field "$sy" sinks)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC sinks=$(field "$sy" sinks)"
    sub_note="sh_waits=$(field "$sy" sh_waits) sinks=$(field "$sy" sinks) bin_b=$(field "$sy" bin_b) owed=$(field "$sy" owed) driver batches $(field "$pair_sm" batches) for $(field "$st" app_batches) application batches"
  }
  # 41.10 (round 3): the driver's spec-4 forms (WDB_PAIR_FORMS=auto with the mock listing spec 4, WDBPAIR_SPEC=4): sinks become tagged
  # empty batches (D7) or are merged away, the shadow signals ride with per-signal card scopes next to the application's (merged), the
  # empty signal / fence batches go; the mock's ordering model honours both forms and checks every program wait and signal as before.
  # Against WDB_PAIR_FORMS=old on the same mock (the earlier shapes), and the spec-3 mock (auto falls back: no VkPairBatchInfoWDB)
  ps_forms4() {
    local note="" lab st sy p f sm4 st_new ms4
    for p in vkd3d dry2 xq tex; do
      for f in new old; do
        lab=pair-f4-$p-$f
        local afr_smoke_extra=() scen=afr_vkd3d env=(WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4)
        [ $f = old ] && env+=(WDB_PAIR_FORMS=old)
        case $p in
          dry2) env=(WDB_AFR_PATTERN=ab WDB_PAIR_DRY=2 WDBPAIR_ALL_A=1 WDBPAIR_SPEC=4); [ $f = old ] && env+=(WDB_PAIR_FORMS=old) ;;
          xq) scen=afr_xqread; afr_smoke_extra=(--xq-big-mb 1) ;;
          tex) scen=afr_gamelike; afr_smoke_extra=(--gl-tex on --gl-upload-every 2 --gl-upload-queue second) ;;
        esac
        pair_run "$lab" $scen "${env[@]}"
        if grep -q "^SMOKE scenario=$scen result=skip" "$logs/$lab/stdout.txt"; then note="$note $p/$f:skipped"; continue; fi
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $scen
        pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
        case " $pair_init " in *" spec=4 "*) ;; *) bad "$lab: PAIR_INIT lacks spec=4" ;; esac
        case " $pair_init " in *" forms=$f "*) ;; *) bad "$lab: PAIR_INIT lacks forms=$f" ;; esac
        st=$(pair_stats "$lab"); sy=$(pair_sync "$lab")
        [ "$(field "$st" forms)" = $f ] || bad "$lab: PAIR_STATS forms=$(field "$st" forms)"
        if [ $f = new ]; then
          # every sink of the plan gone (merged or a tagged empty batch), no this-card batch scope (no fence carrier), no empty signal batch
          [ "$(field "$st" drv_sink)" = 0 ] || bad "$lab: PAIR_STATS drv_sink=$(field "$st" drv_sink) with the spec-4 forms"
          [ "$(field "$st" drv_fence)" = 0 ] || bad "$lab: PAIR_STATS drv_fence=$(field "$st" drv_fence)"
          # (DRY=2: dry_sync's twins-made-sinks come on top of the plan's)
          [ $(( $(field "$st" f4_sinks_gone) + $(field "$st" f4_sinks_d7) )) = "$(field "$sy" sinks)" ] 2>/dev/null || [ $p = dry2 ] || bad "$lab: f4_sinks_gone=$(field "$st" f4_sinks_gone) + f4_sinks_d7=$(field "$st" f4_sinks_d7) != PAIR_SYNC sinks=$(field "$sy" sinks)"
          [ "$(field "$st" drv_scoped)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_STATS drv_scoped=$(field "$st" drv_scoped)"
          [ "$(field "$pair_sm" binfo)" -gt 0 ] 2>/dev/null || bad "$lab: mock binfo=$(field "$pair_sm" binfo): no VkPairBatchInfoWDB reached the driver"
          [ "$(field "$pair_sm" scoped_sigs)" -gt 0 ] 2>/dev/null || bad "$lab: mock scoped_sigs=$(field "$pair_sm" scoped_sigs)"
          [ "$(field "$pair_ms" sinks)" = 0 ] || bad "$lab: mock sinks=$(field "$pair_ms" sinks) with the spec-4 forms"
          [ "$(field "$st" drv_d7)" = "$(field "$pair_sm" d7)" ] || [ $p = dry2 ] || bad "$lab: PAIR_STATS drv_d7=$(field "$st" drv_d7), mock d7=$(field "$pair_sm" d7)"
          sm4=$pair_sm; st_new=$st; ms4=$pair_ms
        else
          [ "$(field "$pair_sm" binfo)" = 0 ] || bad "$lab: mock binfo=$(field "$pair_sm" binfo) under WDB_PAIR_FORMS=old"
          [ "$(field "$st" drv_d7)" = 0 ] && [ "$(field "$st" drv_scoped)" = 0 ] || bad "$lab: drv_d7=$(field "$st" drv_d7) drv_scoped=$(field "$st" drv_scoped) under old"
          note="$note $p:[batches new/old $(field "$sm4" batches)/$(field "$pair_sm" batches), with command buffers $(field "$sm4" cb_batches)/$(field "$pair_sm" cb_batches), mock sinks $(field "$ms4" sinks)/$(field "$pair_ms" sinks), d7=$(field "$sm4" d7) scoped=$(field "$sm4" scoped_sigs) drv_f new/old $(field "$st_new" drv_f)/$(field "$st" drv_f)]"
          [ "$(field "$sm4" batches)" -lt "$(field "$pair_sm" batches)" ] 2>/dev/null || bad "$lab: the spec-4 forms sent $(field "$sm4" batches) batches, the old $(field "$pair_sm" batches)"
          [ "$(field "$sm4" cb_batches)" -lt "$(field "$pair_sm" cb_batches)" ] 2>/dev/null || [ "$(field "$pair_ms" sinks)" = 0 ] || bad "$lab: batches with command buffers new $(field "$sm4" cb_batches) old $(field "$pair_sm" cb_batches)"
        fi
        [ $p = dry2 ] && for k in b both present_b twin_batches; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k): card B got work in DRY=2"; done
      done
    done
    # an older driver (the spec-3 mock): auto keeps the old forms, nothing of spec 4 is sent (the mock fails spec3_forms otherwise)
    lab=pair-f4-spec3
    local afr_smoke_extra=()
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1
    if ! grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      case " $pair_init " in *" forms=old_spec "*" spec=3 "*) ;; *) bad "$lab: PAIR_INIT lacks forms=old_spec / spec=3" ;; esac
      [ "$(field "$pair_sm" binfo)" = 0 ] || bad "$lab: mock binfo=$(field "$pair_sm" binfo) on a spec-3 driver"
      note="$note spec3:[forms=old_spec binfo=0]"
    fi
    sub_note=${note# }
  }
  # 41.9 (G2 / G3 of M1B-REVIEW): afr_xqread: an upload on queue 1 in even frame e, waited for only by frame e's one-card render batch, is
  # drawn by frame e + 1 (the other card) through an indirect argument; a conflict dispatch writes the next frame's arguments. The mock's
  # inherited-wait clock must see nothing lost; the controls: no owed waits (lost_inherited), no twin (twin_missing), conflict owner
  # while the mock expects all (cf_single); DRY sends nothing to card B
  ps_xqread() {
    local afr_smoke_extra=(--xq-big-mb 1) lab=pair-xq-ab st sy ms note=""
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    grep -q '^AFR_XQREAD ' "$logs/$lab/stdout.txt" || bad "$lab: no AFR_XQREAD line"
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    st=$(pair_stats "$lab"); sy=$(pair_sync "$lab"); ms=$(pair_msync "$lab")
    case " $pair_init " in *" conflict=all "*) ;; *) bad "$lab: PAIR_INIT lacks conflict=all" ;; esac
    [ "$(field "$sy" lean_owed)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "$lab: PAIR_SYNC lean_owed=$(field "$sy" lean_owed): the render batch's wait was not owed to the other card"
    [ "$(field "$sy" lean_owed_used)" -ge $((afr_frames / 2 - 2)) ] 2>/dev/null || bad "$lab: PAIR_SYNC lean_owed_used=$(field "$sy" lean_owed_used)"
    for k in cfb_hvstore cfb_hvdst; do [ "$(field "$st" $k)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: PAIR_STATS $k=$(field "$st" $k)"; done
    [ "$(field "$st" conflict)" = 0 ] || bad "$lab: PAIR_STATS conflict=$(field "$st" conflict)"
    pair_twin_ok "$lab" $((afr_frames / 2 - 1))
    note="ab:[lean_owed=$(field "$sy" lean_owed)/$(field "$sy" lean_owed_used) inherited_checks=$(field "$ms" inherited_checks) cfb_hvstore=$(field "$st" cfb_hvstore) twins=$(field "$pair_sm" twin_batches) drv_f=$(field "$st" drv_f)]"
    # control: no owed waits: the other card's frame is not ordered after the upload
    lab=pair-xq-noowed
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab WDB_TEST_PAIR_NO_OWED=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread  # lavapipe: one memory, one queue underneath
    pair_mock_ok "$lab" 1; ms=$(pair_msync "$lab")
    [ "$(field "$ms" lost_inherited)" -ge $((afr_frames / 2 - 2)) ] 2>/dev/null || bad "$lab: mock lost_inherited=$(field "$ms" lost_inherited): the control did not fail"
    local other; other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL lost_inherited ' | head -1 || true)
    [ -z "$other" ] || bad "$lab: a failure other than lost_inherited: $other"
    note="$note no_owed:[lost_inherited=$(field "$ms" lost_inherited)]"
    # control: no twin
    lab=pair-xq-notwin
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab WDB_TEST_PAIR_NO_TWIN=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    pair_mock_ok "$lab" 1
    [ "$(field "$pair_sm" twin_missing)" -ge $((afr_frames / 2 - 1)) ] 2>/dev/null || bad "$lab: mock twin_missing=$(field "$pair_sm" twin_missing)"
    note="$note no_twin:[twin_missing=$(field "$pair_sm" twin_missing)]"
    # control: the conflict on the owner while the mock expects all
    lab=pair-xq-cfowner
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab WDB_PAIR_CONFLICT=owner WDBPAIR_CONFLICT=all
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL cf_single ' "$logs/$lab/stderr.txt")" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: the control did not fail (cf_single)"
    note="$note cf_owner:[cf_single=$(grep -c '^WDBPAIR_FAIL cf_single ' "$logs/$lab/stderr.txt")]"
    # --xq-parity odd: the uploads in card B's frames, read by card A (the direction no implicit wait covers); and its control
    local afr_smoke_extra=(--xq-big-mb 1 --xq-parity odd)
    lab=pair-xq-odd
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    grep -q '^AFR_XQREAD parity=odd ' "$logs/$lab/stdout.txt" || bad "$lab: no AFR_XQREAD parity=odd line"
    lab=pair-xq-odd-noowed
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab WDB_TEST_PAIR_NO_OWED=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    pair_mock_ok "$lab" 1; ms=$(pair_msync "$lab")
    [ "$(field "$ms" lost_inherited)" -ge $((afr_frames / 2 - 2)) ] 2>/dev/null || bad "$lab: mock lost_inherited=$(field "$ms" lost_inherited): the control did not fail"
    note="$note odd:[ok; no_owed lost_inherited=$(field "$ms" lost_inherited)]"
    local afr_smoke_extra=(--xq-big-mb 1)
    # DRY
    lab=pair-xq-dry
    pair_run "$lab" afr_xqread WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xqread
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    for k in b both present_b twin_batches; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k): card B got work in DRY mode"; done
    note="$note dry:[sent=$(field "$pair_sm" batches) planned_b=$(field "$(pair_stats "$lab")" batches_b)]"
    sub_note=$note
  }
  ps_legacy() {
    local afr_smoke_extra=(--gl-split late --gl-batch one) lab=pair-split-noshadow st
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_AFR_EXEC=both WDB_PAIR_SHADOW=0 WDB_PAIR_SPLIT_WAIT=batch
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
    pair_init_is "$lab" on ok; pair_mock_ok "$lab" 1
    st=$(pair_stats "$lab")
    [ "$(field "$st" batches_wait)" -ge 1 ] 2>/dev/null || bad "$lab: no wait-only batch (batches_wait=$(field "$st" batches_wait))"
    pair_grep "$lab" 'PAIR_SPLIT .*shape=Ew,B1,tA1,X1,B1,tA1 .*shadow=0' | grep -q . || bad "$lab: no PAIR_SPLIT shape=Ew,B1,tA1,X1,B1,tA1 (the wait batch)"
    pair_twin_ok "$lab" $((2 * (afr_frames - 1)))
    sub_note="batches_wait=$(field "$st" batches_wait) splits=$(field "$st" splits) mock cross_wait=$(field "$(pair_msync "$lab")" cross_wait)"
  }
  # 41.11 (round 5, task 1): the per-card waits are the shadow plan's default: afr_vkd3d ab with WDB_PAIR_SHADOW=1: PAIR_INIT bothwait=percard,
  # PAIR_SYNC both_percard > 0 and in_both = 0 (no application wait with a known producer on a batch that reaches both cards), the mock's
  # ordering model clean (no cross / lost / early wait); the control WDB_PAIR_BOTHWAIT=merged: bothwait=merged, both_percard = 0; DRY: bothwait=-
  ps_bothwait() {
    local note="" lab sy
    lab=pair-bw-percard
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1
    if grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then sub_skip=1; sub_note="afr_vkd3d skipped"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    case " $pair_init " in *" bothwait=percard "*) ;; *) bad "$lab: PAIR_INIT lacks bothwait=percard" ;; esac
    sy=$(pair_sync "$lab")
    [ "$(field "$sy" both_percard)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC both_percard=$(field "$sy" both_percard)"
    note="percard:[both_percard=$(field "$sy" both_percard) in_both=$(field "$sy" in_both) cross=$(field "$pair_ms" cross_wait) lost=$(field "$pair_ms" lost_wait)]"
    lab=pair-bw-merged
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_BOTHWAIT=merged
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    case " $pair_init " in *" bothwait=merged "*) ;; *) bad "$lab: PAIR_INIT lacks bothwait=merged" ;; esac
    sy=$(pair_sync "$lab")
    [ "$(field "$sy" both_percard)" = 0 ] || bad "$lab: PAIR_SYNC both_percard=$(field "$sy" both_percard) under merged"
    note="$note merged:[in_both=$(field "$sy" in_both) cross=$(field "$pair_ms" cross_wait)]"
    lab=pair-bw-lean
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab
    pair_init_is "$lab" on ok
    case " $pair_init " in *" bothwait=- "*) ;; *) bad "$lab: PAIR_INIT lacks bothwait=- (shadow off)" ;; esac
    sub_note=$note
  }
  # 41.12 (round 6, M5-REVIEW F8): the per-card waits (the shadow plan's default) planned around structure lists on both queues: afr_vkd3d
  # with WDB_SMOKE_ACCEL=1 (a bottom-level structure rebuilt in the main queue's command buffer 5 and in the async compute queue's batch that
  # waits for the main queue). The mock's ordering model (lost_wait, cross_wait, lost_inherited) on every batch; the control
  # WDB_TEST_PAIR_DROP_WAITS=1 (lost_wait).
  # 41.13 (round 8, M8-XWAIT.md). xs_sm <label>: the mock's WDBPAIR_XSYNC_SUMMARY; xw_line: the layer's PAIR_XWAIT why=destroy line;
  # drv_pf <label>: driver batches sent a frame over the run (PAIR_STATS why=destroy: the drv_* totals over frames)
  xs_sm() { grep -h '^WDBPAIR_XSYNC_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  xw_line() { pair_grep "$1" 'PAIR_XWAIT .*why=destroy' | tail -1; }
  drv_pf() {
    local st; st=$(pair_stats "$1")
    awk -v l="$st" 'BEGIN { n = split(l, a, " "); s = 0; f = 0; for (i = 1; i <= n; ++i) { split(a[i], kv, "="); if (kv[1] ~ /^drv_(app|twin|sink|appempty|wait|sig|fence)$/) s += kv[2]; if (kv[1] == "frames") f = kv[2] } if (f > 0) printf "%.2f", s / f; else print "nan" }'
  }
  ps_xwait() {
    local note="" lab cs env x m n xs fails other
    for cs in same xq query loading bda event; do
      env=(WDB_AFR_PATTERN=ab WDBPAIR_XSYNC=1 WDB_SMOKE_XWAIT=$cs)
      case $cs in xq|query) env+=(WDB_PAIR_SHADOW=1) ;; loading) env=(WDB_AFR_PATTERN=b WDBPAIR_XSYNC=1 WDB_SMOKE_XWAIT=$cs WDB_PAIR_SHADOW=1) ;; esac
      # the knob off: the case must fail the xorder check (and nothing else)
      lab=pair-xwait-$cs-off
      pair_run "$lab" afr_xwait "${env[@]}"
      if grep -q '^SMOKE scenario=afr_xwait result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: skipped: $(grep -h '^SMOKE scenario=afr_xwait' "$logs/$lab/stdout.txt" | cut -c1-200)"; continue; fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait
      pair_init_is "$lab" on ok; pair_mock_ok "$lab" 1
      n=$(grep -c '^WDBPAIR_FAIL xorder ' "$logs/$lab/stderr.txt" || true)
      other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL xorder ' | head -3 || true)
      [ "${n:-0}" -ge 1 ] || bad "$lab: the case did not fail without WDB_PAIR_XWAIT (no xorder)"
      [ -z "$other" ] || bad "$lab: other mock failures: $(printf '%s' "$other" | cut -c1-200)"
      xs=$(xs_sm "$lab")
      # the knob on: clean
      lab=pair-xwait-$cs-on
      pair_run "$lab" afr_xwait "${env[@]}" WDB_PAIR_XWAIT=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      x=$(xs_sm "$lab"); m=$(xw_line "$lab")
      [ "$(field "$x" xsync)" = 1 ] && [ "$(field "$x" checks)" -gt 0 ] 2>/dev/null || bad "$lab: the xorder check did not run: '$x'"
      [ "$(field "$x" xorder_ba)" = 0 ] || bad "$lab: xorder_ba=$(field "$x" xorder_ba) with WDB_PAIR_XWAIT=1"
      case $cs in
        xq|query|loading) [ "$(field "$m" xq)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XWAIT xq=$(field "$m" xq): no row-2 wait added" ;;
        bda) [ "$(field "$m" addr)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XWAIT addr=$(field "$m" addr)" ;;
        event) [ "$(field "$x" gpuwait_ba)" = 0 ] || bad "$lab: gpuwait_ba=$(field "$x" gpuwait_ba)" ;;
      esac
      for k in l3_hv_img l3_xfb_hv l4_gw_a_wb l4_gw_both_wb l4_gw_b; do field "$m" $k | grep -q '^[0-9][0-9]*$' || bad "$lab: PAIR_XWAIT lacks $k (round 11)"; done
      note="$note $cs:[l3=$(field "$m" l3_hv_img)/$(field "$m" l3_xfb_hv) l4=$(field "$m" l4_gw_a_wb)/$(field "$m" l4_gw_both_wb)/$(field "$m" l4_gw_b) off xorder=$n ba=$(field "$xs" xorder_ba) gw_ba=$(field "$xs" gpuwait_ba) on checks=$(field "$x" checks) ba=$(field "$x" xorder_ba) ab=$(field "$x" xorder_ab) war_buf=$(field "$x" war_buf) lane_waits=$(field "$x" xwait_lane) marks=$(field "$m" marks) flags=$(field "$m" flags) sinks=$(field "$m" sinks) inherit=$(field "$m" inherit) xq=$(field "$m" xq) addr=$(field "$m" addr) gw=$(field "$m" gw_both_loading)/$(field "$m" gw_both_frame)/$(field "$m" gw_one)]"
    done
    # xq with the lean plan (the default): its card-B waits are the application's merged ones: clean without the knob
    lab=pair-xwait-xq-lean
    pair_run "$lab" afr_xwait WDB_AFR_PATTERN=ab WDBPAIR_XSYNC=1 WDB_SMOKE_XWAIT=xq
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    note="$note xq_lean_off:[ba=$(field "$(xs_sm "$lab")" xorder_ba)]"
    # DRY=1 with the knob: the counts only (every batch tagged A as the application made it; nothing of the knob is sent)
    lab=pair-xwait-dry
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_XWAIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    m=$(xw_line "$lab")
    [ "$(field "$m" marks)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_XWAIT under DRY=1 counted nothing: '$(printf '%s' "$m" | cut -c1-160)'"
    [ "$(field "$pair_sm" wait_other)" = 0 ] || bad "$lab: a waitOtherCard was sent under DRY=1 (mock wait_other=$(field "$pair_sm" wait_other))"
    note="$note dry1:[marks=$(field "$m" marks) flags_f=$(field "$m" flags_f) sinks_f=$(field "$m" sinks_f) inherit=$(field "$m" inherit)]"
    # the other scenes in the mock's no-implicit-order mode with the knob on: clean; the cost against the knob off (batches a frame)
    local sc pl b0 b1
    for sc in gamelike gamelike-events vkd3d; do
      for pl in lean shadow; do
        local afr_smoke_extra=()
        case $sc in gamelike) afr_smoke_extra=(--gl-tex on --gl-upload-every 2) ;; gamelike-events) [ $pl = shadow ] && continue; afr_smoke_extra=(--gl-tex on --gl-upload-every 2 --gl-events on) ;; esac
        local scn=afr_${sc%%-*} sh=(); [ $pl = shadow ] && sh=(WDB_PAIR_SHADOW=1)
        lab=pair-xwait-$sc-$pl-off
        pair_run "$lab" "$scn" WDB_AFR_PATTERN=ab ${sh[@]+"${sh[@]}"}
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" "$scn"; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
        b0=$(drv_pf "$lab")
        lab=pair-xwait-$sc-$pl-on
        pair_run "$lab" "$scn" WDB_AFR_PATTERN=ab WDBPAIR_XSYNC=1 WDB_PAIR_XWAIT=1 ${sh[@]+"${sh[@]}"}
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" "$scn"; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
        x=$(xs_sm "$lab"); m=$(xw_line "$lab"); b1=$(drv_pf "$lab")
        [ "$(field "$x" checks)" -gt 0 ] 2>/dev/null || bad "$lab: the xorder check did not run"
        [ "$(field "$x" xorder_ba)" = 0 ] || bad "$lab: xorder_ba=$(field "$x" xorder_ba)"
        note="$note $sc-$pl:[batches_f off=$b0 on=$b1 flags_f=$(field "$m" flags_f) sinks_f=$(field "$m" sinks_f) xq_f=$(field "$m" xq_f) marks=$(field "$m" marks) inherit=$(field "$m" inherit) checks=$(field "$x" checks) ab=$(field "$x" xorder_ab) war_buf=$(field "$x" war_buf) gw=$(field "$m" gw_both_loading)/$(field "$m" gw_both_frame)/$(field "$m" gw_one)]"
      done
    done
    sub_note=${note# }
  }
  # 41.14 (round 9, REVIEW10B R10B-L1): the interlock. The spec-5 mock (WDBPAIR_SPEC=5) reports its WDBPAIR_XSYNC=1 mode as the driver
  # reports its RADV_PAIR_XSYNC switch (VkPairDeviceSyncInfoWDB); a spec-4 mock reports nothing and the layer reads RADV_PAIR_XSYNC.
  pinit_has() { local lab=$1 k; shift; for k in "$@"; do case " $pair_init " in *" $k "*) ;; *) bad "$lab: PAIR_INIT lacks $k" ;; esac; done; }
  ps_xsync() {
    local note="" lab x
    # (1) the switch reported, the knob unset: forced on (one PAIR_XWAIT_FORCED line); 41.13's "same" case, which fails without the knob, clean
    lab=pair-xsync-forced
    pair_run "$lab" afr_xwait WDB_AFR_PATTERN=ab WDBPAIR_SPEC=5 WDBPAIR_XSYNC=1 WDB_SMOKE_XWAIT=same
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" spec=5 xwait=1 xsync=on xsync_src=driver xwait_why=forced_xsync
    [ "$(pair_grep "$lab" 'PAIR_XWAIT_FORCED dev=' | wc -l | tr -d ' ')" -ge 1 ] || bad "$lab: no PAIR_XWAIT_FORCED line"
    x=$(xs_sm "$lab")
    [ "$(field "$x" checks)" -gt 0 ] 2>/dev/null && [ "$(field "$x" xorder_ba)" = 0 ] || bad "$lab: the forced knob did not keep the order: '$x'"
    note="forced:[checks=$(field "$x" checks) ba=$(field "$x" xorder_ba)]"
    # (2) WDB_PAIR_XWAIT=0 set explicitly with the switch on and card B executing: pair mode does not start (one PAIR_XSYNC REFUSED line);
    # every batch on card A
    lab=pair-xsync-refused
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_SPEC=5 WDBPAIR_XSYNC=1 WDB_PAIR_XWAIT=0 WDBPAIR_ALL_A_FROM=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is "$lab" off xsync_no_xwait; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=0 xsync=on xsync_src=driver xwait_why=refused_xsync
    [ "$(pair_grep "$lab" 'PAIR_XSYNC dev=.* REFUSED' | wc -l | tr -d ' ')" -ge 1 ] || bad "$lab: no PAIR_XSYNC REFUSED line"
    [ "$(field "$pair_sm" b)" = 0 ] && [ "$(field "$pair_sm" both)" = 0 ] || bad "$lab: refused but the mock saw b=$(field "$pair_sm" b) both=$(field "$pair_sm" both)"
    note="$note refused:[b=$(field "$pair_sm" b) both=$(field "$pair_sm" both)]"
    # (3) the same under DRY=1 (card B executes nothing): the explicit 0 is kept (the control measurement)
    lab=pair-xsync-dry0
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDBPAIR_SPEC=5 WDBPAIR_XSYNC=1 WDB_PAIR_XWAIT=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=0 xsync=on xsync_src=driver xwait_why=knob_off_card_b_idle
    # (4) DRY=1, the knob unset: forced, counted only (nothing of it sent: the mock sees no waitOtherCard)
    lab=pair-xsync-dry-forced
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDBPAIR_SPEC=5 WDBPAIR_XSYNC=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=1 xsync=on xwait_why=forced_xsync
    [ "$(field "$pair_sm" wait_other)" = 0 ] || bad "$lab: a waitOtherCard was sent under DRY=1 (mock wait_other=$(field "$pair_sm" wait_other))"
    # (5) a spec-4 mock in the same mode reports nothing: with RADV_PAIR_XSYNC unset the layer sees the switch off (41.13's behaviour) ...
    lab=pair-xsync-spec4
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_SPEC=4 WDBPAIR_XSYNC=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=0 xsync=off xsync_src=env xwait_why=default
    # ... and with RADV_PAIR_XSYNC=1 in the environment (what turns a spec-4 driver's switch on) it is forced from there
    lab=pair-xsync-spec4-env
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_SPEC=4 WDBPAIR_XSYNC=1 RADV_PAIR_XSYNC=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=1 xsync=on xsync_src=env xwait_why=forced_xsync
    # (6) the spec-5 mock without its XSYNC mode: the switch off, nothing forced (the default path unchanged)
    lab=pair-xsync-off
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=ab WDBPAIR_SPEC=5
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" xwait=0 xsync=off xsync_src=driver xwait_why=default
    sub_note="$note dry0 dry_forced spec4 spec4_env off"
  }
  ps_accel_percard() {
    local note="" lab sy ac
    lab=pair-accel-percard
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    if grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: afr_vkd3d skipped: $(grep -h '^SMOKE scenario=afr_vkd3d' "$logs/$lab/stdout.txt" | cut -c1-200)"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    case " $pair_init " in *" bothwait=percard "*) ;; *) bad "$lab: PAIR_INIT lacks bothwait=percard" ;; esac
    grep -q '^AFR_VKD3D_ACCEL ' "$logs/$lab/stdout.txt" || bad "$lab: no AFR_VKD3D_ACCEL line (the structure builds did not run)"
    sy=$(pair_sync "$lab")
    [ "$(field "$sy" both_percard)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_SYNC both_percard=$(field "$sy" both_percard)"
    ac=$(pair_grep "$lab" 'PAIR_ACCEL .*why=destroy' | tail -1)
    [ "$(field "$ac" cb_accel)" -ge $((2 * (afr_frames - 2))) ] 2>/dev/null || bad "$lab: PAIR_ACCEL cb_accel=$(field "$ac" cb_accel)"
    [ "$(field "$ac" accel_both)" = "$(field "$ac" cb_accel)" ] || bad "$lab: PAIR_ACCEL accel_both=$(field "$ac" accel_both) of cb_accel=$(field "$ac" cb_accel)"
    note="percard:[cb_accel=$(field "$ac" cb_accel) both_percard=$(field "$sy" both_percard) in_both=$(field "$sy" in_both) mock_accel_both=$(field "$pair_sm" accel_both) lost=$(field "$pair_ms" lost_wait) cross=$(field "$pair_ms" cross_wait)]"
    lab=pair-accel-percard-ctrl
    pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_TEST_PAIR_DROP_WAITS=1
    pair_mock_ok "$lab" 1
    [ "$(grep -c '^WDBPAIR_FAIL lost_wait ' "$logs/$lab/stderr.txt")" -ge 1 ] 2>/dev/null || bad "$lab: the control did not fail (lost_wait)"
    note="$note control:[lost_wait=$(grep -c '^WDBPAIR_FAIL lost_wait ' "$logs/$lab/stderr.txt")]"
    sub_note=$note
  }
  # 41.15 (round 10, M9-SPLIT.md: sub-list stage 1, WDB_PAIR_SPLIT=1). The spec-6 mock (WDBPAIR_SPEC=6) offers the driver's entry points and
  # answers per recording as the driver's rules say; WDBPAIR_SPLIT=1 runs the stage-0 checks on the classes actually handed over (pipeline
  # classes at creation, the non-pipeline class set before each command), the upload check (seg_upload_owner), the owner checks
  # (split_owner / split_loading / split_unsplit / split_vouch / split_unsup) and the real split world (the card that is not the owner skips
  # the OWNER-class commands of a split list: seg_trace_unbuilt). Lavapipe runs everything whatever the class: the pictures' self-checks say
  # the layer's own work did not break the scenes; what a card skips is the mock's model.
  sl_sm() { grep -h '^WDBPAIR_SPLIT_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  sl_line() { pair_grep "$1" 'PAIR_SUBLIST .*why=destroy' | tail -1; }
  sl_ge() { awk -v v="$1" -v w="$2" 'BEGIN { exit !(v + 0 >= w + 0) }'; }
  # sl_clean <label> : the mock's class and owner checks ran and found nothing; the layer read every answer
  sl_clean() {
    local lab=$1 k
    sl_s=$(sl_sm "$lab"); sl_l=$(sl_line "$lab"); sl_g=$(grep -h '^WDBPAIR_SEG_SUMMARY ' "$logs/$lab/stderr.txt" | tail -1 || true)
    [ -n "$sl_s" ] || { bad "$lab: no WDBPAIR_SPLIT_SUMMARY"; return 0; }
    for k in split_owner split_loading split_unsplit split_vouch split_unsup seg_upload_owner split_qmix refl_disagree split_qocc; do [ "$(field "$sl_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_s" $k)"; done
    [ -n "$sl_g" ] || { bad "$lab: no WDBPAIR_SEG_SUMMARY"; return 0; }
    for k in seg_bufw_owner seg_side_both seg_accel_owner seg_trace_unbuilt seg_unclassed; do [ "$(field "$sl_g" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_g" $k)"; done
    [ -n "$sl_l" ] || { bad "$lab: no PAIR_SUBLIST why=destroy line"; return 0; }
    [ "$(field "$sl_l" rb_fail)" = 0 ] || bad "$lab: PAIR_SUBLIST rb_fail=$(field "$sl_l" rb_fail)"
    [ "$(field "$sl_l" why_noinfo)" = 0 ] || bad "$lab: PAIR_SUBLIST why_noinfo=$(field "$sl_l" why_noinfo)"
  }
  # 41.16 (round 12, M11-EXTENSIONS.md): descriptor buffers. afr_descbuf binds a descriptor buffer holding one storage-buffer descriptor of
  # S (hv: host-visible; dev: device-local) and dispatches a buffer-writing pipeline through it, every frame; the mock's own model knows a
  # host-visible storage descriptor was made (vkGetDescriptorEXT) and then judges every list binding descriptor buffers as a possible
  # host-visible store (M1R-11: side_both / cf_single), independent of the layer.
  db_line() { pair_grep "$1" 'PAIR_EXT .*why=destroy' | tail -1; }
  db_sm() { grep -h '^WDBPAIR_DB_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  db_ok() {  # <label> <case>: the scene ran, its self-check held
    local d; d=$(grep -h '^AFR_DESCBUF ' "$logs/$1/stdout.txt" | tail -1)
    [ "$(field "$d" ok)" = 1 ] && [ "$(field "$d" case)" = "$2" ] && [ "$(field "$d" dispatches)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$1: AFR_DESCBUF '$d'"
  }
  ps_descbuf() {
    local note="" lab cs l m d e
    # (1) the knob unset: VK_EXT_descriptor_buffer is not listed, the scene skips; PAIR_INIT show=- show_refused=-
    lab=pair-db-hidden
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv
    grep -q '^SMOKE scenario=afr_descbuf result=skip' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not skip without WDB_PAIR_SHOW: $(grep -h '^SMOKE scenario=afr_descbuf' "$logs/$lab/stdout.txt" | cut -c1-160)"
    pair_init_is "$lab" on ok; pinit_has "$lab" show=- show_refused=- show_defaults=1
    if pair_grep "$lab" 'PAIR_EXT ' | grep -q 'show=descriptor_buffer'; then bad "$lab: PAIR_EXT shows descriptor_buffer without the knob"; fi
    # round 12b (REVIEW-L11 L11-5): WDB_PAIR_SHOW_DEFAULTS=0: PAIR_INIT says so; the knob's extensions still work (DRY)
    lab=pair-db-nodef
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_SHOW_DEFAULTS=0
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" hv
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pinit_has "$lab" show=descriptor_buffer show_def=0 show_defaults=0
    # (2) the knob with card B executing (no DRY, no test override): refused, the scene skips
    lab=pair-db-refused
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer
    grep -q '^SMOKE scenario=afr_descbuf result=skip' "$logs/$lab/stdout.txt" || bad "$lab: the scene did not skip with the knob refused"
    pair_init_is "$lab" on ok; pinit_has "$lab" show=- show_refused=descriptor_buffer
    pair_grep "$lab" 'PAIR_KNOB WDB_PAIR_SHOW=descriptor_buffer refused' | grep -q . || bad "$lab: no PAIR_KNOB refusal line"
    # (3) DRY=1 and DRY=2 with the knob: shown; the scene's self-check; every batch tagged A; the mock clean; PAIR_EXT counts
    for cs in hv dev; do
      for d in 1 2; do
        lab=pair-db-dry$d-$cs
        pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=$cs WDB_PAIR_SHOW=descriptor_buffer WDB_PAIR_DRY=$d WDBPAIR_ALL_A=1
        assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" $cs
        pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pinit_has "$lab" show=descriptor_buffer show_refused=- conflict=all
        l=$(db_line "$lab"); m=$(db_sm "$lab")
        [ "$(field "$l" db_binds)" -ge $((afr_frames - 1)) ] && [ "$(field "$l" db_lists)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_EXT '$(printf '%s' "$l" | cut -c1-200)'"
        [ "$(field "$l" db_hvstore)" = "$(field "$l" db_lists)" ] || bad "$lab: PAIR_EXT db_hvstore=$(field "$l" db_hvstore) db_lists=$(field "$l" db_lists) (every list with a writing pipeline is on the safe side)"
        [ "$(field "$m" binds)" -ge $((afr_frames - 1)) ] 2>/dev/null || bad "$lab: mock WDBPAIR_DB_SUMMARY '$m'"
        if [ $cs = hv ]; then [ "$(field "$m" desc_hv)" -ge 1 ] 2>/dev/null || bad "$lab: mock desc_hv=$(field "$m" desc_hv)"; else [ "$(field "$m" desc_hv)" = 0 ] || bad "$lab: mock desc_hv=$(field "$m" desc_hv) for a device-local S"; fi
        pair_grep "$lab" 'PAIR_EXT .*why=init' | grep -q 'enabled_new=VK_EXT_descriptor_buffer' || bad "$lab: PAIR_EXT init lacks enabled_new=VK_EXT_descriptor_buffer"
        note="$note dry$d-$cs:[lists=$(field "$l" db_lists) both=$(field "$l" db_lists_both) one=$(field "$l" db_lists_one) hvstore=$(field "$l" db_hvstore) mock_hv_cbs=$(field "$m" hv_cbs)]"
      done
    done
    # (4) two cards on the mock (test-only override): clean under all (the default), and WDB_PAIR_CONFLICT=owner refused (all)
    for cs in hv dev; do
      lab=pair-db-2c-$cs
      pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=$cs WDB_PAIR_SHOW=descriptor_buffer WDB_TEST_PAIR_SHOW_TWOCARD=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" $cs
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pinit_has "$lab" show=descriptor_buffer conflict=all
      l=$(db_line "$lab")
      [ "$(field "$l" db_lists_both)" -ge $((afr_frames - 3)) ] && [ "$(field "$l" db_lists_one)" = 0 ] 2>/dev/null || bad "$lab: PAIR_EXT db_lists_both=$(field "$l" db_lists_both) db_lists_one=$(field "$l" db_lists_one)"
      note="$note 2c-$cs:[both=$(field "$l" db_lists_both) cf_both=$(field "$pair_sm" cf_both) hvstore_cbs=$(field "$pair_sm" hvstore_cbs)]"
    done
    lab=pair-db-2c-owner
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_TEST_PAIR_SHOW_TWOCARD=1 WDB_PAIR_CONFLICT=owner WDBPAIR_CONFLICT=all
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" hv
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pinit_has "$lab" conflict=all
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_CONFLICT=owner is refused with descriptor buffers' | grep -q . || bad "$lab: no PAIR_KNOB line for the refused conflict setting"
    # (5) the control: the descriptor-buffer rule off (WDB_TEST_PAIR_NO_DB_RULE=1) under owner: the host-visible store runs on both cards:
    # the mock's side_both fails (and nothing else)
    lab=pair-db-ctrl
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_TEST_PAIR_SHOW_TWOCARD=1 WDB_PAIR_CONFLICT=owner WDB_TEST_PAIR_NO_DB_RULE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf
    pair_init_is "$lab" on ok; pair_mock_ok "$lab" 1; pinit_has "$lab" conflict=owner
    local n other; n=$(grep -c '^WDBPAIR_FAIL side_both ' "$logs/$lab/stderr.txt" || true)
    other=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL side_both ' | head -3 || true)
    [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail side_both"
    [ -z "$other" ] || bad "$lab: other mock failures: $(printf '%s' "$other" | cut -c1-200)"
    [ "$(field "$(db_line "$lab")" db_hvstore)" = 0 ] || bad "$lab: PAIR_EXT db_hvstore=$(field "$(db_line "$lab")" db_hvstore) with the rule off"
    pair_grep "$lab" 'PAIR_EXT .*why=init' | grep -q 'db_rule=off_test' || bad "$lab: PAIR_EXT init lacks db_rule=off_test"
    note="$note ctrl:[side_both=$n]"
    # (6) WDB_PAIR_SPLIT=1 on the spec-6 mock (DRY, and two cards with the override): the pipeline's class rests on its SPIR-V alone (BOTH)
    lab=pair-db-split-dry
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" hv
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    lab=pair-db-split-2c
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_TEST_PAIR_SHOW_TWOCARD=1 WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" hv
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" pipe_both)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST pipe_both=$(field "$sl_l" pipe_both)"
    note="$note split-2c:[pipe_owner=$(field "$sl_l" pipe_owner) pipe_both=$(field "$sl_l" pipe_both) why_driver=$(field "$sl_l" why_driver) mock_batches=$(field "$sl_s" split_batches)]"
    # round 12b (REVIEW-L11 L11-7): the same list also draws with an IMAGE-ONLY pipeline made for descriptor buffers (OWNER): the driver
    # splits it, the mock's real split world and class checks run under descriptor buffers (pipe_owner > 0, mock split batches > 0)
    lab=pair-db-split-own
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=split WDB_PAIR_SHOW=descriptor_buffer WDB_TEST_PAIR_SHOW_TWOCARD=1 WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" pipe_owner)" -ge 1 ] && [ "$(field "$sl_l" pipe_both)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST pipe_owner=$(field "$sl_l" pipe_owner) pipe_both=$(field "$sl_l" pipe_both)"
    [ "$(field "$sl_s" split_batches)" -ge $((afr_frames - 3)) ] && [ "$(field "$sl_s" pipe_owner)" -ge 1 ] 2>/dev/null || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) pipe_owner=$(field "$sl_s" pipe_owner)"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    note="$note split-own:[pipe_owner=$(field "$sl_l" pipe_owner) split_f=$(field "$sl_l" split_f) mock_batches=$(field "$sl_s" split_batches) mock_pipe_owner=$(field "$sl_s" pipe_owner) skips=$(field "$sl_s" split_skips)]"
    # (7) XWAIT under DRY with descriptor buffers: the L3 count from them stays 0 (no image in host-visible memory lives in the scene)
    lab=pair-db-xwait
    pair_run "$lab" afr_descbuf WDB_AFR_PATTERN=ab WDB_SMOKE_DESCBUF=hv WDB_PAIR_SHOW=descriptor_buffer WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_XWAIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_descbuf; db_ok "$lab" hv
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    l=$(db_line "$lab")
    [ "$(field "$l" db_l3)" = 0 ] && [ "$(field "$l" hv_img_live)" = 0 ] || bad "$lab: PAIR_EXT db_l3=$(field "$l" db_l3) hv_img_live=$(field "$l" hv_img_live)"
    # (8) what the application sees (vulkaninfo through the layer on the mock): descriptor buffers only with the knob under DRY; the
    # default-shown extensions lavapipe offers listed without a knob
    if command -v vulkaninfo >/dev/null 2>&1; then
      local vd=$logs/pair-db-vulkaninfo; mkdir -p "$vd"
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" WDB_LOG_DIR="$vd" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair vulkaninfo >"$vd/plain.txt" 2>&1 || true
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" WDB_LOG_DIR="$vd" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair WDB_PAIR_DRY=1 WDB_PAIR_SHOW=descriptor_buffer vulkaninfo >"$vd/shown.txt" 2>&1 || true
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" vulkaninfo >"$vd/without.txt" 2>&1 || true
      to 120 "${cenv[@]}" "VK_ICD_FILENAMES=$pair_icd_json" WDB_LOG_DIR="$vd" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_BACKEND=pair WDB_PAIR_SHOW_DEFAULTS=0 vulkaninfo >"$vd/nodef.txt" 2>&1 || true
      if grep -q 'VK_EXT_descriptor_buffer' "$vd/without.txt"; then
        if grep -q 'VK_EXT_descriptor_buffer' "$vd/plain.txt"; then bad "pair-db-vulkaninfo: VK_EXT_descriptor_buffer listed without the knob"; fi
        grep -q 'VK_EXT_descriptor_buffer' "$vd/shown.txt" || bad "pair-db-vulkaninfo: VK_EXT_descriptor_buffer not listed with the knob under DRY"
        grep -qE 'descriptorBuffer +[=:] +true' "$vd/shown.txt" || bad "pair-db-vulkaninfo: descriptorBuffer not true with the knob under DRY"
        if grep -qE 'descriptorBuffer +[=:] +true' "$vd/plain.txt"; then bad "pair-db-vulkaninfo: descriptorBuffer = true without the knob"; fi
        note="$note vulkaninfo(hidden/shown)"
      else
        note="$note vulkaninfo(lavapipe lists no descriptor buffer)"; sub_warn=1
      fi
      for e in VK_AMD_shader_explicit_vertex_parameter VK_EXT_shader_float8 VK_NV_compute_shader_derivatives VK_NV_cooperative_matrix2 \
               VK_VALVE_shader_mixed_float_dot_product VK_EXT_hdr_metadata VK_KHR_maintenance11; do
        if grep -q "$e" "$vd/without.txt"; then
          grep -q "$e" "$vd/plain.txt" || bad "pair-db-vulkaninfo: the default-shown $e is not listed"
          if grep -q "$e" "$vd/nodef.txt"; then bad "pair-db-vulkaninfo: $e listed with WDB_PAIR_SHOW_DEFAULTS=0"; fi
          note="$note def:$e"
        fi
      done
    else
      note="$note vulkaninfo:absent"; sub_warn=1
    fi
    sub_note=$note
  }
  ps_split() {
    local note="" lab sp acc=1 k a n f l
    local sl=(WDB_AFR_PATTERN=ab WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1)
    # (1) afr_split: its one list a frame (a buffer-writing dispatch, timestamps, image-only draws, a readback: a conflict, on both cards
    # under `all`) runs split: one owner batch a frame, the other card skips the OWNER-class work
    lab=pair-sl-split
    pair_run "$lab" afr_split "${sl[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" spec=6 split=on split_drv=s1g1c0 split_rt=0 split_wrong=0
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" bad)" = 0 ] && [ "$(field "$sp" checked)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: $sp"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f), expected ~1 a frame"
    sl_ge "$(field "$sl_l" owner_batches_f)" 0.85 || bad "$lab: PAIR_SUBLIST owner_batches_f=$(field "$sl_l" owner_batches_f)"
    [ "$(field "$sl_l" owner_sent)" = 1 ] || bad "$lab: PAIR_SUBLIST owner_sent=$(field "$sl_l" owner_sent)"
    [ "$(field "$sl_l" pipe_owner)" -ge 1 ] && [ "$(field "$sl_l" pipe_both)" -ge 1 ] 2>/dev/null || bad "$lab: pipe_owner=$(field "$sl_l" pipe_owner) pipe_both=$(field "$sl_l" pipe_both)"
    [ "$(field "$sl_s" split_batches)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: mock split_batches=$(field "$sl_s" split_batches)"
    [ "$(field "$sl_s" split_skips)" -ge 0 ] && [ "$(field "$sl_s" cls_calls)" -ge 1 ] && [ "$(field "$sl_s" cbinfo)" -ge 1 ] 2>/dev/null || bad "$lab: mock $sl_s"
    # (round 11: the list of frame 1 runs whole by the pool rule's age test: its timestamp pool was first seen in frame 0; at most 2)
    [ "$(field "$sl_s" split_missed)" -le 2 ] 2>/dev/null || bad "$lab: mock split_missed=$(field "$sl_s" split_missed) (a list the driver split sent whole)"
    # round 11 (R11-F9): the scene's modules answered by the mock's own write list (not the shared reflection), and the two agree
    [ "$(field "$sl_s" refl_list)" -ge 3 ] 2>/dev/null || bad "$lab: mock refl_list=$(field "$sl_s" refl_list) (the scene's modules not in the mock's write list)"
    # round 11 (R11-F1): the timestamp pool is first used split two frames after it is first seen (the age rule): at most frames 0-1 whole
    [ "$(field "$sl_l" why_qpool)" -le 2 ] 2>/dev/null && [ "$(field "$sl_l" qp_mix)" = 0 ] && [ "$(field "$sl_l" qp_stop)" = 0 ] || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) qp_mix=$(field "$sl_l" qp_mix) qp_stop=$(field "$sl_l" qp_stop)"
    # round 12b (REVIEW-L11 L11-2): the pool's whole touches of frames 0-1 are ordered before its first split use (a completion signal per
    # call, a wait in front of the first split call); the mock's split_qmix (by order) is 0 in sl_clean above
    # (the host usually saw the value reached already on lavapipe: qp_done, no wait; the mock counts what the host saw as ordered)
    [ "$(field "$sl_l" qp_pend)" -ge 1 ] && [ "$(field "$sl_l" qp_sigs)" -ge 1 ] && [ $(( $(field "$sl_l" qp_wait) + $(field "$sl_l" qp_done) )) -ge 1 ] && [ "$(field "$sl_l" qp_nosem)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_pend=$(field "$sl_l" qp_pend) qp_sigs=$(field "$sl_l" qp_sigs) qp_wait=$(field "$sl_l" qp_wait) qp_done=$(field "$sl_l" qp_done) qp_nosem=$(field "$sl_l" qp_nosem) (the order was not made)"
    note="split:[qp_pend=$(field "$sl_l" qp_pend) qp_sigs=$(field "$sl_l" qp_sigs) qp_wait=$(field "$sl_l" qp_wait) qp_done=$(field "$sl_l" qp_done) refl_list=$(field "$sl_s" refl_list) refl_only=$(field "$sl_s" refl_only) why_qpool=$(field "$sl_l" why_qpool) missed=$(field "$sl_s" split_missed) split_f=$(field "$sl_l" split_f) owner_work_f=$(field "$sl_l" owner_work_f) both_work_f=$(field "$sl_l" both_work_f) owner_writes_f=$(field "$sl_l" owner_writes_f) cls_calls_f=$(field "$sl_l" cls_calls_f) mock_batches=$(field "$sl_s" split_batches) skips=$(field "$sl_s" split_skips)]"
    # round 12b: (1b) the same with the wait path forced (WDB_TEST_PAIR_QP_NOPRUNE=1: every split use waits on the GPU for the completion
    # value of the pool's whole touches): the mock's order check (split_qmix) clean through the wait batch alone
    lab=pair-sl-split-wait
    pair_run "$lab" afr_split "${sl[@]}" WDB_TEST_PAIR_QP_NOPRUNE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" qp_wait)" -ge $((afr_frames - 3)) ] && [ "$(field "$sl_l" qp_done)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_wait=$(field "$sl_l" qp_wait) qp_done=$(field "$sl_l" qp_done)"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    note="$note wait:[qp_wait=$(field "$sl_l" qp_wait) drv_wait=$(field "$(pair_grep "$lab" 'PAIR_STATS .*why=destroy' | tail -1)" drv_wait)]"
    # (2) with the occlusion query around a BOTH and an OWNER draw: still split (occlusion queries are split by the driver)
    lab=pair-sl-query
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QUERY=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    note="$note query:[split_f=$(field "$sl_l" split_f)]"
    # (3) structures (ray tracing shown): not split by default (stage 2: why_accel); with WDB_PAIR_SPLIT_RT=1 split, the update BOTH, the ray
    # query and the trace OWNER: in the split world no card reads a structure it did not build
    lab=pair-sl-accel
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1
    if grep -q '^SMOKE scenario=afr_split result=skip' "$logs/$lab/stdout.txt"; then
      acc=0; sub_warn=1; bad "$lab: afr_split with structures skipped on this lavapipe"
    else
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
      [ "$(field "$sl_l" why_accel)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_accel=$(field "$sl_l" why_accel) (structure lists must stay whole)"
      [ "$(field "$sl_s" split_batches)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) without WDB_PAIR_SPLIT_RT"
      lab=pair-sl-accel-rt
      pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_PAIR_SPLIT_RT=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
      pinit_has "$lab" split_rt=1
      sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
      [ "$(field "$sl_g" as_reads)" -gt 0 ] 2>/dev/null || bad "$lab: the split world read no structure (as_reads=$(field "$sl_g" as_reads))"
      note="$note accel:[whole=$(field "$(sl_line pair-sl-accel)" why_accel) rt_split_f=$(field "$sl_l" split_f) as_reads=$(field "$sl_g" as_reads) skips=$(field "$sl_s" split_skips)]"
    fi
    # (4) the other scenes: clean
    local afr_smoke_extra=(--gl-tex on --gl-upload-every 2)
    lab=pair-sl-gamelike; pair_run "$lab" afr_gamelike "${sl[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    note="$note gamelike:[both_f=$(field "$sl_l" both_lists_f) split_f=$(field "$sl_l" split_f) driver=$(field "$sl_l" why_driver) reasons=$(field "$sl_l" reasons) batches=$(field "$sl_s" split_batches)]"
    afr_smoke_extra=()
    lab=pair-sl-vkd3d; pair_run "$lab" afr_vkd3d "${sl[@]}" WDB_PAIR_SHADOW=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"; pair_sync_ok "$lab"
    note="$note vkd3d:[both_f=$(field "$sl_l" both_lists_f) split_f=$(field "$sl_l" split_f) unanchored=$(field "$sl_l" why_unanchored) batches=$(field "$sl_s" split_batches)]"
    if [ "$acc" = 1 ]; then
      lab=pair-sl-afr-accel; pair_run "$lab" afr_accel "${sl[@]}" WDB_PAIR_RT=1 WDB_SMOKE_ACCEL=1 WDB_SMOKE_ACCEL_QUERY=1 WDB_PAIR_SPLIT_RT=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_accel; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
      note="$note afr_accel:[split_f=$(field "$sl_l" split_f) reasons=$(field "$sl_l" reasons) as_reads=$(field "$sl_g" as_reads)]"
    fi
    # (5) the control: every class handed over inverted: a buffer-writing command handed OWNER must fail
    lab=pair-sl-wrong
    pair_run "$lab" afr_split "${sl[@]}" WDB_TEST_PAIR_SPLIT_WRONGCLASS=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split
    pair_mock_ok "$lab" 1
    pair_init_is "$lab" on ok; pinit_has "$lab" split_wrong=1
    a=""
    for k in seg_bufw_owner seg_side_both; do  # (seg_bufw_owner required; seg_side_both reported: an inverted OWNER is the default BOTH,
      local n; n=$(grep -c "^WDBPAIR_FAIL $k " "$logs/$lab/stderr.txt" || true)  # so a list may get no class call at all)
      [ "$k" = seg_side_both ] || [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail $k"
      a="$a $k=$n"
    done
    note="$note control:[${a# }]"
    # (6) no split support reported: no class call, no owner; one PAIR_KNOB line
    lab=pair-sl-unsup
    pair_run "$lab" afr_split "${sl[@]}" WDBPAIR_SPLIT_UNSUP=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" split=unsupported split_drv=s0g0c0
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_SPLIT=1 is not used' | grep -q . || bad "$lab: no PAIR_KNOB line"
    sl_s=$(sl_sm "$lab")
    for k in cls_calls pipe_cls cbinfo split_batches; do [ "$(field "$sl_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_s" $k)"; done
    # (7) a spec-5 driver: never used
    lab=pair-sl-spec5
    pair_run "$lab" afr_split WDB_AFR_PATTERN=ab WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=5
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" spec=5 split=old_spec split_drv=-
    # (8) the driver splits nothing (WDBPAIR_SPLIT_NOT=7): every list placed on both cards runs whole, no owner, counted why_driver
    lab=pair-sl-notsplit
    pair_run "$lab" afr_split "${sl[@]}" WDBPAIR_SPLIT_NOT=7
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_s" split_batches)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches)"
    [ "$(field "$sl_l" why_driver)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_driver=$(field "$sl_l" why_driver)"
    [ "$(field "$sl_l" reasons | awk -F, '{ print $7 + 0 }')" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST reasons=$(field "$sl_l" reasons), expected reason 7 (the 7th) for every list"
    [ "$(field "$sl_l" drv_split_f)" = 0.00 ] || bad "$lab: PAIR_SUBLIST drv_split_f=$(field "$sl_l" drv_split_f)"
    note="$note notsplit:[driver=$(field "$sl_l" why_driver)]"
    # (9) DRY=1: classes handed (the driver would predicate with 1 on card A), the split counted, no owner sent, every batch on card A
    lab=pair-sl-dry
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" split=on_dry
    [ "$(field "$sl_l" owner_sent)" = 0 ] || bad "$lab: owner_sent=$(field "$sl_l" owner_sent)"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f) (counted as planned)"
    for k in split_batches split_onecard; do [ "$(field "$sl_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_s" $k) under DRY"; done
    [ "$(field "$sl_s" cls_calls)" -ge 1 ] 2>/dev/null || bad "$lab: no class call under DRY"
    note="$note dry:[split_f=$(field "$sl_l" split_f)]"
    # (10) the knob off (the default) on the spec-6 mock: nothing of round 10 (no class call, no answer read, no owner, no PAIR_SUBLIST line)
    lab=pair-sl-off
    pair_run "$lab" afr_split WDB_AFR_PATTERN=ab WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" split=off
    sl_s=$(sl_sm "$lab")
    for k in cls_calls pipe_cls cbinfo split_batches; do [ "$(field "$sl_s" $k)" = 0 ] || bad "$lab: mock $k=$(field "$sl_s" $k) with the knob off"; done
    if pair_grep "$lab" 'PAIR_SUBLIST ' | grep -q .; then bad "$lab: a PAIR_SUBLIST line with the knob off"; fi
    # round 11 (REVIEW11 R11-F1): one class per query pool across lists. (11) a list run WHOLE on both cards (a WAIT query copy) resets the
    # timestamp slots the split list then resets and writes OWNER-only, every frame from frame 1: the pool is marked at that list's
    # vkEndCommandBuffer, so the split list is kept whole (why_qpool) and the mock's split_qmix stays 0
    lab=pair-sl-qmix
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" qmix_lists)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: the scene made no whole list: $sp"
    [ "$(field "$sl_l" why_qpool)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) (the split list must stay whole)"
    [ "$(field "$sl_l" why_gpuwait)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_gpuwait=$(field "$sl_l" why_gpuwait)"
    [ "$(field "$sl_l" qp_taint_end)" -ge 1 ] && [ "$(field "$sl_l" qp_mix)" = 0 ] && [ "$(field "$sl_l" qp_stop)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_taint_end=$(field "$sl_l" qp_taint_end) qp_mix=$(field "$sl_l" qp_mix) qp_stop=$(field "$sl_l" qp_stop)"
    [ "$(field "$sl_s" split_batches)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) (a list on the marked pool sent split)"
    [ "$(field "$sl_s" qp_whole)" -ge 1 ] 2>/dev/null || bad "$lab: mock qp_whole=$(field "$sl_s" qp_whole) (the whole list was not seen)"
    note="$note qmix:[why_qpool=$(field "$sl_l" why_qpool) taint_end=$(field "$sl_l" qp_taint_end) taint_sub=$(field "$sl_l" qp_taint_sub) whole_lists=$(field "$sl_l" qp_whole_lists) mock_qp_whole=$(field "$sl_s" qp_whole)]"
    # (12) its control: the pool rule off (WDB_TEST_PAIR_NO_QPOOL_RULE=1, the layer before round 11): the split list runs split, the mock
    # fails split_qmix (and nothing else)
    lab=pair-sl-qmix-ctrl
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=1 WDB_TEST_PAIR_NO_QPOOL_RULE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL split_qmix ' "$logs/$lab/stderr.txt" || true)
    a=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL split_qmix ' | head -3 || true)
    [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail split_qmix"
    [ -z "$a" ] || bad "$lab: other mock failures: $(printf '%s' "$a" | cut -c1-200)"
    note="$note qmix_ctrl:[split_qmix=$n]"
    # (13) the whole list appears only from frame frames/2 (the pool already used split): the layer cannot keep the earlier lists whole;
    # the whole list runs on card A alone and pair mode stops (PAIR_FATAL reason=query_mix route=a); every mock failure, if any, is in the
    # stopping call, and none is split_qmix
    lab=pair-sl-qmix-late
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=late
    [ "$afr_rc" -ne 0 ] || grep -q 'result=fail' "$logs/$lab/stdout.txt" || bad "$lab: the program did not fail after PAIR_FATAL"
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = query_mix ] && [ "$(field "$l" route)" = a ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-200)' (expected reason=query_mix route=a)"
    n=$(field "$l" submit)
    pair_mock_ok "$lab" 1
    f=$(grep '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -vc " submit=$n " || true)
    [ "${f:-0}" = 0 ] || { grep '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v " submit=$n " | head -3 | cut -c1-200; bad "$lab: $f mock failures outside the stopping call (submit $n)"; }
    [ "$(grep -c '^WDBPAIR_FAIL split_qmix ' "$logs/$lab/stderr.txt" || true)" = 0 ] || bad "$lab: split_qmix failed (the whole list reached both cards)"
    a=$(sl_line "$lab")
    [ "$(field "$a" qp_stop)" -ge 1 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_stop=$(field "$a" qp_stop)"
    note="$note qmix_late:[reason=$(field "$l" reason) frame=$(field "$l" frame) qp_split_pools=$(field "$a" qp_split_pools) qp_stop=$(field "$a" qp_stop)]"
    # (14) the same under DRY=1: counted (qp_mix), never stopped
    lab=pair-sl-qmix-late-dry
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=late WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    if pair_grep "$lab" 'PAIR_FATAL ' | grep -q .; then bad "$lab: PAIR_FATAL under DRY"; fi
    [ "$(field "$sl_l" qp_mix)" -ge 1 ] && [ "$(field "$sl_l" qp_stop)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_mix=$(field "$sl_l" qp_mix) qp_stop=$(field "$sl_l" qp_stop)"
    note="$note qmix_late_dry:[qp_mix=$(field "$sl_l" qp_mix) why_qpool=$(field "$sl_l" why_qpool)]"
    # round 12b (REVIEW-L11 L11-1): (15) the reviewer's case: from frame 2 a list kept whole only because its other pool X is marked (X:
    # a WAIT copy in Loading) resets the frame pool Y's slots in front of the split list: it now marks Y, so the split list stays whole
    lab=pair-sl-taint
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=taint
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" qmix)" = taint ] && [ "$(field "$sp" qmix_lists)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: the scene made no whole list: $sp"
    [ "$(field "$sl_l" qp_taint_qp)" -ge 1 ] && [ "$(field "$sl_l" qp_mix)" = 0 ] && [ "$(field "$sl_l" qp_stop)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_taint_qp=$(field "$sl_l" qp_taint_qp) qp_mix=$(field "$sl_l" qp_mix) qp_stop=$(field "$sl_l" qp_stop)"
    [ "$(field "$sl_l" why_qpool)" -ge $((2 * afr_frames - 6)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) (both lists of every frame must stay whole)"
    [ "$(field "$sl_s" split_batches)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) (a list on the marked pool sent split)"
    [ "$(field "$sl_s" qp_could)" -ge 1 ] 2>/dev/null || bad "$lab: mock qp_could=$(field "$sl_s" qp_could) (the held-back whole list was not seen)"
    note="$note taint:[why_qpool=$(field "$sl_l" why_qpool) taint_qp=$(field "$sl_l" qp_taint_qp) taint_sub=$(field "$sl_l" qp_taint_sub) mock_could=$(field "$sl_s" qp_could)]"
    # (16) its control: round 11's rule exactly (WDB_TEST_PAIR_QP_ROUND11=1): Y stays unmarked, the list behind it runs split beside the
    # whole one: the mock fails split_qmix; the layer's own stop comes one frame late (PAIR_FATAL reason=query_mix)
    lab=pair-sl-taint-ctrl
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=taint WDB_TEST_PAIR_QP_ROUND11=1
    pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL split_qmix ' "$logs/$lab/stderr.txt" || true)
    a=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL split_qmix ' | head -3 || true)
    [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail split_qmix"
    l=$(pair_grep "$lab" 'PAIR_FATAL ' | head -1)
    [ "$(field "$l" reason)" = query_mix ] || bad "$lab: PAIR_FATAL '$(printf '%s' "$l" | cut -c1-160)' (expected the layer's late stop, reason=query_mix)"
    # every other mock failure is in the stopping call (card A alone from there)
    f=$(grep '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL split_qmix ' | grep -vc " submit=$(field "$l" submit) " || true)
    [ "${f:-0}" = 0 ] || bad "$lab: $f mock failures other than split_qmix outside the stopping call"
    note="$note taint_ctrl:[split_qmix=$n fatal=$(field "$l" reason)@$(field "$l" frame) other_in_stop=$(printf '%s' "$a" | awk '{print $2}' | sort -u | tr '\n' ',')]"
    # (17) plain afr_split under the same control: the frame-1 whole list (the age rule) is not ordered before the frame-2 split use: the mock
    # fails split_qmix by order (round 11's stated residual, L11-2), and nothing else
    lab=pair-sl-order-ctrl
    pair_run "$lab" afr_split "${sl[@]}" WDB_TEST_PAIR_QP_ROUND11=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL split_qmix ' "$logs/$lab/stderr.txt" || true)
    a=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v '^WDBPAIR_FAIL split_qmix ' | head -3 || true)
    [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail split_qmix (by order)"
    [ -z "$a" ] || bad "$lab: other mock failures: $(printf '%s' "$a" | cut -c1-200)"
    [ "$(field "$(sl_sm "$lab")" qp_unordered)" -ge 1 ] 2>/dev/null || bad "$lab: mock qp_unordered=$(field "$(sl_sm "$lab")" qp_unordered)"
    note="$note order_ctrl:[split_qmix=$n]"
    # (18) the reviewer's case under DRY=1: the same marks, nothing sent with an owner, the planned waits counted
    lab=pair-sl-taint-dry
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_QMIX=taint WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" qp_taint_qp)" -ge 1 ] && [ "$(field "$sl_l" qp_mix)" = 0 ] && [ "$(field "$sl_l" qp_sigs)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_taint_qp=$(field "$sl_l" qp_taint_qp) qp_mix=$(field "$sl_l" qp_mix) qp_sigs=$(field "$sl_l" qp_sigs)"
    lab=pair-sl-dry-order
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" qp_wait)" -ge 1 ] && [ "$(field "$sl_l" qp_sigs)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_wait=$(field "$sl_l" qp_wait) qp_sigs=$(field "$sl_l" qp_sigs) (DRY: the waits planned, nothing sent)"
    note="$note dry_order:[qp_wait=$(field "$sl_l" qp_wait)]"
    # round 12b (REVIEW-L11 L11-9): (19) a host-visible attachment and a host-visible storage image bound, with WDB_PAIR_XWAIT=1: the L3
    # counter fires for every frame list (both cards or card A), two cards on the mock, split
    lab=pair-sl-hvimg
    pair_run "$lab" afr_split "${sl[@]}" WDB_SMOKE_SPLIT_HVIMG=1 WDB_PAIR_XWAIT=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" hvimg)" = 1 ] || bad "$lab: the scene did not use host-visible images: $sp"
    l=$(pair_grep "$lab" 'PAIR_XWAIT .*why=destroy' | tail -1)
    [ "$(field "$l" l3_hv_img)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_XWAIT l3_hv_img=$(field "$l" l3_hv_img) (expected about one a frame)"
    note="$note hvimg:[l3_hv_img=$(field "$l" l3_hv_img) split_f=$(field "$sl_l" split_f)]"
    sub_note="$note unsup spec5 off"
  }
  # 41.17 (round 13, M9-SPLIT.md 13): PAIR_SPLITTIME (GPUTIME's stamps by the split decision, DRY); WDB_PAIR_QP_TS=1 (timestamp-only
  # pools BOTH-class in split lists, out of the pool rule) with the mock's class-aware pool checks; its negative controls
  # (WDB_TEST_PAIR_QP_TS=any / half / occ); the new PAIR_INIT fields (qp_ts qp_test qp_tl qp_noprune) and PAIR_SUBLIST fields.
  st_line() { pair_grep "$1" 'PAIR_SPLITTIME .*why=total' | tail -1; }
  st_part() { printf '%s' "$(field "$1" "$2")" | cut -d/ -f"$3"; }  # <line> <reason> <1 ms_f | 2 lists_f | 3 skip_est>
  qt_ctrl() {  # <label> <required failure> [allowed other failure]: the mock failed the required check, and nothing else
    local lab=$1 need=$2 allow=${3:-} n o
    pair_mock_ok "$lab" 1
    n=$(grep -c "^WDBPAIR_FAIL $need " "$logs/$lab/stderr.txt" || true)
    o=$(grep -h '^WDBPAIR_FAIL ' "$logs/$lab/stderr.txt" | grep -v "^WDBPAIR_FAIL $need " | { if [ -n "$allow" ]; then grep -v "^WDBPAIR_FAIL $allow " || true; else cat; fi; } | head -3)
    [ "${n:-0}" -ge 1 ] || bad "$lab: the control did not fail $need"
    [ -z "$o" ] || bad "$lab: other mock failures: $(printf '%s' "$o" | cut -c1-200)"
    qt_n=$n
  }
  ps_qpts() {
    local note="" lab l t sp a
    local sl=(WDB_AFR_PATTERN=ab WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1)
    local dry=(WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_DIAG_GPUTIME=1)
    # (1) PAIR_SPLITTIME, DRY, plain afr_split: the one list a frame splits; its stamped time is in split_ms_f; the new PAIR_INIT fields
    lab=pair-13-time
    pair_run "$lab" afr_split "${sl[@]}" "${dry[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" split=on_dry qp_ts=0 qp_test=- qp_tl=1 qp_noprune=0
    t=$(st_line "$lab")
    [ -n "$t" ] || bad "$lab: no PAIR_SPLITTIME why=total line"
    sl_ge "$(field "$t" split_n_f)" 0.85 || bad "$lab: PAIR_SPLITTIME split_n_f=$(field "$t" split_n_f) (PAIR_SUBLIST split_f=$(field "$sl_l" split_f))"
    sl_ge "$(field "$t" ms_f)" 0.001 || bad "$lab: PAIR_SPLITTIME ms_f=$(field "$t" ms_f) (nothing stamped?)"
    [ "$(field "$t" none_ms_f)" = 0.000 ] || bad "$lab: PAIR_SPLITTIME none_ms_f=$(field "$t" none_ms_f) (a list without a decision)"
    for k in split_ms_f whole_ms_f both_ms_f one_ms_f loading_ms_f split_skip_est_ms_f ts_would_ms_f qpool driver unanchored; do [ -n "$(field "$t" $k)" ] || bad "$lab: PAIR_SPLITTIME lacks $k="; done
    for k in qp_ts qp_ts_split qp_ts_would qp_xq qp_unsent qp_xcard; do [ -n "$(field "$sl_l" $k)" ] || bad "$lab: PAIR_SUBLIST lacks $k="; done
    note="time:[split=$(field "$t" split_ms_f)/$(field "$t" split_n_f) whole=$(field "$t" whole_ms_f)/$(field "$t" whole_n_f) skip_est=$(field "$t" split_skip_est_ms_f) lists=$(field "$t" lists)]"
    # (2) the same with the whole WAIT-copy list in front (WDB_SMOKE_SPLIT_QMIX=1): the split list is held by the pool rule only through
    # the timestamp pool (ts_would), the whole list by its GPU wait; the time line's per-reason counts match PAIR_SUBLIST's
    lab=pair-13-time-qmix
    pair_run "$lab" afr_split "${sl[@]}" "${dry[@]}" WDB_SMOKE_SPLIT_QMIX=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    t=$(st_line "$lab")
    sl_ge "$(st_part "$t" qpool 2)" 0.85 && sl_ge "$(st_part "$t" gpuwait 2)" 0.85 || bad "$lab: PAIR_SPLITTIME qpool=$(field "$t" qpool) gpuwait=$(field "$t" gpuwait)"
    sl_ge "$(field "$t" ts_would_n_f)" 0.85 || bad "$lab: PAIR_SPLITTIME ts_would_n_f=$(field "$t" ts_would_n_f)"
    [ "$(field "$sl_l" qp_ts_would)" -ge $((afr_frames - 4)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST qp_ts_would=$(field "$sl_l" qp_ts_would)"
    a=$(awk -v n="$(st_part "$t" qpool 2)" -v f="$(field "$t" frames)" -v w="$(field "$sl_l" why_qpool)" 'BEGIN { d = n * f - w; if (d < 0) d = -d; print (d <= 3) ? 1 : 0 }')
    [ "$a" = 1 ] || bad "$lab: PAIR_SPLITTIME qpool lists ($(field "$t" qpool) x $(field "$t" frames) frames) differ from PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) by more than 3"
    note="$note time_qmix:[qpool=$(field "$t" qpool) gpuwait=$(field "$t" gpuwait) ts_would=$(field "$t" ts_would_ms_f)/$(field "$t" ts_would_n_f) why_qpool=$(field "$sl_l" why_qpool)]"
    # (3) WDB_PAIR_QP_TS=1, two cards on the mock, QMIX=1: the split list's only pool is the timestamp pool, BOTH-class: it splits beside the
    # whole list that copies and resets the same pool; the mock (class-aware: BOTH-class uses are whole touches) finds nothing
    lab=pair-13-ts-qmix
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1 WDB_SMOKE_SPLIT_QMIX=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" split=on qp_ts=1 qp_test=-
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    [ "$(field "$sl_l" why_qpool)" = 0 ] && [ "$(field "$sl_l" qp_ts_split)" -ge $((afr_frames - 3)) ] && [ "$(field "$sl_l" qp_mix)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) qp_ts_split=$(field "$sl_l" qp_ts_split) qp_mix=$(field "$sl_l" qp_mix)"
    [ "$(field "$sl_l" why_gpuwait)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_gpuwait=$(field "$sl_l" why_gpuwait) (the WAIT-copy list stays whole)"
    [ "$(field "$sl_s" split_batches)" -ge $((afr_frames - 3)) ] && [ "$(field "$sl_s" qp_bc)" -ge $((afr_frames - 3)) ] 2>/dev/null || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) qp_bc=$(field "$sl_s" qp_bc)"
    note="$note ts_qmix:[split_f=$(field "$sl_l" split_f) qp_ts_split=$(field "$sl_l" qp_ts_split) mock_batches=$(field "$sl_s" split_batches) mock_qp_bc=$(field "$sl_s" qp_bc) mock_qp_whole=$(field "$sl_s" qp_whole)]"
    # (4) WDB_PAIR_QP_TS=1, plain afr_split: no age test and no pending touch for the timestamp pool (frame 1 splits too)
    lab=pair-13-ts
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    [ "$(field "$sl_l" why_qpool)" = 0 ] && [ "$(field "$sl_l" qp_pend)" = 0 ] && [ "$(field "$sl_l" qp_sigs)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) qp_pend=$(field "$sl_l" qp_pend) qp_sigs=$(field "$sl_l" qp_sigs)"
    [ "$(field "$sl_s" split_missed)" -le 1 ] 2>/dev/null || bad "$lab: mock split_missed=$(field "$sl_s" split_missed)"
    sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
    [ "$(field "$sp" bad)" = 0 ] || bad "$lab: $sp"
    note="$note ts:[split_f=$(field "$sl_l" split_f) missed=$(field "$sl_s" split_missed) qp_ts_split=$(field "$sl_l" qp_ts_split)]"
    # (5) the mixed list (WDB_SMOKE_SPLIT_QMIX=occ): a timestamp pool AND an occlusion pool a whole list copies WITH WAIT and resets: the
    # occlusion pool stays under the rule, so the list stays whole with the knob as without it; the mock clean
    for a in 0 1; do
      lab=pair-13-occmix-$a
      pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=$a WDB_SMOKE_SPLIT_QMIX=occ
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
      sp=$(grep -h '^AFR_SPLIT ' "$logs/$lab/stdout.txt" | tail -1)
      [ "$(field "$sp" qmix)" = occ ] && [ "$(field "$sp" qmix_lists)" -ge $((afr_frames - 2)) ] 2>/dev/null || bad "$lab: the scene made no whole list: $sp"
      [ "$(field "$sl_l" why_qpool)" -ge $((afr_frames - 3)) ] && [ "$(field "$sl_l" qp_ts_split)" = 0 ] 2>/dev/null || bad "$lab: PAIR_SUBLIST why_qpool=$(field "$sl_l" why_qpool) qp_ts_split=$(field "$sl_l" qp_ts_split) (the occlusion pool must hold the list)"
      [ "$(field "$sl_s" split_batches)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches)"
      note="$note occmix$a:[why_qpool=$(field "$sl_l" why_qpool) ts_would=$(field "$sl_l" qp_ts_would)]"
    done
    # (6) control any: every pool left out of the rule: the mixed list splits with its OWNER-class occlusion query beside the whole list:
    # the mock fails split_qmix (and nothing else)
    lab=pair-13-ctrl-any
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1 WDB_TEST_PAIR_QP_TS=any WDB_SMOKE_SPLIT_QMIX=occ
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pinit_has "$lab" qp_ts=1 qp_test=any
    qt_ctrl "$lab" split_qmix
    note="$note ctrl_any:[split_qmix=$qt_n]"
    # (7) control half: only the timestamp write BOTH, its reset OWNER, in the same split list: two classes on one pool: split_qmix
    lab=pair-13-ctrl-half
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1 WDB_TEST_PAIR_QP_TS=half
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pinit_has "$lab" qp_test=half
    qt_ctrl "$lab" split_qmix
    note="$note ctrl_half:[split_qmix=$qt_n]"
    # (8) control occ: every query command BOTH: the occlusion query around an OWNER draw in a split list: split_qocc (seg_side_both, the
    # stage-0 check that a one-writer result is OWNER, also fires: allowed)
    lab=pair-13-ctrl-occ
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1 WDB_TEST_PAIR_QP_TS=occ WDB_SMOKE_SPLIT_QUERY=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pinit_has "$lab" qp_test=occ
    qt_ctrl "$lab" split_qocc seg_side_both
    note="$note ctrl_occ:[split_qocc=$qt_n]"
    # (9) the occlusion query with the knob and no control: it stays OWNER (the list splits as in 41.15 (2)); the mock clean
    lab=pair-13-ts-query
    pair_run "$lab" afr_split "${sl[@]}" WDB_PAIR_QP_TS=1 WDB_SMOKE_SPLIT_QUERY=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    sl_ge "$(field "$sl_l" split_f)" 0.85 || bad "$lab: PAIR_SUBLIST split_f=$(field "$sl_l" split_f)"
    note="$note ts_query:[split_f=$(field "$sl_l" split_f) why_qpool=$(field "$sl_l" why_qpool)]"
    # (10) DRY with the knob and the time line: the split list's time moves from qpool to split (ts_split), nothing sent with an owner
    lab=pair-13-ts-dry
    pair_run "$lab" afr_split "${sl[@]}" "${dry[@]}" WDB_PAIR_QP_TS=1 WDB_SMOKE_SPLIT_QMIX=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" split=on_dry qp_ts=1
    t=$(st_line "$lab")
    sl_ge "$(field "$t" split_n_f)" 0.85 && sl_ge "$(field "$t" ts_split_n_f)" 0.85 || bad "$lab: PAIR_SPLITTIME split_n_f=$(field "$t" split_n_f) ts_split_n_f=$(field "$t" ts_split_n_f)"
    [ "$(st_part "$t" qpool 2)" = 0.00 ] && [ "$(field "$t" ts_would_n_f)" = 0.00 ] || bad "$lab: PAIR_SPLITTIME qpool=$(field "$t" qpool) ts_would_n_f=$(field "$t" ts_would_n_f)"
    [ "$(field "$sl_s" split_batches)" = 0 ] && [ "$(field "$sl_l" owner_sent)" = 0 ] || bad "$lab: mock split_batches=$(field "$sl_s" split_batches) owner_sent=$(field "$sl_l" owner_sent)"
    note="$note ts_dry:[split=$(field "$t" split_ms_f)/$(field "$t" split_n_f) ts_split=$(field "$t" ts_split_ms_f)]"
    # (11) L12-6: the test knob is printed; L12-2 / L12-3 counters are 0 on one queue
    lab=pair-13-noprune
    pair_run "$lab" afr_split "${sl[@]}" WDB_TEST_PAIR_QP_NOPRUNE=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_split; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" qp_noprune=1 qp_ts=0
    for k in qp_xq qp_unsent qp_xcard; do [ "$(field "$sl_l" $k)" = 0 ] || bad "$lab: PAIR_SUBLIST $k=$(field "$sl_l" $k) on one queue"; done
    sub_note="$note"
  }
  # 41.18 (round 14, M14-GPUWAIT.md): WDB_PAIR_GPUWAIT_B. afr_xwait's query case is the game's shape: queue 1 writes a timestamp in frame
  # k (on that frame's card), frame k + 1's queue-0 list WAIT-copies it into a readback buffer (on the other card); with the shadow plan's
  # per-card waits nothing orders card A's copy after card B's write. The mock's GPU-wait model (always on): knob off, card A blocks on
  # card B's write (gw_block_ab > 0) and nothing fails; knob on, the copy list of every card-A frame runs on card B with its twin on card
  # A (gw_moved_ok > 0, no wrong_card), card A never blocks (gw_block_ab = 0), card B's copy of card-A-written slots is ordered by the
  # implicit wait (gw_implicit_ba); afr_vkd3d / afr_gamelike / DRY clean with the knob; with the stall model the off run's sleeps.
  gw_sm() { grep -h '^WDBPAIR_GW_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  gwb_line() { pair_grep "$1" 'PAIR_GWB .*why=destroy' | tail -1; }
  ps_gwb() {
    local note="" lab g m
    local q=(WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_SMOKE_XWAIT=query)
    lab=pair-14-gw-off
    pair_run "$lab" afr_xwait "${q[@]}" WDB_PAIR_DIAG_PIPE=1
    if grep -q '^SMOKE scenario=afr_xwait result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: skipped: $(grep -h '^SMOKE scenario=afr_xwait' "$logs/$lab/stdout.txt" | cut -c1-200)"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" gw_b=0
    g=$(gw_sm "$lab"); m=$(gwb_line "$lab")
    [ -n "$g" ] || bad "$lab: no WDBPAIR_GW_SUMMARY"
    [ "$(field "$g" gw_block_ab)" -gt 0 ] 2>/dev/null || bad "$lab: knob off: card A never blocked on card B's write (gw_block_ab=$(field "$g" gw_block_ab)): the scene does not show the wait"
    [ "$(field "$m" would)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_GWB would=$(field "$m" would) (no movable list counted)"
    [ "$(field "$m" moved)" = 0 ] || bad "$lab: PAIR_GWB moved=$(field "$m" moved) with the knob off"
    note="$note off:[$(printf '%s' "$g" | cut -d' ' -f2-) gwb lists=$(field "$m" lists) would=$(field "$m" would) b_own=$(field "$m" b_own)]"
    lab=pair-14-gw-on
    pair_run "$lab" afr_xwait "${q[@]}" WDB_PAIR_GPUWAIT_B=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" gw_b=1
    g=$(gw_sm "$lab"); m=$(gwb_line "$lab")
    [ "$(field "$g" gw_b)" = 1 ] || bad "$lab: the mock did not read WDB_PAIR_GPUWAIT_B: '$g'"
    [ "$(field "$g" gw_block_ab)" = 0 ] || bad "$lab: knob on: card A still blocked on card B (gw_block_ab=$(field "$g" gw_block_ab))"
    [ "$(field "$g" gw_moved_ok)" -gt 0 ] 2>/dev/null || bad "$lab: no moved list on card B (gw_moved_ok=$(field "$g" gw_moved_ok))"
    [ "$(field "$m" moved)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_GWB moved=$(field "$m" moved)"
    [ "$(field "$m" would)" = 0 ] || bad "$lab: PAIR_GWB would=$(field "$m" would) with the knob on"
    note="$note on:[$(printf '%s' "$g" | cut -d' ' -f2-) gwb moved=$(field "$m" moved) b_own=$(field "$m" b_own)]"
    # the stall model: the off run's card-A batches sleep 2 ms per block, the on run's none
    lab=pair-14-gw-stall-off
    pair_run "$lab" afr_xwait "${q[@]}" WDBPAIR_GW_STALL_US=2000
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_mock_ok "$lab"
    g=$(gw_sm "$lab")
    [ "$(field "$g" stall_us)" -gt 0 ] 2>/dev/null || bad "$lab: stall_us=$(field "$g" stall_us)"
    note="$note stall_off_us=$(field "$g" stall_us)"
    lab=pair-14-gw-stall-on
    pair_run "$lab" afr_xwait "${q[@]}" WDBPAIR_GW_STALL_US=2000 WDB_PAIR_GPUWAIT_B=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_mock_ok "$lab"
    g=$(gw_sm "$lab")
    [ "$(field "$g" stall_us)" = 0 ] || bad "$lab: stall_us=$(field "$g" stall_us) with the knob on"
    # other scenes with the knob: clean, unchanged shape
    for sc in afr_vkd3d afr_gamelike; do
      lab=pair-14-gw-$sc
      pair_run "$lab" $sc WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_GPUWAIT_B=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $sc; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      note="$note $sc:[$(printf '%s' "$(gw_sm "$lab")" | cut -d' ' -f3-) moved=$(field "$(gwb_line "$lab")" moved)]"
    done
    # DRY with the knob: planned and counted, every batch on card A
    lab=pair-14-gw-dry
    pair_run "$lab" afr_xwait "${q[@]}" WDB_PAIR_GPUWAIT_B=1 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_xwait; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    m=$(gwb_line "$lab")
    [ "$(field "$m" moved)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_GWB moved=$(field "$m" moved) under DRY (counted as planned)"
    note="$note dry:[moved=$(field "$m" moved)]"
    # a one-card pattern: the knob is not used (PAIR_KNOB line, gw_b=0)
    lab=pair-14-gw-b
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=b WDB_PAIR_GPUWAIT_B=1
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
    pinit_has "$lab" gw_b=0
    pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_GPUWAIT_B=1 is not used' | grep -q . || bad "$lab: no PAIR_KNOB line for the unused knob"
    sub_note="$note"
  }
  # 41.19 (round 18, M18-PRESENT-SCOPE.md): WDB_PAIR_PRESENT_SCOPE=owner. The spec-4 mock (per-signal scopes) with the shadow plan. The
  # mock models ORDER, not time (lavapipe runs everything on one device): "released before the other card finishes" is its clock test
  # present_released (the present's wait does not include the other card's share of the queue at the signal); present_early fails a
  # present whose wait misses its own card's share of what the merged signal covered; ps_consumer fails a GPU wait on an owner-scoped
  # binary that misses a card's share (the layer's compensating lane waits).
  ps_sm() { grep -h '^WDBPAIR_PSCOPE_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  # (the line of the process that presented: a probe process prints one with t_presents=0)
  ps_line() { local x; x=$(pair_grep "$1" 'PAIR_PSCOPE .*why=destroy' | grep -v ' t_presents=0 ' | tail -1); [ -n "$x" ] || x=$(pair_grep "$1" 'PAIR_PSCOPE .*why=destroy' | tail -1); printf '%s\n' "$x"; }
  ps_pscope() {
    local note="" lab m l sc
    local base=(WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4)
    local afr_smoke_extra=(--gl-bufw own --gl-tex on --gl-upload-every 2)
    # (1) knob off: nothing narrowed, no PAIR_PSCOPE line
    lab=pair-18-ps-off
    pair_run "$lab" afr_gamelike "${base[@]}"
    if grep -q '^SMOKE scenario=afr_gamelike result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: skipped"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    pinit_has "$lab" present_scope=merged present_scope_active=0
    m=$(ps_sm "$lab")
    [ -n "$m" ] || bad "$lab: no WDBPAIR_PSCOPE_SUMMARY"
    for k in ps_sigs present_owner present_released present_early ps_consumer; do [ "$(field "$m" $k)" = 0 ] || bad "$lab: knob off: mock $k=$(field "$m" $k)"; done
    [ "$(field "$m" present_merged)" -gt 0 ] 2>/dev/null || bad "$lab: mock present_merged=$(field "$m" present_merged)"
    [ -z "$(ps_line "$lab")" ] || bad "$lab: a PAIR_PSCOPE line with the knob off"
    note="off:[$(printf '%s' "$m" | cut -d' ' -f2-)]"
    # (2) knob on: the present semaphore owner-scoped, presents released before the other card's share, none before their own card's
    lab=pair-18-ps-on
    pair_run "$lab" afr_gamelike "${base[@]}" WDB_PAIR_PRESENT_SCOPE=owner
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    pinit_has "$lab" present_scope=owner present_scope_active=1
    m=$(ps_sm "$lab"); l=$(ps_line "$lab")
    [ -n "$l" ] || bad "$lab: no PAIR_PSCOPE why=destroy line"
    for k in ps_sigs present_owner present_released; do [ "$(field "$m" $k)" -gt 0 ] 2>/dev/null || bad "$lab: mock $k=$(field "$m" $k)"; done
    for k in present_early ps_consumer; do [ "$(field "$m" $k)" = 0 ] || bad "$lab: mock $k=$(field "$m" $k)"; done
    [ "$(field "$l" t_owner)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_PSCOPE t_owner=$(field "$l" t_owner)"
    for k in uncovered nocarrier t_retag own_off; do [ "$(field "$l" $k)" = 0 ] || bad "$lab: PAIR_PSCOPE $k=$(field "$l" $k)"; done
    [ "$(field "$l" t_owner)" = "$(field "$m" present_owner)" ] || bad "$lab: PAIR_PSCOPE t_owner=$(field "$l" t_owner) != mock present_owner=$(field "$m" present_owner)"
    [ "$(field "$l" sig_owner)" = "$(field "$m" ps_sigs)" ] || bad "$lab: PAIR_PSCOPE sig_owner=$(field "$l" sig_owner) != mock ps_sigs=$(field "$m" ps_sigs)"
    note="$note on:[$(printf '%s' "$m" | cut -d' ' -f2-) layer t_presents=$(field "$l" t_presents) t_owner=$(field "$l" t_owner) t_merged=$(field "$l" t_merged) t_why=$(field "$l" t_why)]"
    # (3) a GPU consumer of a present semaphore on the second queue: demoted, compensated, mock clean; (4) its control fails ps_consumer
    for sc in relay nocomp; do
      lab=pair-18-ps-$sc
      local ex=(WDB_SMOKE_PSEM_RELAY=20)
      [ $sc = nocomp ] && ex+=(WDB_TEST_PAIR_PS_NOCOMP=1)
      pair_run "$lab" afr_gamelike "${base[@]}" WDB_PAIR_PRESENT_SCOPE=owner "${ex[@]}"
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok
      m=$(ps_sm "$lab"); l=$(ps_line "$lab")
      grep -q 'WDB_SMOKE_PSEM_RELAY=20: .* second queue' "$logs/$lab/stdout.txt" || bad "$lab: the relay is not on the second queue: $(grep -h 'WDB_SMOKE_PSEM_RELAY' "$logs/$lab/stdout.txt" | head -1)"
      [ "$(field "$l" gpu_waits)" -gt 0 ] 2>/dev/null && [ "$(field "$l" demoted)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_PSCOPE gpu_waits=$(field "$l" gpu_waits) demoted=$(field "$l" demoted)"
      [ "$(field "$m" ps_consumed)" -gt 0 ] 2>/dev/null || bad "$lab: mock ps_consumed=$(field "$m" ps_consumed): no GPU wait on an owner-scoped signal"
      if [ $sc = relay ]; then
        pair_mock_ok "$lab"; pair_sync_ok "$lab"
        [ "$(field "$l" comp)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_PSCOPE comp=$(field "$l" comp)"
        [ "$(field "$m" ps_consumer)" = 0 ] || bad "$lab: mock ps_consumer=$(field "$m" ps_consumer)"
      else
        pair_mock_ok "$lab" 1
        [ "$(field "$m" ps_consumer)" -gt 0 ] 2>/dev/null || bad "$lab: the control did not fail ps_consumer (mock ps_consumer=$(field "$m" ps_consumer))"
        [ "$(field "$l" comp)" = 0 ] || bad "$lab: PAIR_PSCOPE comp=$(field "$l" comp) under the control"
      fi
      note="$note $sc:[consumed=$(field "$m" ps_consumed) consumer_fail=$(field "$m" ps_consumer) gpu_waits=$(field "$l" gpu_waits) demoted=$(field "$l" demoted) comp=$(field "$l" comp)]"
    done
    # (5) the wrong-card control: the other card's scope; the mock must fail (signal_place / present_early)
    lab=pair-18-ps-wrong
    pair_run "$lab" afr_gamelike "${base[@]}" WDB_PAIR_PRESENT_SCOPE=owner WDB_TEST_PAIR_PS_WRONG=1
    pair_mock_ok "$lab" 1
    m=$(ps_sm "$lab")
    grep -q '^WDBPAIR_FAIL \(present_early\|signal_place\) ' "$logs/$lab/stderr.txt" || bad "$lab: the wrong-card control did not fail present_early / signal_place"
    note="$note wrong:[fails=$(field "$pair_sm" fails) present_early=$(field "$m" present_early)]"
    # (6) not active: DRY (card B idle: a no-op by rule), the lean plan; one PAIR_KNOB line, every present merged (inactive)
    for sc in dry lean; do
      lab=pair-18-ps-$sc
      if [ $sc = dry ]; then pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_PRESENT_SCOPE=owner
      else pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=ab WDBPAIR_SPEC=4 WDB_PAIR_PRESENT_SCOPE=owner; fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      pinit_has "$lab" present_scope=owner present_scope_active=0
      pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_PRESENT_SCOPE=owner is not used' | grep -q . || bad "$lab: no PAIR_KNOB line"
      m=$(ps_sm "$lab"); l=$(ps_line "$lab")
      [ "$(field "$l" off)" = $sc ] || bad "$lab: PAIR_PSCOPE off=$(field "$l" off)"
      [ "$(field "$l" t_owner)" = 0 ] && [ "$(field "$l" sig_owner)" = 0 ] || bad "$lab: owner-scoped while not active: $l"
      [ "$(field "$m" ps_sigs)" = 0 ] || bad "$lab: mock ps_sigs=$(field "$m" ps_sigs)"
      [ $sc = dry ] && for k in b both present_b; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k) under DRY"; done
      note="$note $sc:[presents=$(field "$l" t_presents) t_why=$(field "$l" t_why)]"
      [ "$(field "$l" t_why)" = "inactive:$(field "$l" t_presents)" ] || bad "$lab: PAIR_PSCOPE t_why=$(field "$l" t_why), expected every present inactive"
    done
    # (7) mode b (every frame card B's) and the existing scenes with the knob: clean, tagged, a clean exit; the game's form (split, spec 6)
    lab=pair-18-ps-b
    pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=b WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4 WDBPAIR_PATTERN=b WDB_PAIR_PRESENT_SCOPE=owner
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    m=$(ps_sm "$lab"); l=$(ps_line "$lab")
    [ "$(field "$m" present_early)" = 0 ] || bad "$lab: mock present_early=$(field "$m" present_early)"
    note="$note b:[owner=$(field "$l" t_owner) merged=$(field "$l" t_merged) t_why=$(field "$l" t_why) mock_owner=$(field "$m" present_owner)]"
    afr_smoke_extra=()
    for sc in afr_vkd3d afr_gpuload afr_xqread afr_late afr_recreate afr_split; do
      lab=pair-18-ps-$sc
      local afr_frames=$afr_frames
      [ $sc = afr_recreate ] && afr_frames=40  # (its recreation at frame 15, the old swapchain destroyed at 30)
      if [ $sc = afr_split ]; then pair_run "$lab" $sc WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1 WDB_PAIR_QP_TS=1 WDB_PAIR_PRESENT_SCOPE=owner
      else pair_run "$lab" $sc "${base[@]}" WDB_PAIR_PRESENT_SCOPE=owner; fi
      if grep -q "^SMOKE scenario=$sc result=skip" "$logs/$lab/stdout.txt"; then note="$note $sc:skipped"; continue; fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $sc; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      pinit_has "$lab" present_scope=owner present_scope_active=1
      m=$(ps_sm "$lab"); l=$(ps_line "$lab")
      [ "$(field "$m" present_early)" = 0 ] && [ "$(field "$m" ps_consumer)" = 0 ] || bad "$lab: mock present_early=$(field "$m" present_early) ps_consumer=$(field "$m" ps_consumer)"
      for k in uncovered nocarrier own_off; do [ "$(field "$l" $k)" = 0 ] || bad "$lab: PAIR_PSCOPE $k=$(field "$l" $k)"; done
      pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | grep -q . && bad "$lab: $(pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | head -1 | cut -c1-200)"
      note="$note $sc:[owner=$(field "$l" t_owner) merged=$(field "$l" t_merged) t_why=$(field "$l" t_why) released=$(field "$m" present_released)]"
    done
    sub_note="$note"
  }
  # 41.20 (round 20, M20-PATTERN.md): long-run frame patterns in the game's two-card configuration (the abs words + WDB_PAIR_SPLIT=1
  # WDB_PAIR_SHOW_DEFAULTS=0 WDB_PAIR_QP_TS=1) on the spec-6 mock in its split mode. Every machine run so far used ab (and b); the picture
  # experiment wants 16 frames in a row per card (aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb) and aab. Five scenes x four patterns (ab = the control,
  # the 16/16 string, aab, aabb), 80 frames (the 16/16 string crosses a run boundary at frames 16, 32, 48 and 64): the scene passes, PAIR_INIT
  # carries the pattern and the configuration, the mock is clean (no failure, untagged batch or frame-less batch; every twin equal to its
  # list's operations; the ordering model; the split checks), PAIR_STATS / the mock's presents count each card's frames as the pattern
  # says, no PAIR_FATAL / PAIR_ASSERT, and no failure-relevant counter that is 0 under ab is non-zero under another pattern. Plus the
  # card-B-idle launch (the game's dry words, DRY=1, with WDBPAIR_ALL_A=1: the mock fails any batch for card B) with the 16/16 string and
  # aab, and a control (the layer on the 16/16 string, the mock told ab: it must fail wrong_present).
  lr_frames=80
  lr_cfg=(WDB_PAIR_SHADOW=1 WDB_PAIR_CONFLICT=all WDB_PAIR_SPLIT_WAIT=other WDB_PAIR_SPLIT=1 WDB_PAIR_SHOW_DEFAULTS=0 WDB_PAIR_QP_TS=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1)
  lr_l16=aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb
  # the game's dry words (cp77l-remote.sh mode dry: WDB_PAIR_SHADOW=0) with the split build's layer extra
  lr_dry=(WDB_PAIR_SHADOW=0 WDB_PAIR_CONFLICT=all WDB_PAIR_SPLIT_WAIT=other WDB_PAIR_SPLIT=1 WDB_PAIR_SHOW_DEFAULTS=0 WDB_PAIR_QP_TS=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1)
  # lr_count <pattern> <frames> <a|b>: frames 0..n-1 owned by that card (frame 0, Loading, is A's: pair_logic.h frame_owner)
  lr_count() { awk -v p="$1" -v n="$2" -v c="$3" 'BEGIN { k = 0; for (f = 0; f < n; f++) { o = (f == 0) ? "a" : substr(p, (f % length(p)) + 1, 1); if (o == c) k++ } print k }'; }
  # lr_vals <label>: "key=value" for every failure-relevant counter of the run (mock, ordering model, split model, layer)
  lr_vals() {
    local lab=$1 sm ms ss sg st sl k out=""
    sm=$(grep -h '^WDBPAIR_SUMMARY ' "$logs/$lab/stderr.txt" | grep -v ' submits=0 ' | tail -1 || true)
    ms=$(pair_msync "$lab"); ss=$(sl_sm "$lab"); sg=$(grep -h '^WDBPAIR_SEG_SUMMARY ' "$logs/$lab/stderr.txt" | tail -1 || true)
    st=$(pair_stats "$lab"); sl=$(sl_line "$lab")
    for k in fails untagged dup noframe twin_missing twin_mismatch as_stale b_after_fallback; do out="$out m.$k=$(field "$sm" $k)"; done
    for k in cross_wait lost_wait lost_inherited signal_place fence_scope early_wait; do out="$out y.$k=$(field "$ms" $k)"; done
    for k in split_owner split_loading split_unsplit split_vouch split_unsup seg_upload_owner split_qmix refl_disagree split_qocc split_onecard split_missed qp_unordered; do out="$out s.$k=$(field "$ss" $k)"; done
    for k in seg_bufw_owner seg_side_both seg_accel_owner seg_trace_unbuilt seg_unclassed; do out="$out g.$k=$(field "$sg" $k)"; done
    for k in fatal exceptions submit_errors cb_unknown twin_fail twins_dropped a_path_submits pnext_dropped; do out="$out l.$k=$(field "$st" $k)"; done
    for k in qp_mix qp_stop qp_xq rb_fail why_noinfo; do out="$out u.$k=$(field "$sl" $k)"; done
    printf '%s' "${out# }"
  }
  # lr_one <label> <scene> <pattern> [ENV=VAL...]: one run and its own checks; sets lr_note
  lr_one() {
    local lab=$1 sc=$2 p=$3 st ea eb n
    shift 3
    pair_run "$lab" "$sc" WDB_AFR_PATTERN=$p "$@"
    lr_note=""
    if grep -q "^SMOKE scenario=$sc result=skip" "$logs/$lab/stdout.txt"; then lr_note="skipped"; bad "$lab: the scene skipped: $(grep -h "^SMOKE scenario=$sc" "$logs/$lab/stdout.txt" | cut -c1-160)"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" "$sc"
    pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"; sl_clean "$lab"
    pinit_has "$lab" "pattern=$p" shadow=on conflict=all split_wait=other spec=6 split=on qp_ts=1 show_defaults=0 onecard=-
    [ "$(field "$pair_sm" twin_ok)" = "$(field "$pair_sm" twin_batches)" ] || bad "$lab: mock twin_ok=$(field "$pair_sm" twin_ok) of twin_batches=$(field "$pair_sm" twin_batches)"
    if pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | grep -q .; then bad "$lab: $(pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | head -1 | cut -c1-200)"; fi
    st=$(pair_stats "$lab"); n=$(field "$st" frames)
    [ "$(field "$st" state)" = on ] && [ "$(field "$st" fatal)" = 0 ] || bad "$lab: final PAIR_STATS state=$(field "$st" state) fatal=$(field "$st" fatal)"
    [ "$n" = "$lr_frames" ] || bad "$lab: PAIR_STATS frames=$n, expected $lr_frames"
    ea=$(lr_count "$p" "$lr_frames" a); eb=$(lr_count "$p" "$lr_frames" b)
    [ "$(field "$st" frames_a)" = "$ea" ] && [ "$(field "$st" frames_b)" = "$eb" ] || bad "$lab: PAIR_STATS frames_a=$(field "$st" frames_a) frames_b=$(field "$st" frames_b), the pattern gives $ea / $eb"
    [ "$(field "$pair_sm" present_a)" = "$ea" ] && [ "$(field "$pair_sm" present_b)" = "$eb" ] || bad "$lab: mock present_a=$(field "$pair_sm" present_a) present_b=$(field "$pair_sm" present_b), the pattern gives $ea / $eb"
    [ "$(field "$st" present_b)" = "$eb" ] || bad "$lab: PAIR_STATS present_b=$(field "$st" present_b), expected $eb"
    lr_note="fa/fb=$(field "$st" frames_a)/$(field "$st" frames_b) twins=$(field "$pair_sm" twin_batches) ok=$(field "$pair_sm" twin_ok) both=$(field "$pair_sm" both) split=$(field "$sl_s" split_batches) sinks=$(field "$pair_ms" sinks) xcard=$(field "$sl_l" qp_xcard)"
  }
  ps_longrun() {
    local note="" sc p lab pk v base_v cur bad_k afr_frames=$lr_frames
    local -A abv=()
    for sc in afr_gamelike afr_vkd3d afr_gpuload afr_split afr_xqread; do
      local afr_smoke_extra=()
      case $sc in
        afr_gamelike) afr_smoke_extra=(--gl-bufw conflict --gl-queries ts --gl-bufw-n 32 --gl-bufw-pipes 4 --gl-tex on --gl-upload-every 2) ;;
        afr_xqread) afr_smoke_extra=(--xq-big-mb 1) ;;
      esac
      note="$note $sc:"
      for p in ab $lr_l16 aab aabb; do
        case $p in ab) pk=ab ;; "$lr_l16") pk=l16 ;; *) pk=$p ;; esac
        lab=pair-lr-${sc#afr_}-$pk
        lr_one "$lab" "$sc" "$p" "${lr_cfg[@]}"
        cur=$(lr_vals "$lab")
        if [ "$p" = ab ]; then
          abv[$sc]=$cur
        else
          # a failure-relevant counter that is 0 under ab must stay 0 (non-numeric / empty: the field is missing, compared as text)
          bad_k=""
          for v in $cur; do
            base_v=$(printf '%s\n' ${abv[$sc]} | grep -m1 "^${v%%=*}=" | cut -d= -f2)
            [ "$base_v" = 0 ] && [ "${v#*=}" != 0 ] && bad_k="$bad_k $v"
          done
          [ -z "$bad_k" ] || bad "$lab: counters 0 under ab but not here:$bad_k"
        fi
        note="$note [$pk $lr_note]"
      done
    done
    # the card-B-idle launch with the long-run patterns: DRY=1, the mock fails any batch for card B (WDBPAIR_ALL_A=1)
    local afr_smoke_extra=(--gl-bufw conflict --gl-queries ts --gl-bufw-n 32 --gl-bufw-pipes 4 --gl-tex on --gl-upload-every 2) st
    for p in $lr_l16 aab; do
      case $p in "$lr_l16") pk=l16 ;; *) pk=$p ;; esac
      lab=pair-lr-dry-$pk
      pair_run "$lab" afr_gamelike WDB_AFR_PATTERN=$p "${lr_dry[@]}" WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gamelike
      pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pinit_has "$lab" "pattern=$p" dry=1 split=on_dry qp_ts=1 shadow=off_knob conflict=all split_wait=other onecard=- show_defaults=0
      st=$(pair_stats "$lab")
      [ "$(field "$pair_sm" b)" = 0 ] && [ "$(field "$pair_sm" both)" = 0 ] && [ "$(field "$pair_sm" present_b)" = 0 ] || bad "$lab: mock b=$(field "$pair_sm" b) both=$(field "$pair_sm" both) present_b=$(field "$pair_sm" present_b): card B got work"
      [ "$(field "$st" sent_b)" = 0 ] && [ "$(field "$st" sent_both)" = 0 ] && [ "$(field "$st" present_b)" = 0 ] || bad "$lab: PAIR_STATS sent_b=$(field "$st" sent_b) sent_both=$(field "$st" sent_both) present_b=$(field "$st" present_b)"
      [ "$(field "$st" frames_a)" = "$(lr_count "$p" "$lr_frames" a)" ] && [ "$(field "$st" frames_b)" = "$(lr_count "$p" "$lr_frames" b)" ] || bad "$lab: PAIR_STATS frames_a=$(field "$st" frames_a) frames_b=$(field "$st" frames_b) (the planned owners)"
      if pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | grep -q .; then bad "$lab: $(pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | head -1 | cut -c1-200)"; fi
      note="$note dry-$pk:[fa/fb=$(field "$st" frames_a)/$(field "$st" frames_b) mock_a=$(field "$pair_sm" a) b=$(field "$pair_sm" b) both=$(field "$pair_sm" both) dry_twin=$(field "$st" dry_twin_batches)]"
    done
    # control: the mock checks each frame against the pattern it is told (not against alternation): the layer on the 16/16 string, the
    # mock told ab -> wrong_present (and wrong_card for the one-card batches) in the frames where the two disagree
    local afr_smoke_extra=() n
    lab=pair-lr-ctrl
    pair_run "$lab" afr_gpuload WDB_AFR_PATTERN=$lr_l16 WDBPAIR_PATTERN=ab "${lr_cfg[@]}"
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_gpuload
    pair_mock_ok "$lab" 1
    n=$(grep -c '^WDBPAIR_FAIL wrong_present ' "$logs/$lab/stderr.txt" || true)
    [ "${n:-0}" -ge $((lr_frames / 2 - 2)) ] 2>/dev/null || bad "$lab: the control did not fail wrong_present ($n, expected about $((lr_frames / 2)))"
    note="$note ctrl:[wrong_present=$n wrong_card=$(grep -c '^WDBPAIR_FAIL wrong_card ' "$logs/$lab/stderr.txt" || true) fails=$(field "$pair_sm" fails)]"
    sub_note=${note# }
  }
  # 41.22 (round 22, M22-CHAIN-SCOPE.md): WDB_PAIR_CHAIN_SCOPE=card. The spec-4 mock with the shadow plan. afr_vkd3d's serialising binary is
  # vkd3d's per-queue chain (every main submit waits for it and signals it). The mock models ORDER: bin_cross_b counts binaries consumed on
  # card B whose signal covered card A's work beyond what card B had observed (the dependency the knob removes from card B's kernel job);
  # cs_sigs the card-B-scoped program binaries; signal_place fails any other narrowed scope; present_early a present whose card is not covered.
  cs_sm() { grep -h '^WDBPAIR_CSCOPE_SUMMARY ' "$logs/$1/stderr.txt" | tail -1 || true; }
  cs_line() { local x; x=$(pair_grep "$1" 'PAIR_CSCOPE .*why=destroy' | grep -v ' t_sigs=0 ' | tail -1); [ -n "$x" ] || x=$(pair_grep "$1" 'PAIR_CSCOPE .*why=destroy' | tail -1); printf '%s\n' "$x"; }
  ps_cscope() {
    local note="" lab m l sc off_cross
    local base=(WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4)
    # (1) knob off: nothing narrowed, no PAIR_CSCOPE line; card B's chain consumers wait for card A (bin_cross_b > 0)
    lab=pair-22-cs-off
    pair_run "$lab" afr_vkd3d "${base[@]}"
    if grep -q '^SMOKE scenario=afr_vkd3d result=skip' "$logs/$lab/stdout.txt"; then bad "$lab: skipped"; return 0; fi
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    pinit_has "$lab" chain_scope=merged chain_scope_active=0
    m=$(cs_sm "$lab")
    [ -n "$m" ] || bad "$lab: no WDBPAIR_CSCOPE_SUMMARY"
    [ "$(field "$m" cs_sigs)" = 0 ] || bad "$lab: knob off: mock cs_sigs=$(field "$m" cs_sigs)"
    off_cross=$(field "$m" bin_cross_b)
    [ "${off_cross:-0}" -gt 0 ] 2>/dev/null || bad "$lab: mock bin_cross_b=$off_cross: no card-B consumer waiting for card A with the knob off (the scene changed?)"
    [ -z "$(cs_line "$lab")" ] || bad "$lab: a PAIR_CSCOPE line with the knob off"
    note="off:[$(printf '%s' "$m" | cut -d' ' -f2-)]"
    # (2) knob on: the chain learned and card-B-scoped; card B's consumers no longer wait for card A through it; mock clean
    lab=pair-22-cs-on
    pair_run "$lab" afr_vkd3d "${base[@]}" WDB_PAIR_CHAIN_SCOPE=card
    assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
    pinit_has "$lab" chain_scope=card chain_scope_active=1
    pair_grep "$lab" 'PAIR_INIT dev=.* chain_scope=card: ' | grep -q . || bad "$lab: no PAIR_INIT chain_scope=card: line"
    m=$(cs_sm "$lab"); l=$(cs_line "$lab")
    [ -n "$l" ] || bad "$lab: no PAIR_CSCOPE why=destroy line"
    [ "$(field "$m" cs_sigs)" -gt 0 ] 2>/dev/null || bad "$lab: mock cs_sigs=$(field "$m" cs_sigs)"
    for k in present_early consumer; do [ "$(field "$m" $k)" = 0 ] || bad "$lab: mock $k=$(field "$m" $k)"; done
    [ "$(field "$m" bin_cross_b)" -lt "${off_cross:-0}" ] 2>/dev/null || bad "$lab: mock bin_cross_b=$(field "$m" bin_cross_b), not below the knob-off run's $off_cross"
    [ "$(field "$l" t_card)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_CSCOPE t_card=$(field "$l" t_card)"
    [ "$(field "$l" learned)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_CSCOPE learned=$(field "$l" learned)"
    for k in nocarrier present_bad demoted consumed_other; do [ "$(field "$l" $k)" = 0 ] || bad "$lab: PAIR_CSCOPE $k=$(field "$l" $k)"; done
    [ "$(field "$l" t_card)" = "$(field "$m" cs_sigs)" ] || bad "$lab: PAIR_CSCOPE t_card=$(field "$l" t_card) != mock cs_sigs=$(field "$m" cs_sigs)"
    note="$note on:[$(printf '%s' "$m" | cut -d' ' -f2-) layer t_sigs=$(field "$l" t_sigs) t_card=$(field "$l" t_card) t_why=$(field "$l" t_why) t_consumed=$(field "$l" t_consumed) learned=$(field "$l" learned)]"
    # (3) the wrong-card control: card A's scope is sent; the mock fails signal_place and card B keeps waiting for card A
    lab=pair-22-cs-wrong
    pair_run "$lab" afr_vkd3d "${base[@]}" WDB_PAIR_CHAIN_SCOPE=card WDB_TEST_PAIR_CS_WRONG=1
    pair_mock_ok "$lab" 1
    m=$(cs_sm "$lab")
    grep -q '^WDBPAIR_FAIL signal_place ' "$logs/$lab/stderr.txt" || bad "$lab: the wrong-card control did not fail signal_place"
    [ "$(field "$m" bin_cross_b)" -ge "${off_cross:-0}" ] 2>/dev/null || bad "$lab: the wrong-card control's bin_cross_b=$(field "$m" bin_cross_b) below the knob-off run's $off_cross"
    note="$note wrong:[fails=$(field "$pair_sm" fails) bin_cross_b=$(field "$m" bin_cross_b)]"
    # (4) the every-binary control: the present semaphore card-B-scoped too: a card-A frame's present misses its own card's work
    lab=pair-22-cs-nolearn
    pair_run "$lab" afr_vkd3d "${base[@]}" WDB_PAIR_CHAIN_SCOPE=card WDB_TEST_PAIR_CS_NOLEARN=1
    pair_mock_ok "$lab" 1
    m=$(cs_sm "$lab"); l=$(cs_line "$lab")
    grep -q '^WDBPAIR_FAIL present_early ' "$logs/$lab/stderr.txt" || bad "$lab: the every-binary control did not fail present_early"
    [ "$(field "$l" present_bad)" -gt 0 ] 2>/dev/null || bad "$lab: PAIR_CSCOPE present_bad=$(field "$l" present_bad) under the every-binary control"
    pair_grep "$lab" 'PAIR_CSCOPE_PRESENT ' | grep -q . || bad "$lab: no PAIR_CSCOPE_PRESENT WARN line"
    note="$note nolearn:[present_early=$(field "$m" present_early) present_bad=$(field "$l" present_bad)]"
    # (5) not active: DRY (card B idle: a no-op by rule), the lean plan, round 18's knob acting (refused together)
    for sc in dry lean pscope; do
      lab=pair-22-cs-$sc
      case $sc in
        dry) pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1 WDB_PAIR_CHAIN_SCOPE=card ;;
        lean) pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=ab WDBPAIR_SPEC=4 WDB_PAIR_CHAIN_SCOPE=card ;;
        pscope) pair_run "$lab" afr_vkd3d "${base[@]}" WDB_PAIR_CHAIN_SCOPE=card WDB_PAIR_PRESENT_SCOPE=owner ;;
      esac
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" afr_vkd3d; pair_init_is "$lab" on ok; pair_mock_ok "$lab"
      pinit_has "$lab" chain_scope=card chain_scope_active=0
      [ $sc = pscope ] && pinit_has "$lab" present_scope=owner present_scope_active=1
      pair_grep "$lab" 'PAIR_KNOB .*WDB_PAIR_CHAIN_SCOPE=card is not used' | grep -q . || bad "$lab: no PAIR_KNOB line"
      m=$(cs_sm "$lab"); l=$(cs_line "$lab")
      [ "$(field "$l" off)" = $sc ] || bad "$lab: PAIR_CSCOPE off=$(field "$l" off)"
      [ "$(field "$l" t_card)" = 0 ] || bad "$lab: card-scoped while not active: $l"
      [ "$(field "$m" cs_sigs)" = 0 ] || bad "$lab: mock cs_sigs=$(field "$m" cs_sigs)"
      [ $sc = dry ] && for k in b both present_b; do [ "$(field "$pair_sm" $k)" = 0 ] || bad "$lab: mock $k=$(field "$pair_sm" $k) under DRY"; done
      note="$note $sc:[off=$(field "$l" off) t_sigs=$(field "$l" t_sigs) t_why=$(field "$l" t_why)]"
    done
    # (6) mode b and the existing scenes with the knob: clean, a clean exit; the game's form (split, spec 6)
    for sc in b afr_gamelike afr_gpuload afr_xqread afr_late afr_split; do
      lab=pair-22-cs-$sc
      case $sc in
        b) pair_run "$lab" afr_vkd3d WDB_AFR_PATTERN=b WDB_PAIR_SHADOW=1 WDBPAIR_SPEC=4 WDBPAIR_PATTERN=b WDB_PAIR_CHAIN_SCOPE=card ;;
        afr_split) pair_run "$lab" $sc WDB_AFR_PATTERN=ab WDB_PAIR_SHADOW=1 WDB_PAIR_SPLIT=1 WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1 WDB_PAIR_QP_TS=1 WDB_PAIR_CHAIN_SCOPE=card ;;
        *) pair_run "$lab" $sc "${base[@]}" WDB_PAIR_CHAIN_SCOPE=card ;;
      esac
      local scn=$sc; [ $sc = b ] && scn=afr_vkd3d
      if grep -q "^SMOKE scenario=$scn result=skip" "$logs/$lab/stdout.txt"; then note="$note $sc:skipped"; continue; fi
      assert_smoke "$lab" "$logs/$lab/stdout.txt" "$afr_rc" $scn; pair_init_is "$lab" on ok; pair_mock_ok "$lab"; pair_sync_ok "$lab"
      pinit_has "$lab" chain_scope=card chain_scope_active=1
      m=$(cs_sm "$lab"); l=$(cs_line "$lab")
      for k in present_early consumer; do [ "$(field "$m" $k)" = 0 ] || bad "$lab: mock $k=$(field "$m" $k)"; done
      for k in nocarrier present_bad; do [ "$(field "$l" $k)" = 0 ] || bad "$lab: PAIR_CSCOPE $k=$(field "$l" $k)"; done
      [ "$(field "$l" t_card)" = "$(field "$m" cs_sigs)" ] || bad "$lab: PAIR_CSCOPE t_card=$(field "$l" t_card) != mock cs_sigs=$(field "$m" cs_sigs)"
      pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | grep -q . && bad "$lab: $(pair_grep "$lab" 'PAIR_FATAL\|PAIR_ASSERT' | head -1 | cut -c1-200)"
      note="$note $sc:[card=$(field "$l" t_card) t_why=$(field "$l" t_why) demoted=$(field "$l" demoted) comp=$(field "$l" comp) cross=$(field "$m" bin_cross_b)/$(field "$m" bin_b)]"
    done
    sub_note="$note"
  }
  step41() {
    [ -f "$pair_icd_json" ] || { bad "the pair mock was not built ($pair_icd_json)"; return 1; }
    run_sub 41.1 "afr_vkd3d (vkd3d's submit structure, async compute thread) ab / aab: shadow waits, attribution, the mock's ordering model" ps_vkd3d
    run_sub 41.2 "negative controls: every wait kept (cross_wait), shadow waits dropped (lost_wait), WDB_PAIR_SHADOW=0 (cross_wait)" ps_controls
    run_sub 41.3 "the second-queue upload (the presenting thread's: rule 1) and the token / counter-poll scene" ps_queues
    run_sub 41.4 "vkQueueWaitIdle / vkDeviceWaitIdle; swapchain recreation (afr_recreate, afr_late)" ps_idle_recreate
    run_sub 41.5 "DRY mode on afr_vkd3d: card B gets nothing, the attribution is still made" ps_dry
    run_sub 41.6 "WDB_PAIR_SHADOW=0 with WDB_PAIR_SPLIT_WAIT=batch: the split with its wait-only batch" ps_legacy
    run_sub 41.7 "WDB_PAIR_SHADOW=0 (the default, ruling 81e/81f): no shadow signal, sink or owed wait; driver batches = application + twins" ps_lean
    run_sub 41.8 "WDB_PAIR_DRY=2: the shadow rewrite active, every batch on card A (ruling 81e)" ps_dry2
    run_sub 41.9 "G2/G3: afr_xqread: a second-queue upload drawn by the other card's next frame through an indirect argument; the controls" ps_xqread
    run_sub 41.10 "round 3: the driver's spec-4 forms (tagged empty batches, per-signal scopes) against the old on the spec-4 mock; the spec-3 mock keeps the old" ps_forms4
    run_sub 41.11 "round 5: the per-card waits are the shadow plan's default (bothwait=percard); the control WDB_PAIR_BOTHWAIT=merged; shadow off: bothwait=-" ps_bothwait
    run_sub 41.12 "round 6 (F8): the per-card waits planned around structure lists on both queues (afr_vkd3d WDB_SMOKE_ACCEL=1); the control" ps_accel_percard
    run_sub 41.13 "round 8: without the driver's implicit B-after-A order (WDBPAIR_XSYNC=1) every cross-card order kept by WDB_PAIR_XWAIT; each case fails without it; the cost" ps_xwait
    run_sub 41.14 "round 9 (R10B-L1): the driver's switch reported (spec 5) forces WDB_PAIR_XWAIT on; an explicit 0 with card B executing stops pair mode; DRY keeps it; spec 4 reads RADV_PAIR_XSYNC" ps_xsync
    run_sub 41.15 "round 10 (M9-SPLIT): WDB_PAIR_SPLIT=1 on the spec-6 mock: the classes handed over checked, the real split world, owners only on split lists; the wrong-class control; unsupported / spec 5 / not split / DRY / knob off send no owner; round 11-12b: the query-pool rule (marks, order, the reviewer's case, controls), L3 with host-visible images" ps_split
    run_sub 41.16 "round 12 (M11-EXTENSIONS): descriptor buffers behind WDB_PAIR_SHOW: hidden by default, refused with card B executing, shown under DRY (afr_descbuf hv / dev self-checked, mock clean); two cards on the mock (test override) clean, owner refused; the control fails side_both; split clean, split with an OWNER pipeline (12b); WDB_PAIR_SHOW_DEFAULTS=0 (12b)" ps_descbuf
    run_sub 41.17 "round 13 (M9-SPLIT 13): PAIR_SPLITTIME (GPU time by split decision, DRY); WDB_PAIR_QP_TS=1 (timestamp-only pools BOTH-class, out of the pool rule) clean on the class-aware mock, the mixed list (occlusion) still whole; controls any / half / occ fail split_qmix / split_qmix / split_qocc; PAIR_INIT qp_ts qp_test qp_tl qp_noprune" ps_qpts
    run_sub 41.18 "round 14 (M14-GPUWAIT): WDB_PAIR_GPUWAIT_B: afr_xwait query (the game's shape): knob off card A blocks on card B's write (the mock's GPU-wait model), knob on the card-A frame's WAIT copy list runs on card B with its twin on A, no block, mock clean; the stall model; afr_vkd3d / afr_gamelike / DRY with the knob; unused in pattern b" ps_gwb
    run_sub 41.19 "round 18 (M18-PRESENT-SCOPE): WDB_PAIR_PRESENT_SCOPE=owner: the present semaphore owner-scoped (mock: present_owner, released before the other card, never present_early); off: none; a GPU consumer demoted and compensated, its control fails ps_consumer; the wrong-card control fails; DRY / lean not active; pattern b; the existing scenes clean" ps_pscope
    run_sub 41.20 "round 20 (M20-PATTERN.md): long-run frame patterns (the 16/16 string, aab, aabb against ab) in the game's two-card configuration on the spec-6 mock (afr_gamelike, afr_vkd3d, afr_gpuload, afr_split, afr_xqread; 80 frames): mock clean, frames per card as the pattern says, no counter worse than ab; the card-B-idle DRY launch" ps_longrun
    run_sub 41.22 "round 22 (M22-CHAIN-SCOPE): WDB_PAIR_CHAIN_SCOPE=card: afr_vkd3d's chain binary learned and card-B-scoped (mock cs_sigs = layer t_card, card B's cross-card waits through it below the knob-off run's), mock clean; off: none; the wrong-card control fails signal_place; the every-binary control fails present_early; DRY / lean / with WDB_PAIR_PRESENT_SCOPE=owner not active; pattern b; the existing scenes clean" ps_cscope
  }

  step32() {
    run_sub 32.1 "touch: split late, history resting as an attachment: lands at submit 1 of 3, B frames right" tc_split_touch
    run_sub 32.2 "start on the same scenario: lands at 0, B frames right" tc_split_start
    run_sub 32.3 "touch: the history read in submit 0 (split early): lands at 0, as start" tc_early
    run_sub 32.4 "touch: one submit per frame: lands at 0, as start" tc_unsplit
    run_sub 32.5 "review R1: a held job's image freed and destroyed after fence waits only: drained first" tc_drop
    run_sub 32.6 "ruling 68 package L: the game-session lines under WDB_AFR_REPORT=1 (and none without)" tc_lines
  }

  step30() {
    run_sub 30.1 "own history: the history copied once, then never; B frames show a two-frame-old history and nothing else; the static image arrives" oh_own
    run_sub 30.2 "own history under the audit: own_history, no mismatch, nothing promoted" oh_audit
    run_sub 30.3 "the default (sync) on the same scenario: every B frame right, nothing own" oh_sync
    run_sub 30.4 "own on a ping-pong history: each half written by one device, so it stays synchronised" oh_ping
    run_sub 30.5 "a profile's policy=own for one image; an unknown policy read as transfer" oh_profile
    run_sub 30.6 "a malformed WDB_AFR_HISTORY warns and is sync" oh_knob
  }

  # ---- Step 31: ruling 68.10, own history for ping-pong pairs (WDB_AFR_HISTORY=own_pairs) -------------------------------------
  op_args=(--gl-draws 64 --gl-threads 2 --gl-passes 2 --gl-queries off --gl-ring off --gl-upload-mb 0 --gl-history pairs --gl-static on --gl-load load)
  op_half_re='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 ord=[23]'
  # op_run <label> [VAR=value...] [-- smoke args]: owner ab on afr_gamelike --gl-history pairs; sets oh_log, oh_tot, oh_aud, op_tot.
  op_run() {
    local label=$1; shift
    local envs=() extra=("${op_args[@]}")
    while [ $# -gt 0 ]; do [ "$1" = -- ] && { shift; extra=("$@"); break; }; envs+=("$1"); shift; done
    oh_run "$label" "${envs[@]}" -- "${extra[@]}"
    op_tot=""
    [ -n "$oh_log" ] && op_tot=$(grep -ohE 'AFR_DEP_OWNPAIR_TOTAL .*' "$oh_log" | head -1)
  }
  # op_frame: the frame of the last AFR_DEP_IMAGE state=own_pair line (the pair kept own from there), or empty.
  op_frame() { grep -ohE 'AFR_DEP_IMAGE dev=D0 state=own_pair .*' "$oh_log" | grep -oE ' frame=[0-9]+' | cut -d= -f2 | sort -n | tail -1; }
  # op_late <frame>: transfers (AFR_DEP_SYNC lines) after that frame.
  op_late() { grep -ohE 'AFR_DEP_SYNC dev=D[0-9]+ frame=[0-9]+' "$oh_log" | awk -v f="$1" '{ split($3, a, "="); if (a[2] + 0 > f) n++ } END { print n + 0 }'; }
  op_pairs() {  # 31.1
    op_run op-pairs WDB_AFR_HISTORY=own_pairs WDB_LOG_LEVEL=debug
    [ -n "$oh_log" ] || return 0
    grep -qE "AFR_DEP_OWNPAIR dev=D0 state=pair .*why=switch" "$oh_log" || bad "31.1: no AFR_DEP_OWNPAIR state=pair: $(grep -ohE 'AFR_DEP_OWNPAIR .*' "$oh_log" | head -2 | cut -c1-200)"
    [ "$(grep -cE "AFR_DEP_IMAGE dev=D0 state=own_pair .*$op_half_re " "$oh_log")" = 2 ] || bad "31.1: the two halves are not both own_pair: $(grep -ohE 'AFR_DEP_IMAGE dev=D0 state=own_pair .*' "$oh_log" | cut -c1-160 | tr '\n' ';')"
    grep -q 'AFR_DEP_INIT dev=D0 .* history=own_pairs' "$oh_log" || bad "31.1: AFR_DEP_INIT has no history=own_pairs"
    grep -q 'AFR_DEP_OWN dev=D0 state=init history=own_pairs' "$oh_log" || bad "31.1: no AFR_DEP_OWN state=init history=own_pairs"
    local fo; fo=$(op_frame)
    [ -n "$fo" ] || return 0
    local late; late=$(op_late "$fo")
    [ "$late" = 0 ] || bad "31.1: $late transfers after frame $fo (the pair must never cross the cards again)"
    local copies; copies=$(grep -c 'AFR_DEP_OWNPAIR_COPY ' "$oh_log")
    [ "$(field "$op_tot" own_pairs)" = 1 ] && [ "$(field "$op_tot" own_pair_copies)" -ge 40 ] 2>/dev/null && [ "$(field "$op_tot" own_pair_fails)" = 0 ] \
      || bad "31.1: AFR_DEP_OWNPAIR_TOTAL $(printf '%s' "$op_tot" | cut -c1-220)"
    [ "$(field "$oh_tot" history)" = own_pairs ] || bad "31.1: AFR_DEP_SYNC_TOTAL history=$(field "$oh_tot" history)"
    local res r; res=$(oh_px op-pairs $((fo + 1)) $(( (fo / 32 + 1) * 32 ))); printf '%s\n' "$res"
    r=$(printf '%s\n' "$res" | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" between_bad)" = 0 ] && [ "$(field "$r" own_bad)" = 0 ] && [ "$(field "$r" own_checked)" -ge 10 ] 2>/dev/null \
      || bad "31.1: B frames $r"
    [ "$(field "$r" own_differ)" -ge $(( $(field "$r" own_checked) / 2 )) ] 2>/dev/null || bad "31.1: the own pairs did not change the frames: $r"
    sub_note="own from frame $fo; copies=$(field "$op_tot" own_pair_copies) (lines $copies) bytes=$(field "$op_tot" own_pair_bytes); transfers after: $late; $r"
  }
  op_selfcheck() {  # 31.2: every frame (the application's own readback of A's and B's frames) against the two interleaved accumulations
    local label=$1; shift
    local afr_w=128 afr_h=72 afr_frames=160 afr_smoke_extra=("${op_args[@]}" --gl-expect own)
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "$@"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    local sc so f both; sc=$(grep -ohE 'AFR_SELFCHECK scenario=afr_gamelike .*' "$logs/$label/stdout.txt" | head -1); so=$(grep -ohE 'AFR_SELFCHECK_OWN .*' "$logs/$label/stdout.txt" | head -1)
    f=$(grep -l 'AFR_FRAME ' "$logs/$label"/layer-*.log 2>/dev/null | head -1)
    both=$(grep -ohE 'AFR_STATS why=destroy .*' "$f" 2>/dev/null | grep -oE ' cbs_both=[0-9]+' | cut -d= -f2 | head -1)
    [ "$(field "$sc" bad)" = 0 ] && [ "$(field "$so" bad)" = 0 ] || bad "$label: $sc / $so"
    if [ "${both:-0}" -gt 0 ]; then
      # here the readback makes every frame run on both devices (AFR_RESULTS both_rb_shadow): each card renders every frame, so the
      # pair never diverges; the self-check of the own picture is exercised on two physical devices (docs/TWO_CARD_DAY.md row 23)
      op_note="$op_note $label: every frame ran on both devices (cbs_both=$both): own picture not exercised by the self-check here, $(printf '%s' "$so" | grep -oE '(sync_frames|own_frames|bad)=[-0-9]+' | tr '\n' ' ');"
    else
      [ "$(field "$so" own_frames)" -ge 40 ] 2>/dev/null || bad "$label: $so (expected own frames)"
      op_note="$op_note $label: $(printf '%s' "$so" | grep -oE '(sync_frames|between_frames|own_frames|own_from|bad)=[-0-9]+' | tr '\n' ' ');"
    fi
  }
  op_neg() {  # 31.2 negative controls on the B frames: the fault must break the own picture
    local label=$1 fault=$2
    op_run "$label" WDB_AFR_HISTORY=own_pairs WDB_TEST_OWN_PAIR_FAULT="$fault"
    [ -n "$oh_log" ] || return 0
    grep -q "WDB_TEST_OWN_PAIR_FAULT=$fault" "$oh_log" || bad "$label: no WARN for WDB_TEST_OWN_PAIR_FAULT=$fault"
    local fo r; fo=$(op_frame)
    [ -n "$fo" ] || { bad "$label: the pair was not made"; return 0; }
    r=$(oh_px "$label" $((fo + 1)) $(( (fo / 32 + 1) * 32 )) | tail -1)
    [ "$(field "$r" own_bad)" -gt 0 ] 2>/dev/null || bad "$label: the B-frame check did not catch the fault: $r"
    op_note="$op_note $label (fault caught): $r;"
  }
  op_every() {  # 31.2
    op_note=""
    op_selfcheck op-self WDB_AFR_HISTORY=own_pairs
    op_neg op-skip skip
    op_neg op-cross cross
    sub_note=${op_note# }
  }
  op_audit() {  # 31.3
    op_run op-audit WDB_AFR_HISTORY=own_pairs WDB_AFR_AUDIT=5 WDB_LOG_LEVEL=debug
    [ -n "$oh_log" ] || return 0
    [ "$(field "$oh_aud" mismatch)" = 0 ] && [ "$(field "$oh_aud" audits)" -ge 5 ] 2>/dev/null || bad "31.3: audit $(printf '%s' "$oh_aud" | cut -c1-160)"
    [ "$(field "$oh_aud" own_history)" -gt 0 ] 2>/dev/null || bad "31.3: own_history=$(field "$oh_aud" own_history) (expected the pair reported as such)"
    ! grep -qE 'AFR_DEP_PROFILE_PROMOTED|ERROR AFR_AUDIT|WARN AFR_AUDIT_RES' "$oh_log" || bad "31.3: $(grep -ohE 'AFR_DEP_PROFILE_PROMOTED .*|ERROR AFR_AUDIT.*|WARN AFR_AUDIT_RES .*' "$oh_log" | head -1 | cut -c1-200)"
    # each half: never a mismatch class (ok, or own_history where the two cards' copies differ)
    local hs; hs=$(grep -ohE "AFR_AUDIT_SUMMARY .*$op_half_re .*" "$oh_log")
    [ "$(printf '%s\n' "$hs" | grep -c .)" = 2 ] || bad "31.3: $(printf '%s\n' "$hs" | grep -c .) AFR_AUDIT_SUMMARY lines for the halves (expected 2)"
    ! printf '%s\n' "$hs" | grep -qE ' (stale_propagated|diverged|claim_broken)=[1-9]' || bad "31.3: a half was classed a mismatch: $(printf '%s' "$hs" | head -1 | cut -c1-240)"
    # the audit frames run on both devices; the pair's copies at those presents keep each card's own picture (pairs_audit)
    local fo r; fo=$(op_frame)
    [ -n "$fo" ] || { bad "31.3: the pair was not made under the audit"; return 0; }
    grep -q 'AFR_DEP_OWNPAIR_AUDIT ' "$oh_log" || bad "31.3: no AFR_DEP_OWNPAIR_AUDIT line (no audit frame after the pair went own)"
    r=$(oh_px op-audit $((fo + 1)) $(( (fo / 32 + 1) * 32 )) | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" between_bad)" = 0 ] && [ "$(field "$r" own_bad)" = 0 ] && [ "$(field "$r" own_checked)" -ge 10 ] 2>/dev/null || bad "31.3: B frames $r"
    sub_note="audits=$(field "$oh_aud" audits) ok=$(field "$oh_aud" ok) mismatch=$(field "$oh_aud" mismatch) own_history=$(field "$oh_aud" own_history); own from $fo; $r"
  }
  op_unchanged() {  # 31.4: sync and own on the same scenario: the pair stays synchronised, every B frame right
    local note="" h
    for h in sync own; do
      op_run "op-$h" WDB_AFR_HISTORY=$h
      [ -n "$oh_log" ] || continue
      local r; r=$(oh_px "op-$h" 1000000 1000000 | tail -1)
      [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" sync_checked)" -ge 40 ] 2>/dev/null || bad "31.4: $h: B frames $r"
      ! grep -qE 'AFR_DEP_OWNPAIR |AFR_DEP_IMAGE dev=D0 state=own_pair' "$oh_log" || bad "31.4: $h: pair lines: $(grep -ohE 'AFR_DEP_OWNPAIR .*' "$oh_log" | head -1 | cut -c1-160)"
      ! grep -qE "AFR_DEP_OWN .*state=own .*$op_half_re " "$oh_log" || bad "31.4: $h: a half of the ping-pong history was kept own"
      [ "$(field "$oh_tot" history)" = "$h" ] || bad "31.4: $h: history=$(field "$oh_tot" history)"
      note="$note $h: $r;"
    done
    sub_note=${note# }
  }
  op_profile() {  # 31.5: policy=own_pair on both halves with the switch at sync; policy=own on one half refuses the pair
    local prof=$logs/op-profile.profile prof2=$logs/op-profile2.profile
    mkdir -p "$logs"
    local sig='sig=2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0'
    printf 'version 1\nimage %s ord=2 policy=own_pair\nimage %s ord=3 policy=own_pair\n' "$sig" "$sig" >"$prof"
    op_run op-profile WDB_AFR_PROFILE="$prof"
    if [ -n "$oh_log" ]; then
      grep -qE "AFR_DEP_OWNPAIR dev=D0 state=pair .*why=profile" "$oh_log" || bad "31.5: the policy=own_pair halves did not pair: $(grep -ohE 'AFR_DEP_OWNPAIR .*|AFR_PROFILE_ERROR .*' "$oh_log" | head -2 | cut -c1-200)"
      [ "$(grep -cE "AFR_DEP_IMAGE dev=D0 state=tracked $sig ord=[23] .*policy=own_pair" "$oh_log")" = 2 ] || bad "31.5: AFR_DEP_IMAGE policy=own_pair lines"
      local fo; fo=$(op_frame)
      local r; r=$(oh_px op-profile $(( ${fo:-0} + 1 )) $(( (${fo:-0} / 32 + 1) * 32 )) | tail -1)
      [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" between_bad)" = 0 ] && [ "$(field "$r" own_bad)" = 0 ] && [ "$(field "$r" own_checked)" -ge 10 ] 2>/dev/null || bad "31.5: B frames $r"
      sub_note="own_pair from frame ${fo:-?}; $r"
    fi
    printf 'version 1\nimage %s ord=2 policy=own\nimage %s ord=3 policy=transfer\n' "$sig" "$sig" >"$prof2"
    op_run op-profile2 WDB_AFR_PROFILE="$prof2" WDB_AFR_HISTORY=own_pairs
    if [ -n "$oh_log" ]; then
      grep -qE "AFR_DEP_OWNPAIR dev=D0 state=refused .*why=profile" "$oh_log" || bad "31.5: policy=own on one half did not refuse the pair: $(grep -ohE 'AFR_DEP_OWNPAIR .*' "$oh_log" | head -2 | cut -c1-200)"
      ! grep -qE 'AFR_DEP_IMAGE dev=D0 state=own_pair' "$oh_log" || bad "31.5: a pair made against policy=own"
      sub_note="$sub_note; policy=own on one half: refused"
    fi
  }
  op_pattern() {  # 31.6: a frame pattern that is not alternate (aabb): each device writes both halves, nothing pairs, every B frame right
    op_run op-aabb WDB_AFR_HISTORY=own_pairs WDB_AFR_PATTERN=aabb
    [ -n "$oh_log" ] || return 0
    ! grep -qE 'AFR_DEP_IMAGE dev=D0 state=own_pair' "$oh_log" || bad "31.6: a pair under aabb"
    local r; r=$(oh_px op-aabb 1000000 1000000 | tail -1)
    [ "$(field "$r" sync_bad)" = 0 ] && [ "$(field "$r" sync_checked)" -ge 20 ] 2>/dev/null || bad "31.6: B frames $r"
    sub_note="$r"
  }
  step31() {
    run_sub 31.1 "own_pairs on a ping-pong history: paired once, never copied across again; B frames: two interleaved accumulations" op_pairs
    run_sub 31.2 "the self-check of every frame against the own-pairs picture; a missed same-card copy and a stray cross-card copy both fail the picture check" op_every
    run_sub 31.3 "own_pairs under the audit: own_history, no mismatch, nothing promoted" op_audit
    run_sub 31.4 "sync and own unchanged on the same scenario: the pair stays synchronised, every B frame right" op_unchanged
    run_sub 31.5 "a profile: policy=own_pair on both halves pairs them with the switch at sync; policy=own on a half refuses" op_profile
    run_sub 31.6 "a frame pattern that is not alternate (aabb): nothing pairs, every B frame right" op_pattern
  }

  ln_noise() {  # 29.6
    local label=ln-noise f afr_w=128 afr_h=72 afr_frames=1600 afr_smoke_extra=("${ln_args[@]}" --gl-hist-extra 3 --gl-rt-layout sampled)
    ln_prof=$logs/$label/learned.profile; mkdir -p "$logs/$label"
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_SMOKE_SELFCHECK=0 WDB_AFR_LEARN=1 WDB_AFR_LEARN_FRAMES=8 \
      WDB_AFR_LEARN_SETTLE=4 WDB_AFR_LEARN_BASELINE=12 WDB_AFR_LEARN_GROUP=8 WDB_AFR_LEARN_RETRY_FRAMES=30 WDB_TEST_LEARN_NOISE=300:6 WDB_AFR_LEARN_OUT="$ln_prof"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    f=$(grep -l 'AFR_LEARN_INIT ' "$logs/$label"/layer-*.log 2>/dev/null | xargs grep -l 'AFR_SWAPCHAIN ' 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "29.6: no layer log"; return 0; }
    grep -q 'AFR_LEARN state=baseline .*exact=0 ' "$f" || bad "29.6: the baseline was not noisy: $(grep -ohE 'AFR_LEARN state=baseline .*' "$f" | head -1)"
    local sum; sum=$(grep -ohE 'AFR_LEARN_SUMMARY .*why=exit .*' "$f" | tail -1)
    [ "$(field "$sum" needed)" = 2 ] && [ "$(field "$sum" uncertain)" = 0 ] && [ "$(field "$sum" untested)" = 0 ] || bad "29.6: $(printf '%s' "$sum" | cut -c1-200)"
    [ "$(grep ' policy=transfer ' "$ln_prof" | grep -cE "$ln_sig_re")" = 2 ] && [ "$(grep -c ' policy=transfer ' "$ln_prof")" = 2 ] || bad "29.6: the needed images are not the two histories"
    local nr; nr=$(grep -c 'AFR_LEARN_RETRY .*control=0 ' "$f")
    [ "$nr" -ge 3 ] || bad "29.6: $nr retries (expected the uncertain images tried again)"
    grep -qE 'AFR_LEARN_RESULT .*result=not_needed .*retries=0/3/0' "$f" || bad "29.6: no image settled as not needed by three agreeing retries"
    grep -qE 'AFR_LEARN state=repair dev=D[0-9]+ frame=[0-9]+ images=([7-9]|[1-9][0-9])' "$f" || bad "29.6: the repair did not reach the images: $(grep -ohE 'AFR_LEARN state=repair .*' "$f" | head -1 | cut -c1-120)"
    sub_note="retries=$nr $(printf '%s' "$sum" | grep -oE '(needed|uncertain|not_needed|retries|retry_controls|repair_extra)=[0-9]+' | tr '\n' ' ')frame=$(field "$sum" frame)"
  }
  ln_uncertain() {  # 29.7
    local src=$logs/ln-attachment.profile prof=$logs/ln-uncertain.profile line bad_n
    [ -s "$src" ] || { bad "29.7: no learned profile (29.1)"; return 0; }
    line=$(grep -nE " policy=transfer .*" "$src" | grep -E "ord=2 " | head -1 | cut -d: -f1)
    [ -n "$line" ] || { bad "29.7: the learned profile has no transfer line for ord=2"; return 0; }
    awk -v n="$line" 'NR == n { sub(/ policy=transfer when=written/, " policy=transfer when=written evidence=uncertain") } { print }' "$src" >"$prof"
    ln_owner ln-unc-transfer attachment WDB_AFR_PROFILE="$prof"
    bad_n=$(printf '%s\n' "$ln_px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${bad_n:-x}" = 0 ] || bad "29.7: transfer: B frames $ln_px (expected right)"
    grep -qE 'AFR_DEP_IMAGE dev=D0 state=tracked .*ord=2 .*evidence=uncertain' "$ln_log" || bad "29.7: transfer: no AFR_DEP_IMAGE ... evidence=uncertain"
    local note="transfer: $ln_px"
    ln_owner ln-unc-discard attachment WDB_AFR_PROFILE="$prof" WDB_AFR_PROFILE_UNCERTAIN=discard
    grep -qE 'AFR_DEP_IMAGE dev=D0 state=left_out .*ord=2 .*evidence=uncertain' "$ln_log" || bad "29.7: discard: the uncertain image was not left out"
    bad_n=$(printf '%s\n' "$ln_px" | grep -oE 'bad=[0-9]+' | cut -d= -f2)
    [ "${bad_n:-0}" -gt 0 ] || bad "29.7: discard: B frames $ln_px (expected wrong: the image is needed)"
    grep -qE 'AFR_DEP_PROFILE_PROMOTED .*ord=2 ' "$ln_log" || bad "29.7: discard: the audit did not promote the image"
    [ "$(field "$ln_tot" profile_uncertain)" = discard ] || bad "29.7: profile_uncertain=$(field "$ln_tot" profile_uncertain)"
    sub_note="$note; discard: $ln_px promoted=$(field "$ln_tot" profile_promoted)"
  }
  ln_levels() {  # 29.8
    local label=ln-levels f afr_w=128 afr_h=72 afr_frames=600 afr_smoke_extra=("${ln_args[@]}" --gl-mips on)
    ln_prof=$logs/$label/learned.profile; mkdir -p "$logs/$label"
    afr_run "$label" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_SMOKE_SELFCHECK=0 WDB_AFR_LEARN=1 WDB_AFR_LEARN_FRAMES=8 \
      WDB_AFR_LEARN_SETTLE=4 WDB_AFR_LEARN_BASELINE=12 WDB_AFR_LEARN_GROUP=8 WDB_AFR_LEARN_OUT="$ln_prof"
    assert_smoke "$label" "$logs/$label/stdout.txt" "$afr_rc" afr_gamelike
    f=$(grep -l 'AFR_LEARN_INIT ' "$logs/$label"/layer-*.log 2>/dev/null | xargs grep -l 'AFR_SWAPCHAIN ' 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "29.8: no layer log"; return 0; }
    local sum; sum=$(grep -ohE 'AFR_LEARN_SUMMARY .*why=exit .*' "$f" | tail -1)
    [ "$(field "$sum" needed)" = 4 ] && [ "$(field "$sum" uncertain)" = 0 ] && [ "$(field "$sum" untested)" = 0 ] || bad "29.8: $(printf '%s' "$sum" | cut -c1-200)"
    local m4='sig=2d:R8G8B8A8_UNORM:128x72x1:m4:l1:s1:u0x17:f0x0:t0'
    grep -qE "^image $m4 ord=0 policy=transfer when=written need_mips=0 " "$ln_prof" || bad "29.8: the first mip image is not need_mips=0: $(grep "$m4 ord=0" "$ln_prof" | head -1 | cut -c1-160)"
    grep -qE "^image $m4 ord=1 policy=transfer when=written need_mips=3 " "$ln_prof" || bad "29.8: the second mip image is not need_mips=3: $(grep "$m4 ord=1" "$ln_prof" | head -1 | cut -c1-160)"
    [ "$(grep -cE "^image $m4 ord=[01] policy=transfer when=written # the same image" "$ln_prof")" = 2 ] || bad "29.8: no plain transfer line after each need_mips line"
    [ "$(grep ' policy=transfer ' "$ln_prof" | grep -cE "$ln_sig_re")" -ge 2 ] || bad "29.8: the two histories are not needed"
    # W12-F4: the table counts what owner mode copies of an image learned level by level (29.9's AFR_DEP_IMAGE bytes: 36864 and 576)
    local bc0 bc1
    bc0=$(grep -ohE "AFR_LEARN_TABLE .*$m4 ord=0 result=needed .*" "$f" | tail -1 | grep -oE 'bytes_copied=[0-9]+')
    bc1=$(grep -ohE "AFR_LEARN_TABLE .*$m4 ord=1 result=needed .*" "$f" | tail -1 | grep -oE 'bytes_copied=[0-9]+')
    [ "$bc0 $bc1" = "bytes_copied=36864 bytes_copied=576" ] || bad "29.8: bytes_copied of the mip images: '$bc0 $bc1' (expected 36864 and 576, what owner mode copies)"
    # measurement D: every needed image of this scenario is redrawn in full at each write: every 64x64 tile changes
    local tt; tt=$(grep -ohE 'AFR_LEARN_TABLE .*result=needed .*' "$f" | tail -4 | grep -oE 'tiles_changed_pct=[^ ]+' | sort | uniq -c | tr -s ' ' | tr '\n' ';')
    [ "$tt" = " 4 tiles_changed_pct=100.0/100.0/100.0;" ] || bad "29.8: tiles_changed_pct of the needed images: $tt (expected 100.0/100.0/100.0 for all four)"
    sub_note="tiles: $tt $(grep -ohE 'AFR_LEARN_LEVELS .*needed=[^ ]+' "$f" | grep -oE 'ord=[0-9]+ dim=[a-z]+ count=[0-9]+ needed=[^ ]+' | tr '\n' ';') trials=$(field "$sum" trials) level_trials=$(field "$sum" level_trials)"
  }
  ln_levels_owner() {  # 29.9
    local src=$logs/ln-levels/learned.profile whole=$logs/ln-levels-whole.profile note="" bps rt
    [ -s "$src" ] || { bad "29.9: no learned profile (29.8)"; return 0; }
    grep -v 'need_mips=' "$src" >"$whole"
    local -A b=()
    for rt in default whole levels; do
      local afr_w=128 afr_h=72 afr_frames=80 afr_smoke_extra=("${ln_args[@]}" --gl-mips on) e=()
      case $rt in whole) e=(WDB_AFR_PROFILE="$whole") ;; levels) e=(WDB_AFR_PROFILE="$src") ;; esac
      afr_run "ln-lv-$rt" afr_gamelike "${afr_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_SMOKE_SELFCHECK=0 WDB_AFR_AUDIT=5 "${e[@]}"
      assert_smoke "ln-lv-$rt" "$logs/ln-lv-$rt/stdout.txt" "$afr_rc" afr_gamelike
      local f; f=$(grep -l 'AFR_FRAME ' "$logs/ln-lv-$rt"/layer-*.log 2>/dev/null | head -1)
      [ -n "$f" ] || { bad "29.9: $rt: no layer log"; continue; }
      local px; px=$(gl_owner_px "ln-lv-$rt" | tail -1)
      printf '%s' "$px" | grep -qE 'checked=[1-9][0-9]* bad=0' || bad "29.9: $rt: B frames $px"
      local aud; aud=$(grep -ohE 'AFR_AUDIT_STATS .*' "$f" | head -1)
      [ "$(field "$aud" mismatch)" = 0 ] && [ "$(field "$aud" audits)" -ge 1 ] 2>/dev/null || bad "29.9: $rt: audit $(printf '%s' "$aud" | cut -c1-120)"
      bps=$(field "$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | head -1)" bytes_per_sync); b[$rt]=$bps
      note="$note $rt: bytes/sync=$bps $px audit=$(field "$aud" ok)/$(field "$aud" audits);"
      if [ "$rt" = levels ]; then
        grep -qE 'AFR_DEP_IMAGE dev=D0 state=tracked .*m4:.* ord=0 .*mip_mask=0x1 ' "$f" && grep -qE 'AFR_DEP_IMAGE dev=D0 state=tracked .*m4:.* ord=1 .*mip_mask=0x8 ' "$f" \
          || bad "29.9: the mip images were not tracked with mip_mask=0x1 / 0x8"
      fi
    done
    [ "${b[levels]:-0}" -lt "${b[whole]:-0}" ] 2>/dev/null && [ "${b[whole]:-0}" -lt "${b[default]:-0}" ] 2>/dev/null \
      || bad "29.9: bytes per sync levels=${b[levels]:-?} whole=${b[whole]:-?} default=${b[default]:-?} (expected levels < whole < default)"
    sub_note=${note# }
  }
  step29() {
    run_sub 29.1 "learning run on afr_gamelike (LOAD-bound targets): exactly the two histories found, both layouts, groups of 8 and one at a time, with and without the extra images" ln_learn_all
    run_sub 29.2 "owner ab with the learned profile: every B frame right, audit clean (29.3: fewer bytes per sync than the default)" ln_with_profile
    run_sub 29.4 "negative control: a history wrongly left out: wrong B frames, the audit promotes it, right afterwards" ln_negative
    run_sub 29.5 "the knob off changes nothing; under exec=owner it warns and stays off" ln_off_quiet
    run_sub 29.6 "ruling 64: a noisy pair: uncertain images tried again against control trials and settled; the wider repair" ln_noise
    run_sub 29.7 "ruling 64: evidence=uncertain under WDB_AFR_PROFILE_UNCERTAIN=transfer and discard" ln_uncertain
    run_sub 29.8 "ruling 65: level by level: need_mips=0 and need_mips=3 found exactly on --gl-mips" ln_levels
    run_sub 29.9 "ruling 65: owner mode copies only the needed levels: B frames right, audit clean, fewer bytes" ln_levels_owner
  }

  mkdir -p "$logs"
  rm -rf "${logs:?}"/* 2>/dev/null || true
  step_ok=1
  build_all || { echo "BUILD FAILED"; exit 1; }
  install_manifest
  run_step 1 "build, unit tests, gen.py --check" step1
  run_step 2 "afr scenarios without the layer" step2
  run_step 3 "afr scenarios under WDB_MODE=mirror" step3
  run_step 4 "WDB_MODE=afr, exec=both (the mirror oracle)" step4
  run_step 5 "WDB_MODE=afr, exec=owner (alternate frame rendering)" step5
  run_step 6 "WDB_MODE=afr with a stalled device B" step6
  run_step 7 "Stage 2b: the deferred present" step7
  run_step 8 "Stage 2b: device B fails under the deferred present" step8
  run_step 9 "window size and the full-size handover scenario" step9
  run_step 10 "the Stage 2b transport (self-test, selection, fallback, bench)" step10
  run_step 11 "two-device ICD: driver faults on B during AFR" step11
  run_step 12 "Stage 2b: the pacer on the present thread" step12
  run_step 13 "device B abandoned at teardown" step13
  run_step 14 "Stage 2b: the dependency recon (WDB_AFR_REPORT)" step14
  run_step 15 "Stage 2b P4: results from the device that did the work" step15
  run_step 16 "Stage 2b P10: CPU-written cached memory reaches B" step16
  run_step 17 "Stage 2b wave 2: the present lane (stale layouts, validation at depth 2, frame age, the gate)" step17
  run_step 18 "Stage 2b wave 2: P9, the layer's own present queue (same-family stand-in)" step18
  run_step 19 "Stage 2b P6: dependency synchronisation (profile, sync at present)" step19
  run_step 20 "Stage 2b P6: the dependency audit (WDB_AFR_AUDIT)" step20
  run_step 21 "the WDB_LIVE switch: off mid-run, off then on, WDB_MODE=off" step21
  run_step 22 "afr_gamelike: the game-like workload (both + verify, owner with and without dependency sync, mirror)" step22
  run_step 23 "WDB_VSYNC: the present mode override (mirror, afr, app, malformed, recon)" step23
  run_step 24 "ruling 57: the overlapped history copy (WDB_AFR_DEPSYNC_WAIT=gpu): steps 19-22 again, failure paths, idle, teardown" step24
  run_step 25 "ruling 58: packed transfers (WDB_AFR_XFER_PACK=auto): steps 5, 7, 19, 20, 22 again, drop, overlap, validation, bench" step25
  run_step 26 "ruling 60: GPU buffer writes on both devices (WDB_AFR_BUFWRITE), afr_bufstate" step26
  run_step 27 "ruling 61: sparse resources on both devices (wdb_smoke sparse)" step27
  run_step 28 "review F3: GPU writes into shadowed upload memory on evidence; the wrapper's image format bits" step28
  run_step 29 "ruling 63: the learning run (WDB_AFR_LEARN): find the images a frame really carries, profile, owner mode" step29
  run_step 30 "ruling 66: each card keeps its own history (WDB_AFR_HISTORY=own)" step30
  run_step 31 "ruling 68.10: own history for ping-pong pairs (WDB_AFR_HISTORY=own_pairs)" step31
  run_step 32 "ruling 67 as reviewed: the copy-in at the first touch (WDB_AFR_DEPSYNC_AT=touch)" step32
  run_step 40 "pair mode M1 stages 1-2: entry, tags, the mock, fallback, the switch, the twin, DRY mode, placement, statistics" step40
  run_step 41 "pair mode M1 stage 3: shadow timelines, attribution on other queues, empty batches, idles, recreation (the mock's ordering model)" step41

  say "per-scenario results"
  for f in "${summary_files[@]}"; do
    printf '%s\n' "-- ${f#"$logs"/}"
    grep -E '^SMOKE scenario=' "$f" | sed 's/^SMOKE scenario=//' | cut -c1-200 || true
  done
  say "summary"
  printf '%-6s %-5s %-50s %s\n' STEP RESULT CHECK DETAIL
  for local_row in "${rows[@]}"; do
    IFS='|' read -r r_id r_res r_title r_note <<<"$local_row"
    printf '%-6s %-5s %-50s %s\n' "$r_id" "$r_res" "$r_title" "$r_note"
  done
  if [ "$failed" -eq 0 ]; then echo "test-afr-lavapipe: PASS"; exit 0; fi
  echo "test-afr-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: build the (cached) image, then run this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-afr-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-mirror-lavapipe:$sum

# Portable hard timeout for host-side commands (macOS has no timeout(1)).
host_timeout() {
  local secs=$1; shift
  if command -v timeout >/dev/null 2>&1; then timeout "$secs" "$@"; return; fi
  if command -v gtimeout >/dev/null 2>&1; then gtimeout "$secs" "$@"; return; fi
  "$@" & local pid=$!
  ( sleep "$secs"; kill -TERM "$pid" 2>/dev/null ) & local w=$!
  local rc=0; wait "$pid" || rc=$?
  kill "$w" 2>/dev/null || true; wait "$w" 2>/dev/null || true
  return "$rc"
}

rebuild=0
pass=()
for a in "$@"; do
  case $a in
    --rebuild-image) rebuild=1 ;;
    -h|--help) awk 'NR == 1 { next } /^#/ { print; next } { exit }' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-afr-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-afr-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-afr-lavapipe-$$
watcher=""
cleanup() {
  # the watcher is a subshell: its sleep must go too, or a pipe on this script's output (| tail) never sees EOF
  [ -n "$watcher" ] && { pkill -P "$watcher" 2>/dev/null; kill "$watcher" 2>/dev/null; } || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-afr-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-afr-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_LAVAPIPE_BUILD=$build_dir" -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" -e "WDB_BENCH_TWIN=${WDB_BENCH_TWIN:-0}" -e "WDB_BENCH_LOAD=${WDB_BENCH_LOAD:-0}" -e "WDB_DEGRADE_LOOPS=${WDB_DEGRADE_LOOPS:-40}" -e "WDB_DEGRADE_FRAMES=${WDB_DEGRADE_FRAMES:-20}" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-afr-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
