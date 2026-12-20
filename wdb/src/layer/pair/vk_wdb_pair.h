/*
 * WDB pair mode: the private interface of a VkDevice backed by two identical cards (RADV, RADV_PAIR=<pci of card B>).
 * This header is self-contained so that a layer can include a copy of it (INTERFACE.md documents it).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VK_WDB_PAIR_H
#define VK_WDB_PAIR_H

#include <stdint.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VK_WDB_PAIR_SPEC_VERSION   6
#define VK_WDB_PAIR_EXTENSION_NAME "VK_WDB_pair"

/* Private structure types, outside every range Khronos hands out (0x57444200 = "WDB\0"). */
#define VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB ((VkStructureType)0x57444200)
#define VK_STRUCTURE_TYPE_PAIR_DEVICE_INFO_WDB ((VkStructureType)0x57444201)

/* targetMask bits. 0 = untagged: the driver default (both cards; RADV_PAIR_TARGET=a makes it card A). */
#define VK_PAIR_TARGET_A_BIT_WDB    0x1u
#define VK_PAIR_TARGET_B_BIT_WDB    0x2u
#define VK_PAIR_TARGET_BOTH_WDB     0x3u

/* signalScope */
#define VK_PAIR_SIGNAL_SCOPE_MERGED_WDB    0u /* default: a signal means "done on every card this queue has used" */
#define VK_PAIR_SIGNAL_SCOPE_THIS_CARD_WDB 1u /* a signal means "done on the card(s) this submit ran on" */
/* spec version 4: a signal means "this queue's work on card A (B) up to and including this batch is done" (already
 * true when this queue never used that card). Also valid in VkPairSubmitInfoWDB::signalScope (then for the fence), but
 * there (round 8, REVIEW7 F1) the scope also covers every card that ran the batch: a scope taken from the batch's
 * signalScope (the thread / present tag included), and so the fence, never completes before the batch's own work. Only
 * VkPairBatchInfoWDB::pSignalScopes may name a scope narrower than the cards that ran the batch. */
#define VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB    2u
#define VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB    3u

/* Chained into VkSubmitInfo::pNext, VkSubmitInfo2::pNext (per batch) or VkPresentInfoKHR::pNext (the target of the
 * present's own copy, the PRIME blit). Read when the call is made, never later. */
typedef struct VkPairSubmitInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB */
   const void *pNext;
   uint32_t targetMask;   /* VK_PAIR_TARGET_*; 0 = untagged */
   uint32_t signalScope;  /* VK_PAIR_SIGNAL_SCOPE_* */
   VkBool32 waitOtherCard; /* before running on a card, wait for everything submitted earlier to this queue on the
                              other card */
} VkPairSubmitInfoWDB;

typedef struct VkPairDeviceInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_DEVICE_INFO_WDB */
   void *pNext;
   uint32_t cardCount;      /* 2 when the device is paired, 1 when pairing fell back to card A alone */
   char pciAddress[2][16];  /* "0000:03:00.0" (card A), "0000:07:00.0" (card B); "" when absent */
   VkBool32 cardLost[2];    /* a submit to that card failed, or the kernel reports a reset of its context */
   VkBool32 deviceLost;     /* the VkDevice is lost (any cause, including a refused B-only submit) */
   uint64_t fallbackSubmits; /* submits for both cards run on card A only because an object is absent on card B */
   uint64_t refusedSubmits;  /* B-only submits refused (device lost): an object absent on card B, card B diverged, or
                                the untagged default is card A */
   /* spec version 3 (ruling 72b). Later additions come as structures chained into pNext, never as new fields here. */
   VkBool32 diverged;        /* card B missed work: a submit for both cards (or an untagged one) ran on card A alone.
                                Sticky: from then on every submit for card B alone is refused with
                                VK_ERROR_DEVICE_LOST, and one for both cards runs on card A alone. */
   uint32_t untaggedTarget;  /* VK_PAIR_TARGET_BOTH_WDB, or VK_PAIR_TARGET_A_BIT_WDB with RADV_PAIR_TARGET=a (then
                                every submit for card B alone is refused) */
   uint32_t aOnlyObjects;    /* card-A-only objects alive now (imports, stock placement, the test object); while any
                                exists no submit reaches card B */
} VkPairDeviceInfoWDB;

/* Found with vkGetDeviceProcAddr(device, "vkGetPairInfoWDB"); NULL when the device is not a pair device. */
typedef VkResult(VKAPI_PTR *PFN_vkGetPairInfoWDB)(VkDevice device, VkPairDeviceInfoWDB *pInfo);

