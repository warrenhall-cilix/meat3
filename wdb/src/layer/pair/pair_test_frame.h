/* TEST PROTOCOL between a test program (wdb_smoke with WDB_SMOKE_PAIR_FRAMES=1), the WDB layer's pair mode and the pair mock
 * (tests/pair_icd): the program states which of its frames a submit batch or a present belongs to, so the mock can check the
 * layer's tags against the program's own frame numbers, not against a present count of its own (DESIGN-REVIEW.md PMR-11).
 *
 * - The program chains it FIRST in VkSubmitInfo::pNext / VkSubmitInfo2::pNext / VkPresentInfoKHR::pNext.
 * - The layer keeps it (a copy of the whole struct), right after its own VkPairSubmitInfoWDB, on every driver batch it makes from
 *   that application batch: its own empty and sink batches included.
 * - The mock removes it (and the tag) before lavapipe sees the chain.
 * Never sent to a real driver: wdb_smoke chains it only when WDB_SMOKE_PAIR_FRAMES=1, which only the lavapipe bench sets.
 *
 * frame: the program's frame number, counted from 0 as its presents are (frame k's work is submitted after its k-th present
 * and before its (k+1)-th; frame k's present is the (k+1)-th). The layer's pair-mode frame clock counts the same way.
 *
 * Stage 3 (the shadow timelines): the program also states what the batch waits for and signals, as it made them, so the mock can
 * check the layer's rewrite against the program's own intent (every wait still satisfied for the card that runs the work; the
 * signals on the last driver batch made from the batch, merged):
 *   batch            a number unique to this application batch in the process (0: not given; then the lists below are ignored)
 *   waitCount ...    the batch's waits: semaphore and value (the value is ignored for a binary semaphore)
 *   signalCount ...  the batch's signals
 * The pointers point into the program's own arrays and are valid for the duration of the call.
 * SPDX-License-Identifier: MIT */
#ifndef WDB_PAIR_TEST_FRAME_H
#define WDB_PAIR_TEST_FRAME_H

#include <stdint.h>
#include <vulkan/vulkan_core.h>

#define VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB ((VkStructureType)0x57444210)

typedef struct VkPairTestFrameWDB {
    VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB */
    const void* pNext;
    uint64_t frame;
    /* stage 3 */
    uint64_t batch;
    uint32_t waitCount;
    const VkSemaphore* pWaits;
    const uint64_t* pWaitValues; /* waitCount entries, or NULL (all binary) */
    uint32_t signalCount;
    const VkSemaphore* pSignals;
    const uint64_t* pSignalValues; /* signalCount entries, or NULL */
} VkPairTestFrameWDB;

/* Pair mode stage 0 (SUBLIST-DESIGN.md 8, item 4): the layer's per-command class, exported to the pair mock for its independent check.
 * The mock offers "vkCmdPairTestClassWDB" through vkGetDeviceProcAddr only with WDBPAIR_SEG=1 (a real driver never offers it); the layer
 * (with its class model on: WDB_PAIR_SEGMODEL=1 or WDB_PAIR_DIAG_SEGTIME=1) calls it right before it passes each classed command down,
 * with the command's class (1 OWNER, 2 BOTH: VK_PAIR_CLASS_*_WDB of the proposed spec 5 plus one) and its kind (pair_logic.h CKind:
 * 1 draw, 2 dispatch, 3 trace, 4 copy / fill / update into a buffer, 5 into an image, 6 image-to-buffer, 7 query-result copy,
 * 8 timestamp, 9 query begin / end / reset, 10 marker, 11 structure build / update, 12 structure copy, 13 structure property write,
 * 14 clear attachments, 15 execute commands). The mock pairs it with the next command of that kind it sees on that command buffer.
 * Class 0 (VK_PAIR_TEST_CLASS_LAYER_WDB, round 7) marks the next command as the layer's OWN (WDB_PAIR_DIAG_SEGTIME's timestamps and
 * pool resets written into the application's command buffer): not an application command, never checked. */
#define VK_PAIR_TEST_CLASS_LAYER_WDB 0u
#define VK_PAIR_TEST_CLASS_OWNER_WDB 1u
#define VK_PAIR_TEST_CLASS_BOTH_WDB 2u
typedef void (VKAPI_PTR *PFN_vkCmdPairTestClassWDB)(VkCommandBuffer commandBuffer, uint32_t pairClass, uint32_t kind);

#endif
