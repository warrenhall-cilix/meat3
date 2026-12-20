# Critique of P7-pacer-twin-icd.md

Verdict: buildable after corrections. Each correction below is binding on the builder unless the builder shows, with the code, that it is wrong (and says so in the report).

## 1. [critical] Releases can reach the pacer out of order, and on_release then computes an interval that goes negative. The spec has pace_released called after aq_mutex is dropped and after D2 has released the record. The inline path calls pace_inline after its own present. Nothing orders the two pace_mu acquisitions, so unsigned d = t_release - prev_release wraps around.

**Scenario.** Single swapchain, pattern ab. The present thread presents B frame n under aq_mutex (t1), drops the lock, pops the record and is descheduled. The application's present of A frame n+1 finds the queue empty and goes inline: it takes aq_mutex, takes t2 > t1, presents, and calls pace_inline first, so prev_release = t2. Then pace_released(t1) runs. d = t1 - t2 wraps to about 1.8e19 and lands in the overflow buckets of ft_all, ft_b and win_ft. alt_num/alt_den are corrupted. prev_release moves backwards to t1, so the next B frame is metered against a stale time or flagged late. The sim's 'release times monotone' property cannot catch this, because the sim is single-threaded.

**Correction.** Require the present thread to call pace_released before it releases or pops the record, while D2 still shows the swapchain as having a queued record, so an inline present cannot start before it. Also make the Pacer defensive: on_release/on_inline ignore a frame whose frame number is <= the last released frame number, or whose t_release < prev_release. Such a frame is counted (new stat stale_releases) but records no interval and does not move prev_release. Add a unit test that feeds an out-of-order release.

## 2. [major] The A5.3 loop takes aq_mutex while the queue lock is still held. The unique_lock used for cv.wait_until is never released in the pseudo-code before 'take aq_mutex'. The spec never fixes where the queue lock sits relative to D1's aq_mutex -> bq_mutex order, and D2's application-side present naturally takes aq_mutex and then the queue lock: the 'nothing deferred' check must be atomic with the inline present.

**Scenario.** The present thread holds queue_lock after its hold loop and blocks on aq_mutex. The application thread holds aq_mutex (inline present, or the wait-only submit of a B frame) and blocks on queue_lock to push or check records. The two threads deadlock with no timeout, which violates F13 and D1.

**Correction.** State the order explicitly as aq_mutex -> queue_lock -> pace_mu (leaf), never the reverse. In the loop: after the hold, unlock the queue lock, then take aq_mutex, then t_release, copy-in, present, then pace_released (before the record is popped, see the first item). The record pop and result store retake queue_lock under or after aq_mutex in that order. next_ready's B GetFenceStatus must not run under queue_lock: copy the next record's fence handle out under the lock, drop the lock, then query.

## 3. [major] With the fence optional, next_ready() says 'true when it has none' for an A-owned queued record. That disables metering in exactly the GPU-bound steady state. The spec also does not say what happens when the A fence is not yet signalled at dequeue.

**Scenario.** Pattern ab, GPU-bound, depth 2. After B frame n, A frame n+1 is always queued. If D2 does not fence the wait-only submit, next_ready(B frame n) is always true, so every B frame is released with why=next_ready and is never held. Only the A frames get decided, with t_ready = dequeue time (ready_known=false), so the pacer meters against a time unrelated to GPU completion. If the fence exists but is unsignalled at dequeue, one engineer releases immediately and another waits without a bound.

**Correction.** Make the fence on D2's A-side wait-only submit mandatory (an interface requirement on D2, not optional). next_ready for an A record without a known-signalled fence returns false. At dequeue, the present thread waits for that A fence the same way it waits for B's copy-out fence: bounded and sliced, with no queue lock or aq_mutex held (vkWaitForFences needs no queue), and expiry is a D1 degrade as with B. t_ready is the time the wait returned.

## 4. [major] Service samples are taken from t_ready = the time the present thread observed the fence. That time is clamped from below by the previous frame's hold and release. The estimator therefore measures the pacer's own output, not GPU service, and I cannot fall below the cadence the pacer imposes.

**Scenario.** B frame n+2 finishes while the present thread is holding frame n+1 for 0.9I. Its fence is seen signalled at dequeue, after release(n+1). The sample t_ready - max(kick, last_ready[B]) includes the hold, so S_B and I drift up after any stall or overestimate, and only alpha=0.9 slowly pulls them back. A frames polled 'at dequeue' have the same bias. The unit sim feeds true t_ready, so no test sees this.