/* spec version 4 (round 7). Chained into VkSubmitInfo::pNext or VkSubmitInfo2::pNext (anywhere in the chain, next to
 * or after VkPairSubmitInfoWDB), one per batch; read when the call is made. A spec-3 driver ignores it.
 * - flags: VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB: a batch WITHOUT command buffers acts on the cards of its
 *   VkPairSubmitInfoWDB::targetMask only (design request D7): its waits are put on those cards' queues only, and its
 *   this-card signals mean those cards' work on this queue. Without the bit (or without a target) such a batch acts on
 *   both cards, as in spec 3. Never a kernel job either way.
 * - pSignalScopes[i] (VK_PAIR_SIGNAL_SCOPE_*) is the scope of the batch's i-th signal semaphore
 *   (VkSubmitInfo2::pSignalSemaphoreInfos[i] or VkSubmitInfo::pSignalSemaphores[i]); semaphores at or past
 *   signalScopeCount, and the fence, use VkPairSubmitInfoWDB::signalScope, widened to the cards that ran the batch
 *   (round 8). At most VK_PAIR_MAX_SIGNAL_SCOPES_WDB
 *   entries are honoured; a larger count makes the submit fail with VK_ERROR_DEVICE_LOST (one line).
 *   Batches carrying this structure are never merged with a neighbour by the runtime. */
#define VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB ((VkStructureType)0x57444203)
#define VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB    0x1u
#define VK_PAIR_MAX_SIGNAL_SCOPES_WDB         64u
typedef struct VkPairBatchInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB */
   const void *pNext;
   uint32_t flags;            /* VK_PAIR_BATCH_*_BIT_WDB */
   uint32_t signalScopeCount; /* 0: every signal uses VkPairSubmitInfoWDB::signalScope */
   const uint32_t *pSignalScopes;
} VkPairBatchInfoWDB;

/* spec version 5 (round 10c, REVIEW10B R10B-L1): an OUTPUT structure chained into VkPairDeviceInfoWDB::pNext (anywhere in
 * the chain) before vkGetPairInfoWDB; the driver fills it. A spec-4 driver leaves it untouched: the caller zeroes it and
 * reads it only when the device lists VK_WDB_pair with specVersion >= 5. Nothing else of spec 4 changes.
 * - noImplicitCrossCardWait: VK_TRUE when the driver's RADV_PAIR_XSYNC switch is ON for this device (it took: /dev/udmabuf
 *   usable). Then card B does NOT implicitly wait for card A's earlier work on memory that is never exported (udmabuf
 *   pairs): every "card B after card A" order the caller relies on must be explicit (waitOtherCard, a timeline wait).
 *   VK_FALSE: card B waits for card A implicitly as in spec 4 (the switch off, or the device not paired). */
#define VK_STRUCTURE_TYPE_PAIR_DEVICE_SYNC_INFO_WDB ((VkStructureType)0x57444204)
typedef struct VkPairDeviceSyncInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_DEVICE_SYNC_INFO_WDB */
   void *pNext;
   VkBool32 noImplicitCrossCardWait;
} VkPairDeviceSyncInfoWDB;

/* spec version 6 (round 11, SUBLIST-DESIGN.md section 3, stage 1): one command stream that both cards execute, in which
 * OWNER-class work is skipped by the card that is not the batch's owner (PM4 predication and COND_EXEC on a per-card
 * predicate word). A caller of spec 5 or older never sees a change: it never chains VkPairOwnerInfoWDB and never sets a
 * class, so every command stays BOTH and nothing is predicated. Check specVersion >= 6 before using any of this. */
#define VK_STRUCTURE_TYPE_PAIR_OWNER_INFO_WDB       ((VkStructureType)0x57444205)
#define VK_STRUCTURE_TYPE_PAIR_SPLIT_PROPERTIES_WDB ((VkStructureType)0x57444206)
#define VK_STRUCTURE_TYPE_PAIR_CMDBUF_INFO_WDB      ((VkStructureType)0x57444207)

#define VK_PAIR_CLASS_BOTH_WDB  0u /* default: runs on every card the batch runs on */
#define VK_PAIR_CLASS_OWNER_WDB 1u /* runs only on the batch's owner card (when the batch runs on both cards) */

/* In VkSubmitInfo::pNext or VkSubmitInfo2::pNext (anywhere in the chain), one per batch; read when the call is made.
 * With the batch's targetMask = both cards: the owner card runs everything, the other card only BOTH-class work of the
 * command buffers the driver reports split (vkGetCommandBufferPairInfoWDB). Absent, ownerCard not exactly one card, or
 * a batch for one card: every command runs (spec 5 behaviour). Batches with different owners are never merged.
 * Ignored (every command runs) with RADV_PAIR_TARGET=a and after card B diverged. */
