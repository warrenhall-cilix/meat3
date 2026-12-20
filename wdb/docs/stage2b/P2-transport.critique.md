# Critique of P2-transport.md

Verdict: buildable after corrections. Each correction below is binding on the builder unless the builder shows, with the code, that it is wrong (and says so in the report).

## 1. [major] Run-time fallback (T8, section 7.4) demotes the device's rung for every create_on failure except b_out_of_use, including failures that do not depend on the rung: shape:<plan reason> (format, msaa, regions, too_large, empty) and host_memory. Because plan_layout runs inside create_on, these fail the same way on every rung.

**Scenario.** The D8 package asks for a channel for an MSAA or 2-plane image, or one larger than max_alloc. The dmabuf create fails at step shape:msaa and demotes to hostptr. hostptr fails the same way and demotes to memcpy. memcpy fails and create returns null. From then on the whole device, the swapchain handover included, uses memcpy, with two AFR_XFER_FALLBACK WARNs that name a transport problem that does not exist.

**Correction.** Call plan_layout once in create(), before the ladder loop. If it fails, return null with step shape:<why> and do not demote. Treat host_memory (std::bad_alloc or nothrow new failing) and b_out_of_use as non-demoting too. Write the rule as: only a Vulkan or OS failure in a rung-specific step (p_memory, export_fd, fd_props, c_import, mmap, host_props, p_import, test_fail, and so on) demotes. Add a 7.5 sub-case or a unit test where an unsupported shape leaves xfer_fallbacks=0.

## 2. [major] Demotion can land on a rung that was never self-tested. T7 stops at the first rung that passes, so when dmabuf passes, hostptr is never tested and its prerequisites are never re-checked. T8 still demotes to 'the next rung below R', which defeats D3's rule that a rung needs a functional self-test. For the same reason the bench of section 6.5 ('every lower shared rung whose self-test passed') can never include hostptr.

**Scenario.** Two-card day: the dmabuf self-test passes. A later GTT allocation for a 2160p RGBA16F channel fails at p_memory. The device demotes to hostptr, a rung that is not proven between two amdgpu devices (risk 3). Its create may succeed and then carry wrong or torn bytes, and nothing checks them because the verify oracle only runs under exec=both. If ext_host is false or host_align is 0, the create just fails a second time and logs a second fallback.

**Correction.** In xfer::select, evaluate xfer_prereq and run the self-test for every shared rung at or below the cap. Store a per-rung passed mask in Dev, for example uint8_t ok_mask. Demotion goes to the next rung below R that has passed, or to memcpy. In the AFR_XFER line, report each rung as ok/fail/skipped with its own reason. The bench then really covers 'every lower rung that passed', and the separate kit step xfer_bench_hostptr becomes optional.

## 3. [major] On the shared rungs the producer emits only a release to FOREIGN (TRANSFER_WRITE -> 0, dst stage BOTTOM_OF_PIPE). There is no TRANSFER -> HOST / HOST_READ dependency. host_step then has the CPU read and write these bytes through the hook (AFR_FRAME pixels at DEBUG on every frame, the WDB_AFR_VERIFY compare, the test mark) and through peek(). Waiting on a fence does not make device writes visible to the host; the Vulkan spec requires a memory dependency with HOST as its destination. Stage 2a's to_host barrier did exactly this on the memcpy rung.

**Scenario.** The one-card kit runs at DEBUG with exec=both and VERIFY on the dmabuf rung. The hook reads the exporter's mapping after the fence. Under the spec's protocol those reads are not guaranteed to see the copy. On RADV today they probably do, because of end-of-submit cache flushes, but the validation result (0 VUIDs) cannot show this hazard, and a driver or kernel change could produce false verify_mismatch or wrong AFR_FRAME pixels.

**Correction.** In the 5.3 table, add to the producer recording on the shared rungs a VkMemoryBarrier or buffer barrier with family IGNORED: TRANSFER -> HOST, TRANSFER_WRITE -> HOST_READ|HOST_WRITE, placed before the release-to-FOREIGN barrier. It is only required when a hook or peek may read, but adding it always is simpler and cheap. Add it to the shared-rung golden stream in test_xfer_record.cpp.