**Correction.** Add FrameIn::sample_ok. It is true only when the present thread actually blocked in the fence wait, or the first poll found the fence unsignalled, so that t_ready is an accurate completion time. If the fence was already signalled at the first look, t_ready = now is still used for the release rule, but no service sample is taken and last_ready is not advanced. Add a unit test where the sim reports t_ready late by the previous hold, and assert that I still converges to the true S/2.

## 5. [major] The t_kick fallback uses the pacer's own last on_boundary value as 'the t_boundary of frame n-1'. Under D2, on_boundary runs in the application thread at present entry, ahead of the present thread by up to the queue depth.

**Scenario.** Depth 2. The application presents frames n and n+1, calling on_boundary for each, while the present thread is still deciding frame n. Frame n had no forwarded submit, so t_kick = 0. The pacer substitutes prev_frame_boundary_ = t_boundary(n+1) or t_boundary(n), which is later than the frame's real start. start can exceed t_ready, so no sample is taken, or a too-small service is recorded, and S drifts low.

**Correction.** Have the application thread resolve the fallback when it builds the record: rec.t_kick = take_kick(md), or if that is 0, the t_boundary of the previous present on the device, read from an AfrDev atomic updated in pace_boundary. FrameIn carries the resolved value. Remove prev_frame_boundary_ from the Pacer.

## 6. [major] D2's depth-0 fallback is not covered. When minImageCount cannot be raised, B-owned frames are presented from the application's thread by today's blocking handover. A5.3 defines pacer calls only for present-thread records and for inline A frames.

**Scenario.** A surface with maxImageCount == minImageCount gives depth 0. B frames never reach the present thread, so pace_decide and pace_released are never called for them. samples[B] stays 0 and every frame reads warmup or inline. An engineer who reuses the inline call as written also passes owner 0 hard-coded ({frame, 0, ...}) for B frames, so ft_a and ft_b are mislabelled and releases_b is 0.

**Correction.** Specify the depth-0 B path: pace_boundary on entry. After the bounded handover wait, set t_ready = wait return with sample_ok as in the fourth item. Then pace_inline with owner=1 and ready_known=true, so the service sample is taken but there is no hold (why=inline). Add a unit test, and a bench sub-step if the D2 package has a knob to force depth 0.

## 7. [major] set_off() in turn_off neither wakes the present thread's hold nor converts the pending decision. The 7.3 assertion is both racy and vacuous: the existing stall injects at the first handover (frame 1), while the pacer is still in warm-up.

**Scenario.** turn_off(BIncomplete or HandoverFail) is called from the application thread while the present thread sleeps until a metered release_at. turn_off is not a D2 drain point, and nobody notifies D2's condition variable. The frame is released up to I later, and pace_released(..., Metered) logs AFR_PACE_FRAME why=metered after the AFR_OFF line and increments held after set_off. In 7.3, the prototype log shows 'AFR_OFF reason=handover frame=1'. No frame can be metered before frame 17, so 'no metered after AFR_OFF' cannot fail.

**Correction.** (a) on_release/on_inline remap why to Off (or Flush if a flush was pending) when mode_ == Off, and never count held then. (b) turn_off must call a D2 hook (afr::present_thread_kick(md) or the like) that notifies the queue CV, and the hold loop treats !a->on() as a flush. (c) 7.3 needs a stall that happens after warm-up: add WDB_TEST_B_STALL=handover:<frame>, or run 7.3 under --twin with WDBTWIN_HANG_AFTER set to a submit count past frame 20. Assert w_metered > 0 before AFR_OFF, so the 'none after' check means something.

## 8. [major] Two unit-test specifications contradict the algorithm as specified, so an engineer cannot make them pass without guessing which side is wrong.

**Scenario.** 'bunched pairs': S_A = S_B = 32 ms gives I = 16 ms, yet the test requires every interval in [0.45, 0.55] x 16 ms = 7.2-8.8 ms; the correct band is about [0.9, 1.1] x I = 14.4-17.6 ms. 'cpu-bound stretch': GPUs 10 ms each gives I = 5 ms; the second stretch has cadence 8 ms, so c_app (8) is never < 1.1 x I (5.5), gpu_bound stays false, and 'metered resumes within 24 frames' can never happen.

**Correction.** bunched pairs: intervals in [0.45, 0.55] x 32 ms (that is, I +- 10 %). cpu-bound stretch: the second stretch must ask for a cadence faster than the pair (for example 3 ms, throttled to about 5 ms by L and the simulated D2 depth bound), so that the observed c_app is about I < 1.1 x I. State in the test that c_app is measured from the simulated (blocked) boundaries.