typedef struct VkPairOwnerInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_OWNER_INFO_WDB */
   const void *pNext;
   uint32_t ownerCard;    /* VK_PAIR_TARGET_A_BIT_WDB or VK_PAIR_TARGET_B_BIT_WDB */
} VkPairOwnerInfoWDB;

/* A pipeline's class (default BOTH), set once after creation, before the pipeline is bound in a command buffer that is
 * recorded afterwards (a change does not touch command buffers already recorded). Draws, dispatches and trace dispatches
 * take the class of the pipeline bound at their bind point. Found with vkGetDeviceProcAddr(device,
 * "vkSetPipelinePairClassWDB"). Values other than VK_PAIR_CLASS_OWNER_WDB mean BOTH. */
typedef void(VKAPI_PTR *PFN_vkSetPipelinePairClassWDB)(VkDevice device, VkPipeline pipeline, uint32_t pairClass);

/* The class of the following NON-pipeline commands of this command buffer (transfers, clears, blits, resolves, query
 * begin / end / reset, timestamps, query-result copies, buffer markers, and the driver's own work inside those
 * commands); BOTH at vkBeginCommandBuffer. Found with vkGetDeviceProcAddr(device, "vkCmdSetPairClassWDB"). */
typedef void(VKAPI_PTR *PFN_vkCmdSetPairClassWDB)(VkCommandBuffer commandBuffer, uint32_t pairClass);

/* notSplitReason values */
#define VK_PAIR_NOT_SPLIT_NONE_WDB          0u /* split */
#define VK_PAIR_NOT_SPLIT_SIMULTANEOUS_WDB  1u /* VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT */
#define VK_PAIR_NOT_SPLIT_QUERY_WDB         2u /* a pipeline-statistics, primitives-generated, transform-feedback or mesh query
                                                  was begun in it (stage 1 splits only occlusion queries) */
#define VK_PAIR_NOT_SPLIT_SECONDARY_WDB     3u /* a secondary command buffer, or a primary that executes secondaries */
#define VK_PAIR_NOT_SPLIT_QUEUE_WDB         4u /* not of the graphics queue family (stage 1 splits the graphics queue only) */
#define VK_PAIR_NOT_SPLIT_NOT_PAIRED_WDB    5u /* the device does not run on two cards */
#define VK_PAIR_NOT_SPLIT_NO_OWNER_WORK_WDB 6u /* no OWNER-class command was recorded: nothing to skip */
#define VK_PAIR_NOT_SPLIT_NO_MEMORY_WDB     7u /* the predicate word could not be allocated */
#define VK_PAIR_NOT_SPLIT_GANG_WDB          8u /* it uses an ACE follower stream (gang submit) */

/* Filled by vkGetCommandBufferPairInfoWDB (found with vkGetDeviceProcAddr) after vkEndCommandBuffer; VK_NOT_READY while the
 * command buffer is not executable, VK_ERROR_INITIALIZATION_FAILED for a wrong sType. split == VK_FALSE: the other card
 * runs every command of it too. */
typedef struct VkPairCommandBufferInfoWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_CMDBUF_INFO_WDB */
   void *pNext;
   VkBool32 split;          /* the other card skips its OWNER-class work */
   uint32_t notSplitReason; /* VK_PAIR_NOT_SPLIT_*_WDB */
   uint32_t ownerWork;      /* draws + dispatches + trace dispatches recorded as OWNER (predicated) */
   uint32_t bothWork;       /* draws + dispatches + trace dispatches recorded as BOTH */
   uint32_t ownerWrites;    /* OWNER-class CP writes and waits under COND_EXEC (timestamps, occlusion query events,
                               query-result waits, CP DMA copies / fills, WRITE_DATA updates, buffer markers) */
   uint32_t forcedBoth;     /* OWNER requested but recorded as BOTH: inside the application's conditional rendering,
                               transform feedback, acceleration-structure commands */
} VkPairCommandBufferInfoWDB;
typedef VkResult(VKAPI_PTR *PFN_vkGetCommandBufferPairInfoWDB)(VkCommandBuffer commandBuffer,
                                                               VkPairCommandBufferInfoWDB *pInfo);

/* An OUTPUT structure chained into VkPairDeviceInfoWDB::pNext before vkGetPairInfoWDB (spec 6). */
typedef struct VkPairSplitPropertiesWDB {
   VkStructureType sType; /* VK_STRUCTURE_TYPE_PAIR_SPLIT_PROPERTIES_WDB */
   void *pNext;
   VkBool32 splitSupported; /* the device is paired, the untagged default is both cards, card B has not diverged */
   VkBool32 graphicsQueue;  /* command buffers of the graphics queue family can be split (spec 6: yes) */
   VkBool32 computeQueue;   /* of the compute queue family (spec 6: no, stage 2) */
} VkPairSplitPropertiesWDB;

#ifdef __cplusplus
}
#endif

#endif