## 4. [major] A slot state misuse is a silent no-op. record_produce, record_consume and host_step 'do nothing' when slot_step fails, and record_* return void. The client therefore submits a command buffer with no copy and presents a stale or undefined image without failing the handover. The port also leaves open who calls release_slot. The 2a A fence is per queue family (Slot::a_fence in HandoverDev), not per swapchain, and the spec only says 'after the copy-in fence is next seen signalled'.

**Scenario.** With slots=1, an application presents swapchain S once on family X and then on family Y, or the copy-in fence of family X is marked a_stuck. wait_a for family Y never covers S's earlier copy-in on X, so S's slot stays Consuming. The next record_produce is a misuse and returns having recorded nothing. B's submit runs, host_step is also a misuse, and record_consume records nothing. A presents an image that was never written. AFR_FRAME/AFR_EXPECT does not catch this: the pixel readout is inside the skipped host step, so 'chk == ho' fails only by accident.

**Correction.** Make record_produce, record_consume, host_step and release_slot return bool or VkResult, with false or VK_ERROR_UNKNOWN on misuse. The client must treat that as a handover failure (handover_fail++, turn_off(Internal)). For the 2a port, state that each per-family Slot keeps a list of the (channel, slot) pairs its last copy-in consumed, and calls release_slot on all of them when its a_fence is seen signalled. A swapchain whose slot is still Consuming on another family waits for that family's fence (bounded) before producing.

## 5. [minor] abort_slot puts every non-kBusyNone slot into Lost, and destroy treats Lost as busy on BOTH sides. A slot aborted with kBusyA (A's copy-in may be pending) therefore makes destroy see the B side as busy while B is healthy. Section 7.5 classes that as misuse and leaks the B side (AFR_XFER_LEAK side=B). The busy mask is also per channel, so one Lost slot makes destroy leak every slot's A side.

**Scenario.** An A copy-in fence times out in 2a's failure exit, giving abort_slot(kBusyA). Later release_swap calls destroy with B usable. B's buffers and memory are leaked and an AFR_XFER_MISUSE/LEAK WARN fires on a normal degrade path. The kit's 'no AFR_XFER_LEAK' style checks then trip.

**Correction.** Store the busy mask given to abort_slot in the Slot, for example Slot::lost_busy. In destroy, decide each slot and side as (busy | slot.lost_busy) & side. Only a kBusyB slot while b_usable() is a misuse.

## 6. [minor] The ImageUse values given for the handover port contradict both the spec's own field comments and 2a. Section 8 passes dst_access=0 for record_produce while saying ImageUse 'carries exactly 2a's values'. In 2a's cmd_copy_out, the 'back' barrier has srcAccess 0 and dstAccess MEMORY_READ|MEMORY_WRITE. In cmd_copy_in, the 'out' barrier has srcAccess TRANSFER_WRITE. The 'in' barriers' dstAccess (TRANSFER_READ / TRANSFER_WRITE) is implied by role. The spec never says which barrier fields come from ImageUse and which are fixed by role.

**Scenario.** An engineer copies section 8 literally (dst_access=0). The memcpy stream then differs from 2a in the back barrier's dstAccess. The golden test fails, or, if the engineer 'fixes' the reference instead, the F14 memcpy oracle is no longer byte-identical.

**Correction.** Give a table for the four image barriers. Producer 'in': src_stage/src_access from ImageUse, dst TRANSFER/TRANSFER_READ. Producer 'out': src TRANSFER with access 0 (as in 2a), dst_stage/dst_access from ImageUse. Consumer 'in': src from ImageUse, dst TRANSFER/TRANSFER_WRITE. Consumer 'out': src TRANSFER/TRANSFER_WRITE, dst from ImageUse. Change section 8's producer ImageUse to dst_access = MEMORY_READ|MEMORY_WRITE.

## 7. [minor] Claims about the memcpy rung being 'identical to 2a's make_staging' are inaccurate. 2a creates SB with usage TRANSFER_DST only and SA with usage TRANSFER_SRC only. Section 7 gives every slot buffer TRANSFER_SRC|TRANSFER_DST, which can change memoryTypeBits and therefore the picked type. Separately, make_staging and cmd_copy_out cannot simply be moved into xfer.cpp: afr_present.cpp still needs both for the verify buffer sv ('sv stays').