## 9. [major] Bench 7.1 has no assertion that the metered path ever ran, so it passes with zero holds. Its equality check also compares a per-device count with a process-global one.

**Scenario.** afr_clear and afr_draw run with depth 1 (sc_afr.cpp run_afr(..., 1)): the application waits for frame k-1 before submitting frame k. On lavapipe, nearly every frame can then be late, next_ready or warmup, and 'hold_us <= I_us + 5000' holds trivially. 'releases == AFR_STATS frames' uses the global Stats::frames (afr::stats() is process-wide), which counts every device in the process, while releases is per device.

**Correction.** In 7.1, require w_metered > 0 in every scenario, and held > 0 at least in afr_inflight (depth 2). If lavapipe cannot produce a hold, add a test-only knob that pads B's t_ready, or state openly that holds are covered by unit tests only. Compare releases with AFR_STATS frame= (per device), not frames=.

## 10. [major] T.2's expected selection under WDBTWIN_SWAP=1 is wrong. The twin fakes VK_EXT_pci_bus_info, so the Vulkan loader's Linux physical-device sort (by type, then PCI bus; disabled with VK_LOADER_DISABLE_SELECT=1) reorders the application's devices. The layer's own direct (loaderless) twin instance keeps the swapped order.

**Scenario.** With the loader sorting, the application still gets 0000:01:00.0 (twin 0) as A. The layer's private twin instance enumerates [twin1, twin0], so A is index 1 and B is twin 1 at index 0: selected=0:0 b_bdf=0000:02:00.0. Without the sort, A = twin 1 and B = twin 0 at index 1: selected=0:1 b_bdf=0000:01:00.0. Neither matches the spec's 'selected=0:0 b_bdf=0000:01:00.0', and in the sorted case 'A is twin 1' is never exercised.

**Correction.** Run T.2 with VK_LOADER_DISABLE_SELECT=1 (verify the variable name against loader 1.4.309 in the image), or with WDBTWIN_PCI=0. Assert what that order produces: A's deviceUUID ends in 'T1', 'selected=0:1 b_bdf=0000:01:00.0' (PCI on). Add a check of which twin the application actually got, from wdb_smoke's device-name line ('[twin 1]').

## 11. [minor] Smaller wrong claims and lifetime gaps in the integration section.

**Scenario.** (1) mono_ns() is not in common/log.h: the layer's copy is declared in src/layer/mirror/state.h, and the common one is internal to log.cpp. An engineer who includes common/log.h does not compile. (2) device_free deletes the pacer, but the spec does not require the present thread to be joined first. A late pace_released after device_free is a use-after-free. (3) log_stats can run concurrently for 'periodic' and 'forced', so two readers each clear() the window histograms, and win_* in one line can be double-counted or lost. (4) 'win_* since the previous AFR_PACE line of the process' contradicts per-device PaceStats.

**Correction.** (1) Cite src/layer/mirror/state.h mono_ns(). (2) Make it a stated precondition that D2's present thread is joined in afr::device_destroying (before log_stats 'destroy'), and that device_free only deletes after that. (3) Have log_stats take pace_mu briefly to snapshot and clear the window fields: a leaf lock, sub-microsecond, no log under it. (4) Say 'of this device'.

## 12. [minor] The fault semantics of WDBTWIN_HANG_AFTER are not those of a hang. After the trigger the twin answers VK_NOT_READY / VK_TIMEOUT for every fence, including fences that really signalled before the trigger. vkQueueWaitIdle/vkDeviceWaitIdle sleep 5 s, which is not tied to the call's own semantics. 'After the n-th submit, that call and every later' is ambiguous between n and n+1 in both fault knobs.

**Scenario.** The layer's B idle probe and fences from pre-hang frames never read as signalled. The teardown drain then always abandons B (MIRROR_B_ABANDONED), which T.7 does not expect. A B fence signalled before the trigger reports TIMEOUT, so the degrade fires on a frame that had actually completed. That is not a real GPU hang and can mislead D2's 'B failing with records queued' tests.

**Correction.** For HANG: drop (do not forward) submits from the trigger on, and forward fence and semaphore queries to lavapipe unchanged with the caller's timeout. Fences of dropped submits then never signal, and earlier ones behave honestly. Keep the 5 s DEVICE_LOST only for vkDeviceWaitIdle/vkQueueWaitIdle when a dropped submit exists. Define 'the n-th submit is the first affected', and make T.7's expected lines (MIRROR_B_ABANDONED allowed or not) explicit.