**Scenario.** The engineer moves make_staging and cmd_copy_out out of afr_present.cpp. The verify path no longer compiles, or gets a second copy. The '2a byte-for-byte' proof for WDB_AFR_TRANSPORT=memcpy rests on a buffer create info that differs from 2a's.

**Correction.** Memcpy rung: create the producer buffer with TRANSFER_DST and the consumer buffer with TRANSFER_SRC (2a's usages). The shared rungs may keep SRC|DST. Copy make_staging and pick_type into xfer.cpp, or expose them, and keep cmd_copy_out in afr_present.cpp for sv. Have the golden test also assert the buffer usages and memory-type indices.

## 8. [minor] The self-test and the bench run inside vkCreateDevice and are told to take aq_mutex(A queue) from P1. At that point no QueueEntry exists: register_queue runs only from hw_vkGetDeviceQueue, and the MDev is not yet published. A P1 accessor keyed on md.queues would fail or need a lookup the spec does not define. The spec also does not say what the self-test's fail_b means under WDB_B_FAIL=lost. The bench's per-transfer fence waits are not stated to be bounded, though it can hold vkCreateDevice for more than 30 s.

**Scenario.** An implementer calls P1's aq_mutex(qa) for a queue fetched via md.tab[0]->GetDeviceQueue before registration. It returns a dummy mutex, asserts, or adds an entry that register_queue later duplicates. Under the lost policy, a self-test B timeout makes the application's first call return VK_ERROR_DEVICE_LOST, although vkCreateDevice succeeded.

**Correction.** State that inside device_created no other thread can reach the device, so no aq_mutex is taken there (and amend O3 accordingly). Alternatively, require P1's aq_mutex to accept an unregistered queue handle, keyed by VkQueue in a separate map. For a self-test timeout on B, always degrade (call fail_b with the degrade semantics, or simply mark B degraded) regardless of WDB_B_FAIL, and log it. Bound every bench wait with kSelftestWaitNs, and stop the bench at the first timeout.

## 9. [minor] Some lavapipe bench sub-steps cannot run as written. 7.7: wdb_smoke has no --api flag and throws Skip when the instance or device API is below 1.2 (tools/wdb_smoke/vk.cpp). vkcube is the only option, and 'handover still works' gives no assertion that can be checked (vkcube emits no AFR_EXPECT lines). 7.6: there is no ASan lane; no -fsanitize appears anywhere in CMake or the scripts. 7.8: the expected internal_added string is taken from LOG:65 of the gap report, which is the tester's RADV run, not lavapipe.

**Scenario.** An engineer writes 7.7 around '--api 1.0' and it fails, or picks vkcube and asserts nothing. The ASan clause of 7.6 is never checked. 7.8 compares lavapipe's internal_added with a RADV string and fails, or passes by coincidence.

**Correction.** 7.7: use vkcube --c 60 under xvfb with WDB_MODE=afr. Assert AFR_XFER rung=memcpy basis=no_extensions, AFR_STATS handovers>0, handover_fail=0 and exit 0. 7.6: drop the ASan clause, or add an ASan build lane as a separate item. 7.8: record the baseline from a Stage 2a lavapipe mirror run of afr_clear, and also assert that the afr-mode string equals that baseline plus ',VK_EXT_queue_family_foreign'.

## 10. [minor] The spec narrows ARCH D3 without saying so. D3 says 'a rung that fails at run time falls to the next one'. T8 defines run time as channel creation only, and makes every transfer-time failure (submit error, timeout, verify mismatch) the client's D1 business. That may be the right call, but it is a decision ARCH made differently, and it is not in Objections.

**Scenario.** On two cards the dmabuf rung creates channels fine, but the first real transfers fail at submit or produce verify mismatches. Under the spec, AFR turns off (D1) instead of dropping to hostptr or memcpy, which is not what the lead designer expects from D3.

**Correction.** Add an objection O7 stating the narrowing and the reason (a transfer failure is indistinguishable from a B failure). Either keep it, or specify a client-reportable xfer::report_failure(md, ch, why) that demotes the live rung for future channels while the current frame takes the D1 path.

