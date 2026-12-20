# Chaos exec: a mismatched pair that executes (specification)

Status: specification, 2026-11-18, for branch `chaos-exec` (base 5edcdf6), corrected after the critique (21 findings, applied in
place; section 10 lists them). Implementation: stages 1, 2 and 3 done (rungs 1 to 6 proven on the owner's machine, rung 7 `n/a` there as expected for a
cross-driver pair; sections 11, 12 and 13); the tester's same-driver pair (rung 7 proper) not yet run. It turns the lead's
brief (decisions H1-H13, `scratchpad/design2b/CHAOS-EXEC-BRIEF.md`) into work an engineer can do without making design decisions.
Where this document had to decide something the brief does not cover, the decision is marked **[spec]** and repeated in section 9
(open questions for the lead). Where the code makes the brief impossible or unwise as written, section 8 says so with the evidence;
nothing in this document silently deviates from the brief.

Reading order: section 1 (the shape of the change), section 2 (the inventory: every B-side call that receives an A-only value
today), sections 3 and 4 (data structures, pure functions, logs, knobs, the merge table), section 5 (three stages, each ending at a
rung of the H1 ladder), section 6 (commands and log expectations on the real machines), section 7 (risks), section 8 (conflicts with
the brief), section 9 (open questions), appendix A (fixtures).

Terms. **A**: the application's device (the RTX 5080 on the owner's machine, the RX 9070 XT on the tester's). **B**: the layer's private
device (the Ryzen 9800X3D's integrated GPU, RADV, on both machines). **Pair**: A and B. **Hetero**: `caps.hetero`, i.e. chaos is on
and `compare_identity` found a difference (`IcdBringup::hetero`). **Same driver**: both report the same `driverID`, and the same
`driverUUID` when both report one (the tester's pair: yes; the owner's pair: no). **Cross-ICD**: B is enumerated by a different ICD
library than A (the owner's pair: NVIDIA's `libGLX_nvidia.so.0` for A, RADV's `libvulkan_radeon.so` for B).

Everything in this document is gated on `caps.hetero` (or on the per-instance `HeteroPair`, which exists only when
`IcdBringup::hetero` is set). Outside it nothing changes (H13): every new branch below starts with that test, and section 5 lists the
existing loops that prove it.

## 1. The shape of the change

1. **Bring-up (H2).** Under `WDB_TEST_CHAOS=1` with `WDB_GPU_B=<bdf>`, B may be on any ICD: first every loaded ICD object is searched
   (as today), then the ICD manifests the loader would read. The C0 rule without `WDB_GPU_B` is unchanged.
2. **The pair (per instance).** After bring-up a `HeteroPair` is built from both physical devices: the memory-type map (H5), the
   queue-family map (H6), B's extensions, B's properties and limits, the merged limits (H3), whether the pair is the same driver, and
   the hide set the application sees under hetero. It replaces the `chaos_report_only` fallback: a hetero B is created and executes.
3. **What the application sees (H3).** Device extensions, features, properties, limits, format and image-format properties and the
   API version are the intersection of A and B. Instance-level queries that cannot be merged hide their extension.
4. **Device B (H6).** B is created with the application's extensions and features (a subset of B's by construction), mapped queue
   create infos, and the layer's own additions where both have them. Every queue family index B receives is mapped (device creation,
   queues, command pools, sharing lists, barriers, the layer's own pools and ownership transfers).
5. **Memory (H4, H5, H7).** Requirements are merged (size and alignment the maximum, type bits restricted to A types whose mapped B
   type B allows), so the application's layout is valid on both. B allocates the mapped type. The host-memory probes run for the pair.
6. **Failure (H8).** Under hetero every B failure degrades B (`MIRROR_B_DEGRADED reason=chaos_<what>`) and never reaches the
   application, including failures inside generated create and action commands. A hard cap bounds what the layer allocates on B.
7. **AFR (H9, H10, H11).** AFR runs on the pair: proxies checked against B's format support, the transport with B's own memory
   types and mapped families, verification with a tolerance, address replay only on a same-driver pair whose probe passed.
8. **Tests (H12, H13).** The two-device software ICD gains a hetero option; a chaos step set in a new kit script; a runbook section.

## 2. Inventory: every B-side call that receives a value valid for A only

### 2.1 Method

The inventory was built in three passes; an implementation must keep the third pass as a build-time check.

1. **Grep of the hand-written code** (`src/layer/mirror/*.cpp`) for every B-side call site: `dtab(&md, 1)`, `dtab(md, 1)`,
   `md.tab[1]`, `md->tab[1]`, `icd_b`, `icd_get_queue`, `bring.itab`, `b_mem`, `mem_b`, `xd.mem[`, and for the values that are
   device specific: `memoryTypeIndex`, `memoryTypeBits`, `QueueFamilyIndex`, `family`, `nonCoherentAtomSize`, `Alignment`,
   `format`, `usage`, `tiling`, `handleType`, `opaqueCaptureAddress`, `DeviceAddress`.
2. **The generated code, by class, through the generator** (`codegen/mirror.py`, class `Mirror`): every allowed struct reachable from
   a generated or hand-written device command (members, pointers, arrays and allowed `structextends`), and every command
   parameter, matched against the categories queue family, memory type, format, usage, tiling, sample count, external handle type,
   address and DRM modifier. The walk (script used: `scratchpad/chaosspec/walk.py`, run with `/usr/bin/python3 -I`) found: 242
   generated commands (183 `cmd`, 21 `create`, 6 `action`, 18 `destroy`, 14 `query`) and 131 hand-written ones; 18 queue-family
   members/params, 1 memory-type member, 21 format members, 8 usage members, 2 tiling, 16 sample-count, 12 external handle type, 8
   address-related, 0 DRM modifier. Every one of them is a row below (the 12 external handle types: rows IV18 and IV19, which
   the first version of this inventory missed).
3. **A generator completeness check (new, stage 1).** `mirror.py` fails generation when an allowed struct member or a device-command
   parameter whose name matches `(?i)^(src|dst)?queuefamilyindex$|^pqueuefamilyindices$` or `(?i)^memorytypeindex$` is not named by one of the new
   directives `b_family`, `b_family_barrier`, `b_family_hw`, `b_memtype_hw` (section 3.6.4). A registry bump that adds such a member
   therefore cannot reach B unmapped.

Formats, usages, tilings, sample counts and limit-derived values (alignments, sizes, counts) are **not remapped**: H3 makes the
application see only what both devices support, so a value the application derives from what it was shown is valid on B. When an
application ignores what it was shown, B's call fails and H8 degrades B. Queue family indices and memory type indices are the only
values that are **translated**; addresses are governed by H11.

### 2.2 The inventory

Columns: **site** (file: function), **value** (what B receives), **today**, **under hetero** (the decision that governs it, and the
section of this document that specifies it), **stage**. "Own" means the code already uses B's own table or answer.

#### I. Instance and physical-device queries (what the application is shown)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| I1 | `icd.cpp: bring_up_icd` -> `select_b_chaos(recs[sel.icd].devices, ...)` | B candidates | only devices of A's ICD | `WDB_GPU_B` searched over every ICD, loaded objects first, then manifests (H2, 3.2) | 1 |
| I2 | `icd.cpp: bring_up_cand` | B's private instance: the application's `VkApplicationInfo` and instance extensions filtered to B's ICD | own (filtered per ICD) | unchanged | - |
| I3 | `instance.cpp: hw_vkEnumerateDeviceExtensionProperties` | A's list minus the mirror's hidden set | A only | intersection with B, hetero hide set (H3, 3.3.1) | 1 |
| I4 | `instance.cpp: features1 / features2` | A's features minus hidden | A only | AND with B, member by member, every struct of `gen::kFeatureStructs` (H3, 3.3.2) | 1 |
| I5 | `vkGetPhysicalDeviceProperties` (1.0) | A's properties and limits | **pass-through** (not in the `hw` list) | new `hw_`; merged limits and properties (H3, section 4) | 1 |
| I6 | `instance.cpp: properties2` | A's chain | forwarder | every struct of the chain merged (H3, section 4) | 1 |
| I7 | `vkGetPhysicalDeviceFormatProperties{,2,2KHR}` | A's format features | **pass-through** | new `hw_`; AND per tiling and buffer, `VkFormatProperties3` AND (H3, 3.3.4) | 1 |
| I8 | `vkGetPhysicalDeviceImageFormatProperties{,2,2KHR}` | A's limits for a format | **pass-through** | new `hw_`; unsupported on either = unsupported; extents, mips, layers, resource size min; samples AND (H3, 3.3.4) | 1 |
| I9 | `instance.cpp: memprops1 / memprops2` | A's memory types and heaps (scaled by D7) | A | unchanged: the application sees A's table; H4 restricts `memoryTypeBits` instead (3.4) | - |
| I10 | `vkGetPhysicalDeviceQueueFamilyProperties{,2,2KHR}` | A's families | pass-through | unchanged answer (A's families are what the application creates); the map honours each family's `minImageTransferGranularity` and `timestampValidBits` (3.6.1) | 1 |
| I11 | `vkGetPhysicalDeviceFragmentShadingRatesKHR`, `vkGetPhysicalDeviceMultisamplePropertiesEXT`, `vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR` | A's lists | pass-through | the providing extensions (`VK_KHR_fragment_shading_rate`, `VK_EXT_sample_locations`, `VK_KHR_cooperative_matrix`) are hidden under hetero: unmerged instance queries (3.3.1) | 1 |
| I12 | `vkGetPhysicalDeviceExternal{Buffer,Fence,Semaphore}Properties{,KHR}` | A's | pass-through | unchanged (the application's own external objects; see risk R11) | - |
| I13 | `vkGetPhysicalDeviceCalibrateableTimeDomains{KHR,EXT}`, `...ToolProperties`, `...PresentRectanglesKHR`, surface queries | A's | pass-through | unchanged: A-only meaning (A's clock, A presents) | - |
| I14 | `vkGetPhysicalDeviceSparseImageFormatProperties*` | none | 0 | unchanged (sparse stays refused). Since ruling 61 (2026-11-19, DESIGN.md "D8 reversed"): A's answer when the pair reports the same sparse capabilities (compared at instance creation, `MIRROR_SPARSE`), none when they differ | - |
| I15 | `chaos.cpp: chaos_after_bring_up` | - | hetero -> tear down B, `chaos_report_only` | hetero -> report (once per process), build the pair, continue (3.1, 3.2) | 1 |
| I16 | `icd.cpp: query_identity` limits subset | compared subset only | A and B (own) | unchanged; the full limits come from `HeteroPair` | - |
| I17 | `vkGetDescriptorSetLayoutSupport{,KHR}` (generated `query`, A only) | A's `supported` and `VkDescriptorSetVariableDescriptorCountLayoutSupport.maxVariableDescriptorCount` | A only (contradicts the merged `maxPerSetDescriptors`) | hand-written under a pair: B asked too with the B-unwrapped create info; `supported` = AND, `maxVariableDescriptorCount` = min (`merge_layout_support`, pure) | 1 |

#### II. Device creation (`device.cpp: prepare_device_create`, `on_device_created`; `icd.cpp: icd_create_device`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| II1 | `prepare_device_create` step 1 / `out.b_exts = out.a_exts` | the application's extensions | A's list given to B | the application could only see the intersection; any extension not on B is dropped for both with `MIRROR_EXT_DROPPED ... reason=chaos_not_on_b` (3.3.1) | 1 |
| II2 | step 2 `kInternal`, `VK_EXT_queue_family_foreign`, `VK_KHR_buffer_device_address` | layer's own extensions | `both()` already | unchanged | - |
| II3 | step 3 `with_bda(..., replay_a && replay_b, ...)` | `bufferDeviceAddressCaptureReplay` | requested when both report it | requested only when `pair.replay_allowed` (same driver and both report it) (H11, 3.11) | 1 |
| II4 | step 4 `b_head = copy_chain(a_head, ...)` | the application's feature chain | A's chain | feature structs B cannot be asked about (`feature_struct_queryable` false on B) are dropped from B's chain, logged once per sType (3.6.3) | 1 |
| II5 | `out.b_info.pQueueCreateInfos` (= the application's) | queue families, counts, priorities | A's | `plan_b_queue_infos` (H6, 3.6.2) | 1 |
| II6 | `on_device_created`: `if (st->bring.hetero) return failed("chaos_report_only")` | - | refuses | removed; `HeteroDev` created (3.1) | 1 |
| II7 | `query_bda(st->bring.itab..., st->bring.phys)` | B's BDA features | own | unchanged | - |
| II8 | `ProbeInput pi.b` (`bring.b_mem`, `dc.*` flags) | B's memory table; extension flags of the create | own / equal by construction | unchanged | - |
| II9 | Subgroup size of B's pipelines (B default 64 on RADV, A's 32 on NVIDIA) | implicit | B's default | `subgroupSizeControl` added to B's chain when B supports it; required size forced on B where possible **[spec]** (3.3.5) | 1 |

#### III. Queues and queue family indices

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| III1 | `device.cpp: register_queue` -> `icd_get_queue(md.icd_b, family, index)` | A's family and index | A's | `HeteroDev::slot_of(family, index)` (H6, 3.6.1) | 1 |
| III2 | `hw_vkGetDeviceQueue2` (`VkDeviceQueueInfo2.queueFamilyIndex`) | A's | via register_queue | as III1 | 1 |
| III3 | `sync.cpp: stall_make(md, qe.family, ...)` (B command pool of the stall gadget) | A's family | A's | `qe.b_family` | 1 |
| III4 | `sync.cpp` idle probe, teardown drain, `b_device_idle` (per `QueueEntry`) | B queue handles | one per entry | deduplicated by B handle: two A queues may share one B queue (3.6.1) | 1 |
| III5 | generated `mirror_vkCreateCommandPool` (`VkCommandPoolCreateInfo.queueFamilyIndex`) | A's family | passed verbatim (struct has no handle) | `b_family` directive: mapped for B (3.6.4) | 1 |
| III6 | generated `vkCmdPipelineBarrier{,2,2KHR}`, `vkCmdWaitEvents{,2,2KHR}`, `vkCmdSetEvent2{,KHR}`: `Vk{Buffer,Image}MemoryBarrier{,2}.{src,dst}QueueFamilyIndex` | A's families | verbatim | `b_family_barrier`: `rewrite_barrier_families` (3.6.4) | 1 |
| III7 | `memory.cpp: hw_vkCreateBuffer`, `hw_vkCreateImage` (`pQueueFamilyIndices`, CONCURRENT) | A's families | verbatim (`per_device_ci`) | `map_sharing` (3.6.5) through `b_create_info` (3.4) | 1 |
| III7b | `memory.cpp: dev_reqs` (device-level requirement queries) and the temporary B buffer / image of 3.4 | A's families (CONCURRENT), no dmabuf handle type | verbatim (`per_device_ci`) | the same `b_create_info` as B's real create: `map_sharing` and the layer's dmabuf handle type (3.4) | 1 |
| III8 | `VkSwapchainCreateInfoKHR` families | A's | A only (B never gets a swapchain) | unchanged; `b_family_hw` acknowledgement | - |
| III9 | `cmdbuf.cpp`: B command buffers allocated from B's pool | family implicit in B's pool | - | unchanged (follows III5) | - |
| III10 | `xfer_select.cpp: make_rig` (B pool `b.family`), `icd_get_queue(md.icd_b, family, 0)` | A's family | A's | `Bench::family_d[2]`, B side mapped (3.6.6) | 3 |
| III11 | `xfer_select.cpp` / `afr_present.cpp` / `afr_present_thread.cpp`: `record_produce(..., family, ...)` on B (FOREIGN ownership barriers) | A's family | A's | the B queue's mapped family (3.6.6) | 3 |
| III12 | `afr_present.cpp: slot_for` (`sl.b_pool`), `ring_entry_make` (`e.b_pool`) | A's family | A's | mapped (3.6.6) | 3 |
| III13 | `afr_present.cpp: make_proxies` (CONCURRENT `s->families` on B's proxies) | A's families | verbatim | `map_sharing` (3.6.5) | 3 |
| III14 | AFR P9 own queue (`take_own_queue`) | A only | A only | unchanged | - |
| III15 | HUD | A only | A only | unchanged | - |

#### IV. Memory (`memory.cpp`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| IV1 | `hw_vkAllocateMemory` -> `alloc_paired` (`a[1]->memoryTypeIndex`) | A's memory type index | A's index into B's table | `mem.b[i]` (H5); `none` -> B degrades `chaos_memtype_unmapped` before the call (3.5) | 1 |
| IV2 | `hw_vkAllocateMemory`: `pf_b = type_flags(m->mem_b, a[1]->memoryTypeIndex)` (`x->coherent[1]`) | B's flags at A's index | wrong table entry | B's flags at the mapped index (follows IV1) | 1 |
| IV3 | `alloc_dmabuf`: `pick_import_type(m.mem_b, bits, a1->memoryTypeIndex, want = A's flags)` | hint A's index, A's flags | equality with A's flags | hint `mem.b[i]`, `want` = B's flags of `mem.b[i]` (3.7) | 2 |
| IV4 | `alloc_hostptr` (device 1) | as IV3 | as IV3 | as IV3 | 2 |
| IV5 | `mem_device_created`: `m->atom = A's nonCoherentAtomSize` | flush / invalidate granularity on both sides | A's | `max(A, B)` (`HeteroPair::limits.nonCoherentAtomSize`) | 1 |
| IV6 | `mem_device_created`: `host_align = max(a, b)` | hostptr alignment | already the maximum | unchanged | - |
| IV7 | `bind_image_private_b`, `ensure_twin` | B allocations | own table | unchanged; counted against the B budget, enforced (3.8.3) | 1 |
| IV8 | `rb_pair` (maps B's copy of readback memory) | B's mapping | at A's index today | follows IV1 (mapped type is host visible by construction) | 1 |
| IV9 | `hw_vkCreateBuffer` / `hw_vkCreateImage`: `assert_reqs` (`MIRROR_ASSERT ... memory requirements differ`) | - | asserts identity | not called under hetero; `MIRROR_CHAOS_REQS` instead (3.4) | 1 |
| IV10 | `hw_vkGet{Buffer,Image}MemoryRequirements{,2,2KHR}` | A's answer | A only | merged (H4, 3.4) | 1 |
| IV11 | `dev_reqs` (`vkGetDevice{Buffer,Image}MemoryRequirements{,KHR}`) | A's answer | A only | merged with B's answer for B's create info, built by `b_create_info` exactly as B's real create (III7b, H4, 3.4) | 1 |
| IV12 | `bind1`, `bind_all_plain` | the application's offset on B | valid only with identical requirements | valid by H4 | 1 |
| IV13 | `replay_applies` / `replay_chain` / `alloc_paired` (A's opaque address on B) | an A address | when `md.bda_replay` and `vm_isolated` | only when `pair.replay_allowed` and the probe passed (H11, 3.11) | 1 |
| IV14 | `mem_cached_src_submit` (B flush) | B's coherence | B's flags of A's index | follows IV2 | 1 |
| IV15 | generated `query` `vkGetImageSubresourceLayout{,2,2KHR}`, `vkGetDeviceImageSubresourceLayout{,KHR}` | A's layout of a LINEAR image | A only | unchanged answer; a LINEAR image bound to host-visible memory whose B layout differs degrades B `chaos_linear_layout` at bind **[spec]** (3.5.1) | 2 |
| IV16 | `MemExt::type_index`, `dep::on_memory`, `note_bind` | A's index / requirement size | `req_size` from A's query: used by `target_of` (GPU-write ranges, verify page map), `csrc_write` and `afr_results fp_place` | `note_bind`'s `req_size` = the merged size (max of A's and B's) under a pair, stored when `merge_reqs` runs (or B queried at bind); `MemExt::type_index`, `dep::on_memory` / `on_image` stay A-only | 1 |
| IV17 | `hw_vkAllocateMemory` with `VkMemoryDedicatedAllocateInfo{image\|buffer}` | the merged size | n/a (sizes equal today) | per-device size (3.4.1): a side whose own size differs drops the dedicated info from its arena copy when that side does not require dedicated, else allocates its own size with map / flush / invalidate clamped to it | 1 |
| IV18 | the application's export infos: `VkExportMemoryAllocateInfo`, `VkExternalMemory{Buffer,Image}CreateInfo`, `VkExportSemaphoreCreateInfo`, `VkExportFenceCreateInfo` | A's handle types | passed to B (`alloc_paired`, `per_device_ci`, `sync.cpp`) | removed from B's arena copy of the chain (every fd export is A-only: `hw_vkGetMemoryFdKHR` / `GetSemaphoreFdKHR` / `GetFenceFdKHR`); the layer's own DMA_BUF additions stay | 1 |
| IV19 | the application's imports: `VkImportMemoryFdInfoKHR`, `VkImportMemoryHostPointerInfoEXT`, `VkImportSemaphoreFdInfoKHR`, `VkImportFenceFdInfoKHR` | A's fd / pointer | passed to B (forwarded by the generated chain, `mirror_unwrap.cpp`) | the object is made on A alone; B degrades `chaos_app_external` before any B call and the fd is never passed to B (R11) | 1 |

#### V. Topology probes (`topology.cpp`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| V1 | `probe_replay`: B `AllocateMemory(memoryTypeIndex = blk.type)` | A's type index | skipped under hetero | runs only when `ProbeInput::replay_allowed`; B uses `mem.b[blk.type]` (`none` -> result unknown, note `no_b_type`) (H7, H11) | 1 |
| V2 | `probe_va` | own tables | skipped | skipped: two physical devices are separate VMs by definition (note `skipped: two cards`) | 1 |
| V3 | `probe_hostptr` | own tables (`pick_type(s.mem, ...)`) | skipped | runs (H7) | 2 |
| V4 | `probe_dmabuf` (A exports, B imports) | own tables | skipped | runs (H7) | 2 |
| V5 | `decide_report`: hetero -> `record_only` `chaos_unmapped` | - | forced | `b_exec` by the usual rules plus H11 (3.11) | 1 |

#### VI. Generated commands, by class (through the generator)

| # | Class / commands | A-only values passed to B | Under hetero | Stage |
|---|---|---|---|---|
| VI1 | `create` (21): `vkCreateBufferView` (format, `VkBufferUsageFlags2CreateInfo.usage`), `vkCreateCommandPool` (family), `vkCreateComputePipelines` / `vkCreateGraphicsPipelines` (rendering formats, samples, `VkVertexInputAttributeDescription.format`, required subgroup size, SPIR-V), `vkCreateDescriptorPool` / `vkCreateDescriptorSetLayout` (counts), `vkCreateEvent`, `vkCreateFramebuffer` (`VkFramebufferAttachmentImageInfo` formats, usage), `vkCreateImageView` (format, `VkImageViewUsageCreateInfo`), `vkCreatePipelineCache` (A's cache data), `vkCreatePipelineLayout` (push constant ranges), `vkCreatePrivateDataSlot{,EXT}`, `vkCreateQueryPool` (type, statistics), `vkCreateRenderPass{,2,2KHR}` (formats, samples), `vkCreateSampler` (anisotropy, LOD bias, custom border colour format), `vkCreateSamplerYcbcrConversion{,KHR}` (format), `vkCreateShaderModule` | family: III5. Everything else bounded by H3. Under hetero B's cache is always cold, so B's copy of every `VkGraphicsPipelineCreateInfo` / `VkComputePipelineCreateInfo` has `FAIL_ON_PIPELINE_COMPILE_REQUIRED` and `EARLY_RETURN_ON_FAILURE` cleared, in `flags` and in `VkPipelineCreateFlags2CreateInfo.flags` (directives `b_extra VkGraphicsPipelineCreateInfo hetero_pipeline_flags`, `b_extra VkComputePipelineCreateInfo hetero_pipeline_flags`); B's `vkCreatePipelineCache` gets `initialDataSize = 0` (A's blob is never sent to B) | B failure: today the partial result is undone and B's error returned (invariant 7); under hetero `hetero_b_failed` degrades B and the object is wrapped on A alone (3.8.1); in a batch create an element A produced and B did not is kept on A alone whatever the sign of B's VkResult (3.8.1 item 5) | 1 |
| VI2 | `action` (6): `vkMergePipelineCaches`, `vkResetEvent`, `vkSetDeviceMemoryPriorityEXT`, `vkTrimCommandPool{,KHR}`, `vkUpdateDescriptorSets` (buffer offsets, ranges: aligned to the merged limits) | none beyond H3 | today the worse result wins; under hetero a B failure degrades and A's result is returned (3.8.1) | 1 |
| VI3 | `query` (14), A only: `vkGetDescriptorSetLayoutSupport{,KHR}` (moved to a hand-written handler under a pair: I17), `vkGetImageSubresourceLayout*` (IV15), `vkGetRenderAreaGranularity` / `vkGetRenderingAreaGranularity{,KHR}` (A's granularity: performance only), `vkGetPipelineCacheData` (A's), `vkGetCalibratedTimestamps{EXT,KHR}` (A's clock), `vkGetDeviceMemoryCommitment` (A's) | no B call | unchanged | - |
| VI4 | `destroy` (18) | handles only | unchanged | - |
| VI5 | `cmd` (183): barriers (III6); `vkCmdPushConstants` (size, offset: merged limits), `vkCmdDispatch*` (counts: merged `maxComputeWorkGroupCount`), `vkCmdBindVertexBuffers*` strides, `vkCmdSetLineWidth` (merged `lineWidthRange`), `vkCmdSetRasterizationSamplesEXT` / `vkCmdSetSampleMaskEXT` (merged sample counts, features), `vkCmdBindDescriptorSets*` dynamic offsets (merged alignments), `vkCmdBeginRendering*` (formats), `vkCmdBlitImage*` / `vkCmdResolveImage*` (format features AND), `vkCmdWriteTimestamp*` (answered by A in mirror; AFR: X3) | families only translated (III6) | unchanged otherwise | 1 |

#### VII. Synchronisation and submit (`sync.cpp`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| VII1 | `submit_impl` B half on `qe.b` | a B queue that another A queue may share | one B queue per A queue | a timeline wait that may only be satisfied by a later submit to the same shared B queue degrades B `chaos_shared_queue_wait` before B's half is submitted **[spec]** (3.6.7) | 1 |
| VII2 | `submit_impl` on a queue with `qe.b == null` | - | B's half skipped | under hetero: B degrades `chaos_queue_unmapped` at the first such submit (3.6.1) | 1 |
| VII3 | `b_failed` reasons (`b_error`, `b_lag_timeout`, `consume_timeout`, `idle_timeout`, `b_queue_lock_timeout`) | - | as given | prefixed `chaos_` under hetero; `WDB_B_FAIL=lost` forced to degrade (3.8.1) | 1 |
| VII4 | semaphores, fences, timeline values, binary pending bits | B's own objects | own | unchanged | - |
| VII5 | `cmdbuf.cpp: hw_vkAllocateCommandBuffers` | - | B failure frees A's buffers and returns B's error | under hetero `b_failed(md, name, rb, ra, "chaos_b_error")`, A's buffers kept, `e->cb[1] = VK_NULL_HANDLE` | 1 |
| VII6 | `cmdbuf.cpp: hw_vkBeginCommandBuffer` | - | returns B's error after A has begun | under hetero: degrade, A's result | 1 |
| VII7 | `cmdbuf.cpp: hw_vkEndCommandBuffer`, `hw_vkResetCommandPool`, `hw_vkResetCommandBuffer` | - | `worse(ra, rb)` | under hetero: degrade, A's result | 1 |
| VII8 | `objects.cpp: hw_vkAllocateDescriptorSets` | - | undoes A, returns `worse` (B-only `OUT_OF_POOL_MEMORY` / `FRAGMENTED_POOL`: pool accounting differs between drivers) | under hetero: degrade, sets wrapped with mask A, A's result | 1 |
| VII9 | `objects.cpp: hw_vkFreeDescriptorSets`, `hw_vkResetDescriptorPool` | - | `worse` | under hetero: degrade, A's result | 1 |
| VII10 | `afr_results.cpp:930` (results combine) | - | `worse` | under hetero: degrade, A's result (stage 3 with the rest of AFR; listed here for the grep of 3.8.1) | 3 |

#### VIII. AFR transport (`xfer.cpp`, `xfer_select.cpp`, `xfer_logic.h`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| VIII1 | `make_memcpy` / `make_hostptr` / `make_dmabuf` type picks (`xd.mem[d]`) | B's table (`bring.b_mem`) | own | unchanged: the transport already uses each device's own types; H7's "mapped types" holds already | - |
| VIII2 | `max_alloc = min(A, B)`, `host_align`, `dedicated[d]` | per device | own | unchanged | - |
| VIII3 | `make_dmabuf` OPAQUE_FD (`WDB_TEST_XFER_HANDLE=opaque_fd`): `c.type = p.type` | exporter's index | refused unless same UUID (`opaque_needs_same_device`) | unchanged | - |
| VIII4 | families of the self-test and the channels | III10, III11 | | | 3 |
| VIII5 | layer-internal allocations on B (slots, rigs) | sizes | uncapped | counted against the B budget (3.8.3) | 2 |

#### IX. AFR present (`afr_present.cpp`, `afr_present_thread.cpp`)

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| IX1 | `make_proxies`: B `vkCreateImage` with the swapchain's format, usage (+ `TRANSFER_SRC`), MUTABLE / EXTENDED_USAGE and view formats, extent, layers | A's swapchain parameters | created blindly; failure turns AFR off (`proxy_image`) | checked first with B's `vkGetPhysicalDeviceImageFormatProperties2` (H10, 3.10) | 3 |
| IX2 | `make_proxies` proxy memory: `pick_type(mb, ...)` | B's own table | own | unchanged; counted against the B budget | 3 |
| IX3 | `make_staging` on B | own | own | unchanged; budget | 3 |
| IX4 | `afr.cpp: initial_off_reason(..., caps.hetero, ...)` | - | hetero -> `AFR_OFF reason=hetero` | AFR allowed when B executes (3.10) | 3 |

#### X. AFR results and verification

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| X1 | `afr_results.cpp: afr_on_create_query_pool` / `query_type_covered(TIMESTAMP, ts_raw)` | B's raw timestamps returned for B's frames | when `ts_raw` | `ts_raw` forced off under hetero: B's `timestampPeriod` (10 ns on RADV) is not A's (1 ns on NVIDIA) and the clocks are unrelated; timestamp command buffers run on both, A answers (3.9.3) | 3 |
| X2 | occlusion / pipeline-statistics results from B | B's counts | from B for B-only work | unchanged (valid values; risk R9) | - |
| X3 | `afr_present.cpp: verify_compare` | byte equality | exact | tolerant compare (H9, 3.9) | 3 |

#### XI. Addresses

| # | Site | Value | Today | Under hetero | Stage |
|---|---|---|---|---|---|
| XI1 | `hw_vkGetBufferDeviceAddress*` (A's address returned) and every address the application then writes (push constants, buffers) | A's addresses on B | replayed when `vm_isolated` and capture/replay is on | B executes address-using work only when `pair.replay_allowed` and the replay probe passed; otherwise an application that enables `bufferDeviceAddress` gets `b_exec=record_only` (`b_exec_reason=chaos_bda_unreplayed`) (H11, 3.11) | 1 |

#### XII. Not changed (B receives nothing A-specific, or the call is A only)

Swapchain and surface calls, present (A), acquire (A), HUD (A), `vkGetMemoryFdKHR` / `vkGetMemoryFdPropertiesKHR` (A), semaphore
and fence fd export and import (A), `vkGetDeviceFaultInfoEXT` (A), debug names and tags (handles only), private data (handles),
`vkQueueBindSparse` (refused; since ruling 61 carried out on both devices when the pair agrees on sparse, DESIGN.md "D8 reversed"), descriptor update templates (handles and offsets into the application's data). The application's own
external memory import (`VkImportMemoryFdInfoKHR` in `vkAllocateMemory`) reaches B with the same fd today. Under hetero that is not
left alone: after A consumed the fd the number can name another file, and an fd exported by one driver is never meaningful to
another (Vulkan forbids it across different driverUUID / deviceUUID). Rows IV18 / IV19 and risk R11: under hetero such an object is
made on A alone and B degrades (`chaos_app_external`) before any B call.

## 3. Decisions H2-H11 in detail

### 3.1 Data structures, where they live, when they are built

New files: `src/layer/mirror/hetero.h` (pure decisions, no Vulkan calls, no logging; unit-tested in `tests/unit/test_hetero.cpp`),
`src/layer/mirror/hetero.cpp` (the Vulkan glue: building the pair, the merged queries, the device-level state, the log lines),
`src/layer/mirror/icd_manifest.{h,cpp}` (H2), `codegen/hetero.py` + `codegen/hetero_merge.txt` -> `src/generated/hetero_props.{h,cpp}`
(section 4). Namespace `wdb::mirror::hetero`.

```cpp
// hetero.h (pure)
inline constexpr uint32_t kNone = UINT32_MAX;
inline constexpr VkMemoryPropertyFlags kClassBits = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
    VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT |
    VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD | VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV;
enum class MapHow : uint8_t { Equal, Class, None };
struct MemTypeMap {                      // H5: A memory type index -> B memory type index
    uint32_t count_a = 0;
    uint32_t b[VK_MAX_MEMORY_TYPES];     // kNone = no B type
    MapHow how[VK_MAX_MEMORY_TYPES];
};
struct QFam { VkQueueFlags flags = 0; uint32_t count = 0; };
inline constexpr VkQueueFlags kUsedQueueBits = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
struct QueueMap {                        // H6: A family -> B family
    uint32_t count_a = 0;
    uint32_t b_family[32];               // kNone = no B family has the bits
};
struct QSlot { uint32_t family = kNone, index = 0; };
struct Reqs { uint64_t size = 0, alignment = 0; uint32_t bits = 0; bool prefers_dedicated = false, requires_dedicated = false; };
struct MergedReqs { Reqs out; bool b_unmapped = false; bool differ = false; };

// hetero.cpp (glue), one per InstanceState: st->pair (std::unique_ptr<HeteroPair>), null unless IcdBringup::hetero.
struct HeteroPair {
    bool same_driver = false;            // driverID equal, and driverUUID equal when both report one
    bool b_icd_other = false;            // B's ICD object is not A's (H2)
    bool replay_allowed = false;         // same_driver && both report bufferDeviceAddressCaptureReplay (H7, H11)
    MemTypeMap mem;                      // H5
    QueueMap queues;                     // H6
    std::vector<QFam> a_fams, b_fams;
    VkPhysicalDeviceMemoryProperties a_mem{}, b_mem{};   // real tables (a_mem not budget-scaled)
    VkPhysicalDeviceProperties a_props{}, b_props{};     // 1.0 properties of both
    VkPhysicalDeviceLimits limits{};     // merged (section 4)
    uint32_t api_version = 0;            // min(A, B)
    std::vector<VkExtensionProperties> b_exts;           // B's device extensions
    HideSet hide;                        // mirror_hide_set() + A extensions B lacks + kHeteroHiddenExts (3.3.1)
    SubgroupInfo sg_a, sg_b;             // chaos.h SubgroupInfo, for 3.3.5
    std::string unmerged;                // property structs left at A's value (MIRROR_CHAOS_INTERSECT unmerged=)
};

// One per MDev: md->hetero (owned; null unless md->report.caps.hetero). MirrorDevice (runtime.h) gains
// `const hetero::HeteroDev* hetero = nullptr;` so that the generated code and UnwrapCtx can reach it.
struct HeteroDev {
    const HeteroPair* pair = nullptr;
    struct Slot { uint32_t a_family, a_index; QSlot b; bool shared; };
    std::vector<Slot> slots;             // every (A family, A index) the application created, decided at device creation
    uint64_t cap_bytes = 0;              // WDB_TEST_CHAOS_B_MAX_MB << 20 (stage 2; 0 in stage 1 = count only)
    std::mutex mu;                       // b_alloc
    std::unordered_map<uint64_t, uint64_t> b_alloc;  // B VkDeviceMemory -> bytes (every B allocation the layer makes)
    std::atomic<uint64_t> b_bytes{0}, b_peak{0};
    std::atomic<uint64_t> reqs_merged{0}, reqs_differ{0}, sg_forced{0}, sg_unforced{0}, family_rewrites{0};
    VkDeviceSize atom = 1;               // max(A, B) nonCoherentAtomSize
};
```

Additions to existing structs (all default to "no hetero", so nothing changes outside it):

| Struct (file) | Field | Set by |
|---|---|---|
| `IcdBringup` (icd.h) | `bool b_icd_other = false; std::string b_icd_path;` | `bring_up_icd` (H2) |
| `InstanceState` (state.h) | `std::unique_ptr<hetero::HeteroPair> pair; uint64_t chaos_b_max_mb = 256;` | `on_instance_created` |
| `MDev` (state.h) | `hetero::HeteroDev* hetero = nullptr;` (owned; freed only where the MDev itself is freed, immediately before `delete md` and after the `present_thread_stuck` early return, so it leaks together with a leaked MDev and is never freed while B's helper or present threads may run) | `on_device_created` |
| `MirrorDevice` (runtime.h) | `const hetero::HeteroDev* hetero = nullptr;` (same pointer) | `on_device_created` |
| `QueueEntry` (state.h) | `uint32_t b_family = kNone, b_index = 0; bool b_shared = false;` | `register_queue` |
| `UnwrapCtx` (runtime.h) | `const MirrorDevice* md = nullptr; uint32_t cb_family = UINT32_MAX;` | generated code: every command sets `md`; `cmd` class sets `cb_family = st->family_a` |
| `CbState` (runtime.h) | `uint32_t family_a = UINT32_MAX;` (the A family of its pool) | `cmdbuf.cpp: hw_vkAllocateCommandBuffers` from the pool's `CmdPoolExt::family_a` |
| `CmdPoolExt` (state.h) | `uint32_t family_a = UINT32_MAX;` | new `post_create vkCreateCommandPool on_create_command_pool` (cmdbuf.cpp) |
| `ProbeInput` (topology.h) | `bool replay_allowed = false; const uint32_t* mem_map = nullptr; bool b_icd_other = false; bool same_driver = false;` | `on_device_created` |
| `TopologyReport` (topology.h) | none (`b_exec_reason` takes the new value `chaos_bda_unreplayed`) | `decide_report` |
| `Capabilities` (topology.h) | none: `hetero` stays; its comment changes (B executes) | - |

Order in `on_instance_created` under chaos (replaces the `chaos_after_bring_up` call site):

1. `bring_up_icd` (H2).
2. Collect both sides with the existing collector (`collect_chaos_info`) **always** under chaos (today only when the report is
   due); it is instance-level queries only. The C1 report is still logged once per process (`claim_chaos_report`).
3. `chaos_after_bring_up` (new semantics, below) -> no fallback for a hetero B.
4. `build_pair(st->bring, ida, ia, idb, ib)` (hetero.cpp) when `bring.hetero`: fills `HeteroPair`, logs `MIRROR_CHAOS_MAP` and
   `MIRROR_CHAOS_INTERSECT` (once per process for the map lines, like the report; the intersect line once per instance).
5. **Pair gate**: `pair_usable(const HeteroPair&, std::string* why)` (pure): false when A's first family with `GRAPHICS` maps to
   `kNone`, or when no A type with `DEVICE_LOCAL` maps, or when no A type with `HOST_VISIBLE` maps. False -> `MIRROR_FALLBACK
   reason=chaos_unmappable detail="<why>"` (the instance runs on A alone; strict: fails). Neither real pair hits it.

`chaos_after_bring_up(chaos, hetero, report_due, diff, hooks)` keeps its signature and hooks; for `hetero == true` it now calls
`hooks.report()` when due and returns `fall_back = false` (no teardown). Its unit test (test_chaos.cpp, the case "hetero decision:
report, then B teardown, then chaos_report_only") changes to "hetero: report when due, nothing else, no fallback"; the other three
cases are unchanged. The fallback reason `chaos_report_only` is no longer produced; it stays documented as retired.

### 3.2 H2: B selection across drivers

Pure (hetero.h):

```cpp
struct CrossSel { IcdStatus status; size_t icd = 0, device = 0; std::string how; };  // how: "bdf" | "bdf-other-icd" | "chaos-only"
// a_icd: the ICD select_icd chose for A. With gpu_b_spec set: the device whose PCI address matches, A's ICD first, then the others in
// record order; the match must not be A itself (ChaosNoB). Without it: select_b_chaos on A's ICD (the C0 rule, unchanged).
// Errors: BadGpuBSpec; GpuBNotFound (detail lists every ICD path with the BDFs it enumerates, "-" for devices without PCI info).
CrossSel select_b_cross(const std::vector<IcdRecord>& icds, size_t a_icd, const DeviceIdentity& a, const std::string& gpu_b_spec);
```

`icd_manifest.h` (pure parts unit-tested, I/O parts not):

```cpp
// The manifest directories in the loader's order: VK_DRIVER_FILES (files or directories, ':' separated), else VK_ICD_FILENAMES, else
// VK_ADD_DRIVER_FILES first and then $XDG_CONFIG_HOME/vulkan/icd.d, each of $XDG_CONFIG_DIRS (default /etc/xdg)/vulkan/icd.d,
// /etc/vulkan/icd.d, $XDG_DATA_HOME (default $HOME/.local/share)/vulkan/icd.d, each of $XDG_DATA_DIRS (default
// /usr/local/share:/usr/share)/vulkan/icd.d. `getenv` is injected for the tests.
std::vector<std::string> icd_manifest_paths(const std::function<const char*(const char*)>& getenv_fn,
                                            const std::function<std::vector<std::string>(const std::string&)>& list_dir);
// "library_path" of an ICD manifest (JSON text), resolved against the manifest's directory when it contains '/', else returned bare
// (dlopen searches). "" when absent or not an ICD manifest ("ICD" object missing). A minimal scanner, no JSON library.
std::string parse_icd_library_path(const std::string& json, const std::string& manifest_dir);
```

Bring-up change in `icd.cpp: bring_up_icd` (the only edits there; listed in section 5.4 for the parallel branches):

1. Candidates are gathered from loaded objects as today.
2. Under chaos with a non-empty `WDB_GPU_B`, after `bring_up_cand` of every loaded candidate: if no candidate enumerates the BDF,
   the vendor of the BDF is read from `/sys/bus/pci/devices/<WDB_GPU_B>/vendor`, and the manifests are opened in loader order,
   stopping at the first whose brought-up devices include the BDF. A manifest is skipped (not opened) when its library is already a
   candidate (compared by `realpath`), when it is a CPU ICD (`lvp`, `swiftshader` in the library name), or when its library name
   implies a vendor other than the BDF's (`nvidia` / `nouveau` for anything but 0x10de, `radeon` for anything but 0x1002, `intel`
   for anything but 0x8086); each skip logs `MIRROR_ICD_DIAG manifest path=<json> library=<so> loaded=0 devices=0 skipped=<why>`.
   An opened library uses `dlopen(RTLD_NOW | RTLD_LOCAL)` and is brought up the same way; one that does not enumerate the BDF is
   closed again (`destroy_cand`). Never the application's instance.
3. `select_icd` still chooses A's ICD (the B instance of A's ICD is torn down when B is on another ICD); `select_b_cross` chooses B.
4. `out->b_icd_other = (B's ICD index != A's)`, `out->b_icd_path` = B's ICD path; `out->path` / `instance` / `itab` / `gipa` are
   B's ICD's (as today, they always describe B's ICD).
5. A B on another ICD is always hetero (`out->hetero = true` even when `compare_identity` would say `ok`).

Log: `MIRROR_ICD` unchanged; `MIRROR_ICD_DIAG candidate path=<p> build_id=<id> skipped=<why>` gains no fields; one new line per
manifest library that was opened: `MIRROR_ICD_DIAG manifest path=<json> library=<so> loaded=<0|1> devices=<n>` (INFO). `MIRROR_CHAOS`
appends ` b_icd=<same|other>` and its `policy=` takes the new value `exec` (was `report`) for a hetero pair.

Unit tests (`test_hetero.cpp`, "H2"): with records built from appendix A (ICD0 `libGLX_nvidia.so.0` = {5080 @0000:01:00.0}, ICD1
`libvulkan_radeon.so` = {iGPU @0000:79:00.0}; the tester: ICD0 `libvulkan_radeon.so` = {9070 XT @0000:03:00.0, iGPU @0000:74:00.0}):

| Case | Expect |
|---|---|
| owner, spec `0000:79:00.0` | icd 1, device 0, how `bdf-other-icd` |
| owner, no spec | `ChaosNoB` (NVIDIA's ICD has no other device: the C0 rule) |
| owner, spec `0000:01:00.0` (A) | `ChaosNoB`, detail "names device A itself" |
| owner, spec `0000:02:00.0` | `GpuBNotFound`, detail lists `libGLX_nvidia.so.0: 0000:01:00.0` and `libvulkan_radeon.so: 0000:79:00.0` |
| owner, spec `79:00` | `BadGpuBSpec` |
| The tester, spec `0000:74:00.0` | icd 0, device 1, how `bdf` |
| The tester, no spec | icd 0, device 1, how `chaos-only` |
| a record without PCI info for B | spec set: `GpuBNotFound` with `-` in the detail |
| `parse_icd_library_path` | `{"file_format_version":"1.0.1","ICD":{"library_path":"libvulkan_radeon.so","api_version":"1.4.328"}}` -> `libvulkan_radeon.so`; `"./lib.so"` with dir `/etc/vulkan/icd.d` -> `/etc/vulkan/icd.d/./lib.so`; a layer manifest -> `""` |
| `icd_manifest_paths` | `VK_DRIVER_FILES=/a.json:/b.json` -> exactly those; unset everything, HOME=/h -> the 5-directory order above |

### 3.3 H3: what the application sees

All of the following apply only when the instance has a pair (`InstanceData::mirror->pair`). Without one every handler is byte for
byte today's (the new `hw_` handlers forward to A and return).

#### 3.3.1 Device extensions

`hw_vkEnumerateDeviceExtensionProperties` (instance.cpp): after today's filter, `intersect_exts(kept, pair.b_exts, pair.hide)`:
an extension is kept when B lists it and `pair.hide` does not hide it; `specVersion = min(A, B)`.

`pair.hide` = `mirror_hide_set()` plus every extension A lists that B does not, plus `gen::kHeteroHiddenExts` (generated, section 4:
extensions whose property structs cannot be merged field by field) plus the fixed list of extensions whose instance-level queries
are not merged (I11): `VK_KHR_fragment_shading_rate`, `VK_EXT_sample_locations`, `VK_KHR_cooperative_matrix`. The features path uses
`pair.hide` and the shown names as `exposed` (`filter_features2(pair.hide, f, nullptr, &shown)`), so the feature structs of every
hidden extension are cleared exactly as for the mirror's own hidden set.

`prepare_device_create` step 1 under a pair: an application extension not in the intersection is dropped for both devices with
`MIRROR_EXT_DROPPED ext=<name> reason=chaos_not_on_b (...)` (WARN, the existing line with a new reason value).

Pure: `std::vector<VkExtensionProperties> intersect_exts(const std::vector<VkExtensionProperties>& a, const
std::vector<VkExtensionProperties>& b, const HideSet& hide);`

Unit test with appendix A's extension lists (owner: 291 names on the 5080, 245 on the iGPU; the fixture files are copied from the
vulkaninfo dumps): among the mirror-allowed extensions, `VK_EXT_pageable_device_local_memory`, `VK_KHR_cooperative_matrix`,
`VK_KHR_unified_image_layouts` are on A only and absent from the result; `VK_KHR_fragment_shading_rate` and
`VK_EXT_sample_locations` are on both and absent (I11); `VK_EXT_external_memory_host` is on both and absent (LAYER_INTERNAL in
`mirror_allow.txt`: hidden by `mirror_hide_set()`, which is part of `pair.hide`); `VK_EXT_memory_priority`, `VK_EXT_custom_border_color`,
`VK_KHR_maintenance7` are on both and present; `VK_AMD_shader_core_properties` (B only) absent. The tester's lists: the six A-only
extensions of the C1 report (`VK_KHR_cooperative_matrix`, `VK_KHR_shader_bfloat16`, `VK_KHR_unified_image_layouts`,
`VK_KHR_video_encode_av1`, `VK_EXT_shader_float8`, `VK_EXT_shader_split_barrier`) are absent; `VK_AMD_shader_core_properties` is
absent although both have it (it is in `kHeteroHiddenExts`).

#### 3.3.2 Features

`features1` / `features2` under a pair: after today's processing of A's answer, B is asked the same question through B's private
instance (`pair` glue: `bring.itab.GetPhysicalDeviceFeatures2` or `icd_get_physdev_proc(bring, "vkGetPhysicalDeviceFeatures2")`), with
a chain that has one node per node of the application's chain, each node `gen::find_feature_struct(sType)`'s struct, allocated
"last member end plus 64 bytes" as `collect_chaos_info` does, skipping nodes `feature_struct_queryable` says B cannot be asked about
(those are treated as all-zero on B). Then every `VkBool32` member of every known node is ANDed:

```cpp
// a := a AND b for every member of fi (VkPhysicalDeviceFeatures: fi with stype VK_STRUCTURE_TYPE_MAX_ENUM). Returns the number cleared.
uint32_t and_features(const gen::FeatureStructInfo& fi, void* a, const void* b /* null: B cannot be asked: all zero */);
```

Nodes of the application's chain that are not feature structs are left alone. Unit test with appendix A: `VkPhysicalDeviceVulkan12Features`
of the 5080 and the iGPU: `bufferDeviceAddressMultiDevice` 1/0 -> 0, `vulkanMemoryModelAvailabilityVisibilityChains` 1/0 -> 0, every
member equal on both unchanged, return value 2; `b == null` clears every set member.

#### 3.3.3 Properties and limits

`hw_vkGetPhysicalDeviceProperties` (new, 1.0) and `properties2` under a pair: A's answer, then `merge_properties(p, pair)`:
`VkPhysicalDeviceProperties` by the table of section 4.1/4.2 (`limits` from `pair.limits`, already merged); for each node of the
`pNext` chain of the 2-form, B is asked with a matching chain (one node per known sType, size from the generated table) and the node
is merged by `gen::merge_property_struct` (section 4.3). An sType without a generated table is left at A's value and named once per
process: `MIRROR_CHAOS_UNMERGED stype=<name> in=<vkGetPhysicalDeviceProperties2|...>` (WARN). The generator guarantees such an sType
can only belong to an extension the application cannot see (section 4.4).

#### 3.3.4 Format and image format properties

New `hw_vkGetPhysicalDeviceFormatProperties{,2,2KHR}` and `hw_vkGetPhysicalDeviceImageFormatProperties{,2,2KHR}` (instance.cpp;
added to the `hw` list in `mirror_overrides.txt`; `vkGetPhysicalDeviceProperties` likewise). Without a pair: forward to A.

```cpp
VkFormatProperties merge_format(const VkFormatProperties& a, const VkFormatProperties& b);          // AND of the three masks
VkFormatProperties3 merge_format3(const VkFormatProperties3& a, const VkFormatProperties3& b);      // AND (64-bit)
// VK_ERROR_FORMAT_NOT_SUPPORTED when either side returned it; else maxExtent per dimension, maxMipLevels, maxArrayLayers,
// maxResourceSize = min, sampleCounts = AND. Other results: the worse of the two (invariant 7).
VkResult merge_image_format(VkResult ra, const VkImageFormatProperties& a, VkResult rb, const VkImageFormatProperties& b,
                            VkImageFormatProperties* out);
```

Output structs of the 2-forms: `VkFormatProperties3` AND; `VkExternalImageFormatProperties` A's (application external objects, I12);
`VkSamplerYcbcrConversionImageFormatProperties.combinedImageSamplerDescriptorCount` max; `VkFilterCubicImageViewImageFormatPropertiesEXT`
AND; any other output node A's value plus `MIRROR_CHAOS_UNMERGED`. Input structs of `VkPhysicalDeviceImageFormatInfo2`'s chain
(`VkImageFormatListCreateInfo`, `VkImageStencilUsageCreateInfo`, `VkPhysicalDeviceExternalImageFormatInfo`) are passed to B as they
are (no handles).

Unit tests: `merge_format` with A optimal = `0x1fd80`-style masks (any two masks: result is the AND), `merge_image_format`:
`(SUCCESS, {16384x16384x1, 15, 2048, 15 samples}, SUCCESS, {16384x16384x1, 15, 8192, 0xf})` -> `{.., 15, 2048, 0xf}`; either
`FORMAT_NOT_SUPPORTED` -> `FORMAT_NOT_SUPPORTED`. Fixture fact: `D24_UNORM_S8_UINT` is usable on the 5080 and not on the iGPU (appendix
A, memory-type "usable for" lists), so the application sees it unsupported.

#### 3.3.5 Subgroup size [spec]

The application is shown `subgroupSize` = A's (32 on the 5080), `minSubgroupSize = max`, `maxSubgroupSize = min` (32/32 here),
`requiredSubgroupSizeStages = AND` (FRAGMENT | COMPUTE | TASK | MESH here). B (RADV) runs at 64 by default, so a shader whose result
depends on the subgroup size would differ on B. Under a pair, when `sg_a.size != sg_b.size`, `sg_b.min_size <= sg_a.size <=
sg_b.max_size` and B reports `subgroupSizeControl`:

1. `prepare_device_create` adds `VkPhysicalDeviceSubgroupSizeControlFeatures{subgroupSizeControl = VK_TRUE}` (or sets it in B's
   `VkPhysicalDeviceVulkan13Features` node) to **B's chain only**.
2. A new directive `b_extra VkPipelineShaderStageCreateInfo hetero_stage` makes the generated fixer call
   `hetero_stage(c, o)` on B's arena copy of every stage of `vkCreateComputePipelines` / `vkCreateGraphicsPipelines`: when the stage is in
   `sg_b.required_stages`, has no `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` and neither
   `ALLOW_VARYING_SUBGROUP_SIZE` nor `REQUIRE_FULL_SUBGROUPS`, it prepends `{requiredSubgroupSize = sg_a.size}` (counted `sg_forced`);
   a stage outside `sg_b.required_stages` (vertex, tessellation, geometry on RADV) is counted `sg_unforced` and left alone.

Pure: `bool force_subgroup(uint32_t a_size, uint32_t b_min, uint32_t b_max, VkShaderStageFlags b_stages, VkShaderStageFlagBits stage,
VkPipelineShaderStageCreateFlags flags, bool has_required)`. Tests: (32, 32, 64, F|C|TASK|MESH, COMPUTE, 0, false) -> true; VERTEX ->
false; flags `ALLOW_VARYING` -> false; `has_required` -> false; (32, 64, 64, ...) -> false.

### 3.4 H4: merged requirements, mirrored layout

Pure:

```cpp
// H4: size and alignment the maximum, dedicated OR, bits = A's restricted to A types whose mapped B type B allows. When the restriction
// is empty: out = a unchanged and b_unmapped = true (the caller degrades B). differ: a and b were not identical.
MergedReqs merge_reqs(const Reqs& a, const Reqs& b, const MemTypeMap& m);
uint32_t restrict_type_bits(uint32_t a_bits, uint32_t b_bits, const MemTypeMap& m);
```

Glue (memory.cpp), every path only when `md->hetero && w->mask has B && b_live(md)` (inside `BSanctioned` after the gate):

| Entry point | B's answer from |
|---|---|
| `hw_vkGetBufferMemoryRequirements`, `hw_vkGetImageMemoryRequirements` | B's `Get{Buffer,Image}MemoryRequirements` on `w->real[1]` |
| `hw_vkGet{Buffer,Image}MemoryRequirements2{,KHR}` | B's 2-form with `fix_ptr(info, 1, ...)` (plane info passes through); output chain: `VkMemoryDedicatedRequirements` merged (OR) |
| `hw_vkGetDevice{Buffer,Image}MemoryRequirements{,KHR}` | B's device-level form with `b_create_info(md, ci, c[1])` (below); when B's pointer is null: a temporary B buffer / image from that create info, queried and destroyed at once (no memory) |

**B's create info for a device-level query** is built by the same helper as B's real create: `b_create_info(md, ci, c[1])` =
`per_device_ci` + `map_sharing` (3.6.5) + the dmabuf handle type when `hw_vkCreate*` would add it (`add_dmabuf_info`) + the
application's export infos removed (IV18). `hw_vkCreateBuffer` / `hw_vkCreateImage` call the same helper, and the temporary-object
fallback uses it too, so no create info handed to B for a requirements query carries A's CONCURRENT families (the 5080's family 5
does not exist on the iGPU). Unit / twin case: `WDBTWIN_HETERO=1` with CONCURRENT `[0, 1]` -> `vkGetDeviceImageMemoryRequirements`
equals `vkGetImageMemoryRequirements` of the created image.

On `b_unmapped`: `b_failed(md, name, VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_reqs_unmapped", "buffer:0x.." | "image:0x..")`
and A's unrestricted answer is returned (H4). `assert_reqs` is not called under hetero. Counted `reqs_merged`, `reqs_differ`.
The merged size is stored on the wrapper (`a_size`, `b_size`, `merged`) for 3.4.1 and IV16 (`note_bind` uses the merged size).

#### 3.4.1 Dedicated allocations with differing sizes

Vulkan requires `allocationSize` of a dedicated allocation to equal that device's `VkMemoryRequirements::size` for the named
resource (VUID-VkMemoryDedicatedAllocateInfo-image-02964 / buffer-02965); the application passes the merged size. In
`hw_vkAllocateMemory` under a pair, for each side `d` whose own size (stored at merge time on the image / buffer wrapper) differs from
`ai->allocationSize`: when side `d` does not require dedicated, `VkMemoryDedicatedAllocateInfo` is removed from side `d`'s arena copy
of the chain (a larger plain allocation is valid); otherwise side `d`'s `allocationSize` is its own size and that side's map, flush
and invalidate ranges are clamped to it (`MemExt::size_d[2]`). Pure:

```cpp
struct DedicatedPlan { bool keep[2]; uint64_t size[2]; };
DedicatedPlan merge_dedicated(uint64_t app_size, uint64_t a_size, uint64_t b_size, bool a_requires, bool b_requires);
```

Tests: `(0x11000, a 0x10000, b 0x11000, requires a0 b0)` -> A strips dedicated (size 0x11000), B keeps it with 0x11000; `(requires a1)`
-> A keeps dedicated at 0x10000.

Log: `MIRROR_CHAOS_REQS kind=<buffer|image|device_buffer|device_image> a_size=<n> b_size=<n> size=<n> a_align=<n> b_align=<n>
align=<n> a_bits=0x<x> b_bits=0x<x> bits=0x<x> dedicated=<0|1>` (INFO for the first 8 that differ per process, DEBUG after).

Unit tests (appendix A tables; `m` = map 5080 -> iGPU = `{none, 0, 2, 5, 3}`):

| a | b | expect |
|---|---|---|
| `{0x10000, 0x100, 0x1f}` | `{0x11000, 0x1000, 0x7ff}` | `{0x11000, 0x1000, 0x1e}` (type 0 removed: no B type), differ |
| bits `0x1e` | bits `0x0b` (B types 0, 1, 3) | bits `0x12` (A1 -> 0 and A4 -> 3 allowed; A2 -> 2, A3 -> 5 not) |
| bits `0x04` | bits `0x01` | `b_unmapped`, out = a |
| identical | identical | out = a, `differ == false` |
| dedicated: a prefers 0 requires 0, b prefers 1 requires 1 | | prefers 1, requires 1 |
| The tester (map 9070 -> iGPU = `{0,0,2,3,3,5,5}`), a bits `0x7f`, b bits `0x7ff` | | bits `0x7f` |

### 3.5 H5: the memory-type map

Pure:

```cpp
// For each A type: the first B type whose flags equal A's (Equal); else the first B type with flags ⊇ A's and (flags & kClassBits) equal
// to A's (Class: B may add HOST_COHERENT and nothing else that changes the class); else kNone (None). A type with no flags (NVIDIA's type 0)
// has class 0 and maps only to a B type with no class bit (none on RADV).
MemTypeMap map_memory_types(const std::vector<MemTypeId>& a, const std::vector<MemTypeId>& b);
```

`kClassBits` makes the brief's four classes (device-local only; upload = host-visible not cached; readback = host-visible cached;
device-local host-visible) exact: they are the four populated values of `flags & kClassBits` on the pairs, and a refusing flag
(`classify_mem`'s `kRefuseFlags`) or `LAZILY_ALLOCATED` / `PROTECTED` is a class of its own. `classify_mem` and every decision of
`decide_alloc` keep using A's flags (unchanged).

Where it is used: IV1, IV2, IV3, IV4, IV8, V1, and `restrict_type_bits` (3.4). In `hw_vkAllocateMemory` under a pair: `a[1]` is always
an arena copy (`c[1].alloc<VkMemoryAllocateInfo>(1)`, then `*copy = *a[1]`), its `memoryTypeIndex = pair.mem.b[ai->memoryTypeIndex]`;
`kNone` -> `b_failed(..., "chaos_memtype_unmapped", "memtype:<i>")` before `alloc_paired` (the allocation is then made on A alone:
`b_usable()` is false). In `alloc_dmabuf` / `alloc_hostptr` for device 1: `pick_import_type(m.mem_b, bits, mapped, type_flags(m.mem_b,
mapped), &idx)`.

Log, once per process (with the report claim) and at INFO: one line per A type,
`MIRROR_CHAOS_MAP memtype a=<i> a_flags=<DL|HV|..>/h<heap> b=<j|none> b_flags=<..>/h<heap>|- how=<equal|class|none> class=<device|upload|readback|refused>`
(class from `classify_mem(A's flags)`).

Unit tests (appendix A):

| A -> B | expect |
|---|---|
| 5080 -> iGPU (owner) | `a0 none (flags 0)`, `a1 -> 0 equal`, `a2 -> 2 equal`, `a3 -> 5 equal`, `a4 -> 3 equal` |
| 9070 XT -> iGPU (the tester) | `0->0, 1->0, 2->2, 3->3, 4->3, 5->5, 6->5`, all equal |
| iGPU -> 5080 (reverse) | `0->1, 1->1, 2->2, 3->4, 4->4, 5->3, 6->3`, `7..10 none` (AMD device-coherent flags are class bits) |
| synthetic `{DL\|HV}` -> `{DL\|HV\|HC}` | `0 -> 0 class` |
| synthetic `{HV\|HC}` -> `{HV\|HC\|HCACHED, HV\|HC\|DEVICE_COHERENT_AMD}` | `none` |
| twin hetero (3.12): lavapipe `{DL\|HV\|HC\|HCACHED}` -> `{HV\|HC (decoy), DL\|HV\|HC\|HCACHED}` | `0 -> 1 equal` |

#### 3.5.1 LINEAR images in host-visible memory [spec]

The application writes a LINEAR image through its mapping at the offsets A's `vkGetImageSubresourceLayout` gave it; B reads the same
bytes with its own layout. At `bind1` / `bind_all` under a pair, for an image created with `VK_IMAGE_TILING_LINEAR` bound to memory whose
A type is host visible: compare A's and B's `VkSubresourceLayout` (offset, rowPitch, arrayPitch, depthPitch) for every mip level and
array layer of each aspect; any difference -> `b_failed(..., "chaos_linear_layout", "image:0x..")`. Pure:
`bool linear_layouts_equal(const VkSubresourceLayout* a, const VkSubresourceLayout* b, uint32_t n)`. Stage 2.

### 3.6 H6: the queue map

#### 3.6.1 Families, indices, the slots

Pure:

```cpp
// For each A family: needed = flags & kUsedQueueBits; the lowest B family whose (flags, plus TRANSFER when it has GRAPHICS or COMPUTE)
// ⊇ needed, whose minImageTransferGranularity is granularity_ok against A's (B component-wise <= A; A's (0,0,0) matches only B's
// (0,0,0)), and whose timestampValidBits != 0 whenever A's != 0. A sparse-only family needs SPARSE_BINDING (2026-11-18: vkd3d-proton
// submits semaphore-only batches to RADV's sparse queue; unmapped, B degraded with chaos_queue_unmapped). needed == 0 (video-only,
// optical-flow-only families): kNone. QFam carries flags, count, gran (VkExtent3D) and ts_bits.
QueueMap map_queue_families(const std::vector<QFam>& a, const std::vector<QFam>& b);
bool granularity_ok(VkExtent3D a, VkExtent3D b);
// index = min(a_index, b.count - 1); kNone family -> {kNone, 0}.
QSlot map_queue(const QueueMap& m, const std::vector<QFam>& b, uint32_t a_family, uint32_t a_index);
// shared[k] = true when another created A queue maps to the same B slot.
```

At `on_device_created`, `HeteroDev::slots` is filled from the application's queue create infos (`md->families` and the counts): every
`(family, index < queueCount)` gets its B slot and the `shared` flag. `register_queue` fetches B's queue with `icd_get_queue(md.icd_b,
slot.b.family, slot.b.index)` and fills `QueueEntry::b_family`, `b_index`, `b_shared`; a `kNone` slot leaves `QueueEntry::b == null`.
The B-queue lock (`bq_mutex`, keyed by B's queue handle) already serialises two A queues that share one B queue.

`submit_impl` under hetero on an entry with `b == null` while B is usable: `b_failed(md, "vkQueueSubmit", VK_ERROR_FEATURE_NOT_PRESENT,
a_result, "chaos_queue_unmapped", "queue:0x..")` before B's half.

Idle probe, teardown drain and `b_device_idle` iterate the distinct B handles.

Log, once per process at INFO, one line per A family:
`MIRROR_CHAOS_MAP queue a_family=<i> a_flags=<G|C|T|SB|VD|VE|OF> a_count=<n> b_family=<j|none> b_flags=<..>|- b_count=<n>|-`;
and at `register_queue`, once per A queue: `MIRROR_CHAOS_MAP queue_slot a=<f>:<i> b=<f>:<i>|none shared=<0|1>`.

Unit tests (appendix A):

| A -> B | map | slots of wdb_smoke's queues |
|---|---|---|
| 5080 -> iGPU | `0->0, 1->0, 2->0, 3->0, 4->0, 5->0` (lowest index wins: B family 0 has G\|C\|T) | wdb_smoke creates `0:0, 0:1, 2:0` -> all `0:0`, shared |
| 9070 XT -> iGPU | `0->0, 1->0, 2 none, 3 none, 4 none` | wdb_smoke `0:0, 1:0` -> `0:0`, `0:0`, shared |
| iGPU -> 5080 | `0->0, 1->0, 2..4 none` | - |
| synthetic A `{T}` -> B `{G\|C}` (no T bit) | `0 -> 0` (transfer implied by G/C) | - |
| `map_queue` 5080 (0, 15) | `{0, 0}` | - |
| synthetic A `{T, gran 1,1,1, ts 64}` -> B `{T gran 8,8,8, ts 64}` | `none` (coarser granularity) | - |
| synthetic A `{T, gran 1,1,1, ts 64}` -> B `{T gran 8,8,8}, {G\|C\|T gran 1,1,1, ts 64}` | `0 -> 1` | - |
| synthetic A `{T, gran 1,1,1, ts 64}` -> B `{T gran 1,1,1, ts 0}` | `none` (no timestamps) | - |

#### 3.6.2 B's queue create infos

```cpp
struct BQueueInfo { uint32_t family; uint32_t count; float prio[16]; };
// One info per B family that a created A queue maps to; count = 1 + the largest mapped index; prio[i] = the largest priority of the
// A queues mapped to (family, i). Returns the number of infos (<= cap). Protected (flags != 0) A infos are skipped, as on A.
uint32_t plan_b_queue_infos(const VkDeviceQueueCreateInfo* app, uint32_t n, const QueueMap& m, const std::vector<QFam>& b,
                            BQueueInfo* out, uint32_t cap);
```

The pNext of an A queue create info (global priority, ...) is copied to the B info of its family when the struct's extension is in
the intersection; else dropped for B (logged once per sType like II4). Test: wdb_smoke on the 5080 (`{0, 2, [1, 1]}, {2, 1, [1]}`) ->
`{0, 1, [1.0]}`; on the 9070 XT (`{0, 1, [1]}, {1, 1, [1]}`) -> `{0, 1, [1.0]}`; priorities `{0, 2, [0.5, 1.0]}` -> `{0, 1, [1.0]}`.

#### 3.6.3 B's feature chain

`prepare_device_create` under a pair: in `copy_chain(..., drop, ...)` for B, a node is also dropped when it is a feature struct
(`gen::find_feature_struct`) that B cannot be asked about (`feature_struct_queryable(B's instance api, B's api, B's extension names)`
false). Log once per sType: `MIRROR_CHAOS_CHAIN_DROPPED stype=<name> reason=not_on_b` (WARN). By H3 the application cannot have set a
member of such a struct to true unless it ignored the query, in which case B's device creation would have failed anyway.

#### 3.6.4 Families inside generated commands: new directives

`mirror_overrides.txt` gains:

```
b_family VkCommandPoolCreateInfo.queueFamilyIndex
b_family_barrier VkBufferMemoryBarrier VkBufferMemoryBarrier2 VkImageMemoryBarrier VkImageMemoryBarrier2
b_family_hw VkDeviceQueueCreateInfo.queueFamilyIndex VkDeviceQueueInfo2.queueFamilyIndex vkGetDeviceQueue.queueFamilyIndex
b_family_hw VkBufferCreateInfo.pQueueFamilyIndices VkImageCreateInfo.pQueueFamilyIndices VkSwapchainCreateInfoKHR.pQueueFamilyIndices
b_memtype_hw VkMemoryAllocateInfo.memoryTypeIndex
b_extra VkPipelineShaderStageCreateInfo hetero_stage
post_create vkCreateCommandPool on_create_command_pool
hw vkGetPhysicalDeviceProperties vkGetPhysicalDeviceFormatProperties{,2,2KHR} vkGetPhysicalDeviceImageFormatProperties{,2,2KHR}
```

Generator (`mirror.py`) semantics:

- `b_family <Struct.member>`: the struct joins the set of structs that get a fixer (it is copied into the arena for device 1 even
  without handles); in the fixer, for `d == 1 && c.md && c.md->hetero`: `o->member = hetero_map_family(c, o->member)`.
- `b_family_barrier <Struct>...`: in the fixer for `d == 1` under hetero:
  `hetero_barrier(c, &o->srcQueueFamilyIndex, &o->dstQueueFamilyIndex, <&o->oldLayout and &o->newLayout for image barriers, null for buffers>)`.
- `b_family_hw`, `b_memtype_hw`: documentation only (the hand-written code maps it); they satisfy the completeness check.
- `b_extra <Struct> <hook>`: in the fixer for `d == 1` under hetero, `hook(c, o)` after the handle members are fixed.
- The completeness check of 2.1 pass 3.
- Every generated command sets `wd_uc.md = wd_md` before the fixers run; `cmd`-class commands also set `wd_uc.cb_family =
  st->family_a`.

Runtime hooks (runtime.h declarations, hetero.cpp definitions):

```cpp
uint32_t hetero_map_family(const UnwrapCtx& c, uint32_t a_family);  // special values (IGNORED, EXTERNAL, FOREIGN) unchanged; kNone -> IGNORED + count
void hetero_barrier(const UnwrapCtx& c, uint32_t* src, uint32_t* dst, VkImageLayout* old_layout, const VkImageLayout* new_layout);
void hetero_stage(const UnwrapCtx& c, VkPipelineShaderStageCreateInfo* stage);  // 3.3.5
```

`hetero_barrier` applies the pure rule:

```cpp
struct BarrierRewrite { uint32_t src, dst; bool keep_transition; };
// src/dst: A families or IGNORED / EXTERNAL / FOREIGN. cb_family: the A family of the recording command buffer's pool.
//  - src == dst, or either IGNORED: no ownership transfer: both mapped (IGNORED stays), transition kept.
//  - one side EXTERNAL / FOREIGN: the other mapped, the special value kept, transition kept.
//  - X != Y, map(X) != map(Y): (map(X), map(Y)), transition kept.
//  - X != Y, map(X) == map(Y): no transfer on B. Both become IGNORED. The release half (cb_family == X) keeps the transition; the
//    acquire half (cb_family == Y) drops it (old_layout := new_layout), so B transitions once. cb_family neither: both IGNORED, kept.
BarrierRewrite rewrite_barrier_families(uint32_t src, uint32_t dst, uint32_t cb_family, const QueueMap& m);
```

Tests (5080 -> iGPU, all families -> 0): `(2, 0, cb 2)` -> `{IGNORED, IGNORED, keep}`; `(2, 0, cb 0)` -> `{IGNORED, IGNORED, drop}`;
`(0, EXTERNAL, cb 0)` -> `{0, EXTERNAL, keep}`; `(IGNORED, IGNORED)` -> unchanged; `(0, 0)` -> `{0, 0, keep}`; twin hetero map `0 -> 1`:
`(0, FOREIGN, cb 0)` -> `{1, FOREIGN, keep}`; a synthetic map `{0->0, 1->1}`: `(1, 0, cb 1)` -> `{1, 0, keep}`.

#### 3.6.5 Sharing lists

```cpp
// CONCURRENT with A families -> B families (mapped, kNone dropped, duplicates removed). Fewer than two left: EXCLUSIVE, n = 0.
struct Sharing { VkSharingMode mode; uint32_t n; };
Sharing map_sharing(VkSharingMode mode, const uint32_t* fams, uint32_t n, const QueueMap& m, uint32_t* out, uint32_t cap);
```

Used by `hw_vkCreateBuffer` / `hw_vkCreateImage` (on B's copy of the create info, `per_device_ci(ci, 1, ...)`) and by `make_proxies`.
An EXCLUSIVE B resource that the application uses on two A queues mapping to one B family needs no ownership transfer on B (same
family), so dropping to EXCLUSIVE is exact. Tests: 5080 CONCURRENT `[0, 2]` -> EXCLUSIVE; 9070 `[0, 1]` -> EXCLUSIVE; synthetic map
`{0->0, 1->1}` `[0, 1]` -> CONCURRENT `[0, 1]`; `[0, 3]` with 3 -> none -> EXCLUSIVE.

#### 3.6.6 The layer's own B-side families (stage 3)

`slot_for`, `ring_entry_make`, `make_rig`, `selftest`, `bench`: every B-side `VkCommandPoolCreateInfo.queueFamilyIndex` and every
`family` handed to `record_produce` / `record_consume` for device 1 is the B queue's `QueueEntry::b_family` (the present queue's) or,
for the self-test, `map_queue(...)` of the self-test's A family. `Bench` gets `uint32_t family_d[2]` (A's, B's) replacing `family`.

#### 3.6.7 Timeline waits on a shared B queue [spec]

Two A queues sharing one B queue turn a valid cross-queue wait-before-signal (wdb_smoke `timeline`: "wait-before-signal across two
queues", submitted to `Q(1)` before `Q(0)` signals) into a wait on B's single queue that only a later submission to the same queue can
satisfy: B deadlocks. Detection, before B's half of a submit on an entry with `b_shared`:

```cpp
// Per timeline semaphore wrapper (sync.cpp, new atomic field b_known): the largest value B is known to reach: max of B's counter at the
// last query, every signal value submitted to B, and every host signal forwarded to B.
// Unsafe: the B queue is shared and some timeline wait value of the batch exceeds b_known.
bool shared_queue_wait_unsafe(bool b_queue_shared, uint64_t wait_value, uint64_t b_known);
```

Unsafe -> `b_failed(md, "vkQueueSubmit", VK_ERROR_FEATURE_NOT_PRESENT, a_result, "chaos_shared_queue_wait", "semaphore:0x..")` and the
batch goes to A only. Tests: (true, 24, 22) -> true; (true, 22, 22) -> false; (false, 24, 22) -> false; (true, 0, 0) -> false.

Order within one `vkQueueSubmit` (the check runs before any of B's half is submitted): for each batch in order, its waits are checked
against `b_known` as it stood before this batch, then its signals are added. Signals of batches not yet checked never count, so batch
0 waiting on S=5 while batch 1 of the same submit signals S=5 on a shared queue is unsafe (test `submit_waits_unsafe`, pure, over a
list of batches). `b_known` is maintained only when `md->hetero != null`: outside hetero no field is written (H13).

### 3.7 H7: host memory between the devices

1. `host_probe_skip`: the `hetero` clause goes; `WDB_TEST_MEM=no_probe` still skips.
2. `probe_topology` under hetero: `probe_va` is skipped (note `skipped: two cards`); `probe_replay` runs only when
   `ProbeInput::replay_allowed` and maps B's type through `mem_map`; `probe_hostptr` and `probe_dmabuf` run as today (they already
   use each side's own table; A exports and B imports, which is the direction that works on the owner's pair).
3. `decide_host_rung` unchanged: dmabuf, then hostptr, then shadow; a rung only when its probe said yes.
4. The per-allocation rungs use the mapped B type (IV3, IV4). B's import type comes from B's own table
   (`hetero::pick_import_type_b`): the mapped type when its flags fit the import's allowed types, else any allowed type with exactly
   those flags, else one that keeps `HOST_VISIBLE | HOST_COHERENT` and adds at most `HOST_CACHED` (dropping `DEVICE_LOCAL` is
   allowed: an import is system memory, B's GPU sees the CPU's writes through a coherent type, and the layer never CPU-maps B's
   import). Measured on the owner's iGPU (stage 2): RADV allows only type 5 (`HV|HC|HCACHED`, bits `0x20`) for a host pointer, while
   the upload types map to type 2 (`HV|HC`); with equality alone every upload allocation fell back to the shadow
   (`hostptr_import_failed`) although the probe said yes. A failed import falls back to the shadow rung as on one card; it does not
   degrade B (`create_wrapped(..., chaos_degrade = false)`).
5. The AFR transport self-test (`xfer_select.cpp`) already tests B->A then A->B with each device's own types; with the families of
   3.6.6 it runs unchanged. Expected on the owner's pair: dmabuf `fail` (B->A first: RADV export, NVIDIA import fails, `step=c_import`),
   hostptr `ok`, `AFR_XFER rung=hostptr basis=hostptr_selftest`.
6. **Cross-driver dma-buf CPU maps (safety).** The brief records that hostshare crashed with SIGBUS above 4K on exactly this pair
   (NVIDIA exports, RADV imports, B's import CPU-mapped); only 4K was verified. `probe_dmabuf` CPU-maps B's import at `kPage` =
   65536 bytes and reads it in `pattern_ok`, inside the application's `vkCreateDevice`, and nothing in the layer catches SIGBUS
   (`common/sigblock.h` leaves it unblocked): the application would die, which is worse than pass-through and breaks H8. Therefore,
   on a cross-driver pair (`pair.same_driver` false) neither the probe nor the dmabuf rung ever CPU-maps B's import of an A-exported
   dma-buf. Until a GPU-side check exists (B copies the import into a B-owned host-visible buffer and the layer compares that),
   `probe_dmabuf` stays skipped on a cross-driver pair with the note `skipped: cross-driver dma-buf CPU map (SIGBUS)`, and
   `host_rung` comes from hostptr. Stage 2 pre-step: a standalone 64 KiB and 16 MiB map check, run outside the layer, before the
   skip is ever lifted. **Result (2026-11-18, owner's pair, `scratchpad/chaos-s2/prestep/dmabuf_map.cpp`, each size in a forked
   child): SIGBUS at 4 KiB, 64 KiB and 16 MiB** (A type 2 exported, B's fd bits `0x420`, imported as B type 5 `HV|HC|HCACHED`, mapped,
   the first read faults). The brief's "4K verified" was a GPU-side check. The skip stays.
   **Same driver too (2026-11-18, the tester's RX 9070 XT + integrated GPU, both RADV, kernel 7.2.9):** the first CPU read of B's
   mapping of A's dma-buf faults (gdb: `BUS_ADRERR`, offset 0 of the mapping on B's render node, at 4 KiB already: hostshare's
   "4 KiB passes" was its two GPU-side steps; the third, the CPU map, faulted). A matrix (`scratchpad/tester/pair/dmabuf_cpu_matrix.cpp`, every access in a
   forked child): every host-visible exporter type on either device (GTT, VRAM/BAR, cached), 4 KiB / 64 KiB / 1 MiB, first
   word, last word, write: SIGBUS in both directions; an import on a second VkDevice of the same GPU and an `mmap` of the
   dma-buf fd itself work. amdgpu cannot CPU-fault a buffer imported from another device through the importer. The unfixed
   layer killed vkcheck (exit 135) in `vkCreateDevice` on that pair, and would have on two RX 9070 XT cards (ordinary TwoCard).
   Since then two physical devices read B's mapping only in a forked child (`dmabuf_read_mode`, `child_read_pattern`,
   topology.h): `dmabuf=no` with the note `B's CPU mapping of A's dma-buf, read in a forked child: SIGBUS (two devices)`, and
   `host_rung=hostptr`. The GPU paths through the same dma-buf pass at every size (A CPU write -> B GPU copy, B GPU write ->
   A CPU read): the AFR transport's dmabuf rung (GPU copies only, the importer never mapped) is unaffected.
   **Ruling 48 (2026-11-18):** on two physical devices the probe is GPU-side (B copies its import into a buffer B owns, the
   layer compares that: `dmabuf=yes` with the note `two devices: B's GPU copied its import of A's dma-buf ... a2->b2:ok a3->b2:ok`
   on the tester's pair); the forked CPU read is a debug-level diagnostic only. The host rung on two devices is still hostptr, never
   dmabuf: a live import makes every submit of the importer wait for the exporter's work (DESIGN.md, "Two physical devices take
   hostptr"), and the hostptr rung now imports into RADV's cached type (ruling 48 b), so upload memory is shared, not shadowed.

Expected `MIRROR_TOPOLOGY` on the owner's pair (stage 2): `topology=TwoCard same_physical=0 ... replay=skipped/VK_SUCCESS
va_overlap=skipped/VK_SUCCESS ... b_exec=full ... host_rung=hostptr hostptr=yes/VK_SUCCESS dmabuf=skipped/VK_SUCCESS ... hetero=1
pair_driver=cross b_icd=other`. The probe lines carry the existing format.

### 3.8 H8: B failure degrades; the B budget

#### 3.8.1 Every B failure degrades under hetero

1. `on_instance_created`: when the pair exists, `st->fail_policy = Degrade`; a `WDB_B_FAIL=lost` request logs once per process
   `MIRROR_CHAOS_FAIL_POLICY requested=lost used=degrade` (WARN).
2. `b_failed(md, what, r, a_result, reason, object)` (state.cpp): under `md.report.caps.hetero` a reason that does not start with
   `chaos_` is prefixed (`b_error` -> `chaos_b_error`, `b_lag_timeout` -> `chaos_b_lag_timeout`, ...). The line stays
   `MIRROR_B_DEGRADED reason=<r> what=<call> object=<o> vk=<VkResult> b_lag_ms=<n>`.
3. New explicit reasons: `chaos_memtype_unmapped`, `chaos_reqs_unmapped`, `chaos_queue_unmapped`, `chaos_shared_queue_wait`,
   `chaos_b_budget`, `chaos_linear_layout`, `chaos_create` (a generated or hand-written create failed on B), `chaos_action` (a
   generated action failed on B), `chaos_b_error` (a hand-written B path of item 7), `chaos_app_external` (the application's own
   import or export of external memory / semaphores / fences: IV18, IV19).
4. Runtime hook for the generated code (runtime.h, defined in state.cpp):
   `bool hetero_b_failed(const MirrorDevice* md, uint32_t cmd_id, VkResult rb, bool create);` returns false without hetero; with it,
   calls `b_failed(..., create ? "chaos_create" : "chaos_action", ...)` and returns true.
5. Generator (`emit_create`, `emit_batch_create`, `emit_cmd_or_action` for `action`): after the per-device loop, when
   `wd_r[0] >= 0 && wd_r[1] < 0 && hetero_b_failed(wd_md, kCmd_x, wd_r[1], <create>)`: `create` sets `wd_mask = kMaskA` and
   `wd_r[1] = VK_SUCCESS` (the wrapper is made on A alone, nothing is undone on A); batch creates do the same per element (A's
   elements kept, B's partial elements destroyed under `BSanctioned` as today); `action` returns `wd_r[0]`. Batch creates under
   hetero: an element that A produced and B did not is kept on A alone (mask A) and calls `hetero_b_failed(..., create=true)`
   **whatever the sign of B's VkResult** (B may return the positive `VK_PIPELINE_COMPILE_REQUIRED` with a null element); it is not
   destroyed and `VK_ERROR_UNKNOWN` is not returned. Test (`test_mirror_unwrap.cpp`): B returns `VK_PIPELINE_COMPILE_REQUIRED` with a
   null element -> the application gets A's pipeline and `VK_SUCCESS`.
6. `create_wrapped` (state.h): same rule for the hand-written creates (memory, buffers, images, pools, fences, semaphores, templates):
   when `r[0] >= 0 && r[1] < 0 && md.report.caps.hetero`, `b_failed(..., "chaos_create")`, wrap A alone.
7. Hand-written B paths. Bind, flush, map, the submit's B half and the waits already call `b_failed` / `fail_b`, which now degrade.
   The following do **not** (they return a B-only error or undo A, invariant 7) and are changed: under `md.report.caps.hetero`, every
   site that combines results with `worse(ra, rb)` or undoes A because B failed calls `b_failed(md, <cmd>, rb, ra, "chaos_b_error",
   ...)` and returns `ra`, keeping A's objects (B's side null, `e->cb[1] = VK_NULL_HANDLE`, descriptor-set mask A). Sites:
   `cmdbuf.cpp` `hw_vkAllocateCommandBuffers` (frees A and returns `rb`), `hw_vkBeginCommandBuffer` (returns `rb` after A has begun),
   `hw_vkEndCommandBuffer`, `hw_vkResetCommandPool`, `hw_vkResetCommandBuffer` (`worse`); `objects.cpp` `hw_vkAllocateDescriptorSets`
   (undoes and returns `worse`), `hw_vkFreeDescriptorSets`, `hw_vkResetDescriptorPool` (`worse`); `afr_results.cpp:930` (stage 3).
   The two `return rb` in `memory.cpp` (`alloc_dmabuf`, `alloc_paired`) are `create_wrapped` lambdas and follow item 6. Stage 1 work item: a grep of every `worse(` and `return rb`
   in `src/layer/mirror/*.cpp`, each site either changed or listed as not reached under hetero. Twin case T.9b (5.1.2).
8. AFR: a degraded B turns AFR off (`begin_present` -> `AFR_OFF reason=b_degraded`), unchanged.

Invariant 7 changes only under hetero (owner decision 2 of 2026-10-23). Unit tests: `create_wrapped` with recording lambdas (B fails
-> mask A, one `b_failed` call, A not destroyed; without hetero -> A destroyed, B's error returned); the reason prefix
(`chaos_reason("b_error") == "chaos_b_error"`, `chaos_reason("chaos_b_budget") == "chaos_b_budget"`); `test_mirror_unwrap.cpp` runs a
generated create and an action against fake devices with a hetero `HeteroDev` and a failing B.

#### 3.8.2 Device creation failure on B

`icd_create_device` failing under hetero keeps today's device-level fallback (`MIRROR_FALLBACK action=pass_through reason=device_b:
device_failed ...`, this device runs without B; strict fails). That is "A continues alone" at the only point where no B exists yet.

#### 3.8.3 The B budget (stage 1 for the sites stage 1 enables, stage 2 for the rest)

Stage 1 makes B execute on the real iGPU, whose 512 MiB carve-out the brief saw lose B, and it changes the existing `run_stage1.sh`
chaos step on the tester's rig from report-only to an executing B: the cap is enforced from stage 1. Stage 1 sites: `alloc_paired`,
`bind_image_private_b`, `ensure_twin`, the replay probe, the `rb_pair` / readback twin buffer, and the stall gadget. Stage 2 adds only
the import, AFR and proxy sites.

Knob `WDB_TEST_CHAOS_B_MAX_MB` (default 256, integer 1..65536; anything else WARNs and uses 256), read into `InstanceState`, applied only
under hetero: `HeteroDev::cap_bytes = mb << 20`.

```cpp
bool budget_admit(uint64_t used, uint64_t size, uint64_t cap);  // used + size <= cap (no overflow); cap == 0: always
```

Every B `vkAllocateMemory` the layer makes goes through `hetero_b_alloc(md, size, what)` before the call and `hetero_b_alloc_done(md,
mem, size)` after a success; every B `vkFreeMemory` (direct or deferred) through `hetero_b_free(md, mem)`. Sites (all stages): `alloc_paired`,
`alloc_dmabuf` (the import's size), `alloc_hostptr` (B's import), `bind_image_private_b`, `ensure_twin`, `xfer.cpp make_memcpy /
make_hostptr / make_dmabuf` (B side), `xfer_select.cpp make_rig` (B), `afr_present.cpp make_staging` (B) and `make_proxies` (proxy
memory), `topology.cpp` probes (B side, 64 KiB each). Refused admission: `b_failed(md, what, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS,
"chaos_b_budget", "bytes:<size>")` before the driver is asked; the caller continues as for a failed B allocation (A alone, or the AFR
step fails and turns AFR off).

Logs: `MIRROR_CHAOS_BUDGET cap_mb=<n> used=<bytes> peak=<bytes> allocs=<n> why=<destroy|degrade>` (INFO at device destroy and at the
degrade); `MIRROR_STATS` appends ` chaos_b_bytes=<n> chaos_b_peak=<n> chaos_reqs_differ=<n> chaos_sg_forced=<n> chaos_sg_unforced=<n>`
under hetero only (absent otherwise: the line is unchanged outside hetero).

Tests: `budget_admit(192 MiB, 64 MiB, 256 MiB)` true; `(200 MiB, 64 MiB, 256 MiB)` false; `(UINT64_MAX - 1, 2, X)` false (overflow);
`(any, any, 0)` true.

### 3.9 H9: verification across different rasterisers

#### 3.9.1 The comparison

Pure (`afr_present_logic.h`):

```cpp
struct VerifyDiff { uint64_t px = 0, diff_px = 0; uint32_t max_delta = 0; bool supported = true; bool exact = true; };
// Per texel of format f: per channel |a - b| on the 0..255 scale. 8-bit UNORM / SRGB / UINT formats with 1-4 channels
// (R8, R8G8, R8G8B8A8, B8G8R8A8, A8B8G8R8_PACK32): the byte. A2R10G10B10 / A2B10G10R10 (UNORM): the 10-bit channels scaled by
// 255/1023 (rounded), the 2-bit alpha by 255/3. R16G16B16A16_SFLOAT: |a - b| of the halves as floats, times 255, rounded up.
// Any other format: supported = false (the caller compares bytes exactly). A texel differs when a channel delta > tol.
// 10-bit channels are compared in native units against ceil(tol * 1023 / 255), never after rounding to the 0..255 scale (a 1-LSB
// difference must not vanish at tol 0); max_delta is reported on the 0..255 scale.
VerifyDiff verify_diff(const uint8_t* a, const uint8_t* b, size_t texels, VkFormat f, uint32_t tol);
// tol == 0: exact only. tol > 0: exact, or (!flat && supported && diff_px * 1000 <= px * 5). flat: A's frame is one colour.
bool verify_ok(const VerifyDiff& d, bool flat, uint32_t tol);
```

`verify_compare` runs `memcmp` first and calls `verify_diff` only when the bytes differ and `tol > 0`, so a verify frame outside
hetero costs what it costs today and means what it means today. Extra tests: tol 0 with one texel off -> mismatch; A2R10G10B10 with a
1-LSB delta at tol 0 -> mismatch.

A flat frame (every afr_clear frame, present_static) must match exactly whatever the tolerance: H9's "clears and flat-colour scenes
must still match exactly" becomes a property of the line (`flat=1` requires `exact=1`).

#### 3.9.2 The knob and the line

`WDB_AFR_VERIFY_TOL`: `auto` (default) or an integer 0..255. Parsed into `afr::Options::verify_tol` (`-1` = auto); resolved in
`afr::device_created`: `auto` -> 2 under `caps.hetero`, 0 otherwise. `verify_compare` uses `verify_diff` + `verify_ok`.

`AFR_VERIFY frame=<f> sc=<h> idx=<i> result=<ok|mismatch> bytes=<n> first_diff=<n|->` appends
` tol=<n> px=<n> diff_px=<n> max_delta=<n> flat=<0|1> exact=<0|1>` (always, so the line is uniform; outside hetero `tol=0` and
`ok` means exact as before). `AFR_STATS` appends ` verify_ok_tol=<n>` (frames that passed only by the tolerance).

Tests: B8G8R8A8 frame of 640x360 with 1000 texels off by 2 (tol 2) -> ok, exact 0, max_delta 2; 1153 texels off by 3 -> 1153*1000
> 230400*5 -> mismatch; 1152 -> ok; flat frame with one texel off by 1 -> mismatch; A2R10G10B10 delta of 8 (10-bit) -> 2 on the
255 scale -> ok at tol 2; R32_SFLOAT -> supported false.

#### 3.9.3 Timestamps

Under hetero, `afr_on_create_query_pool` treats `ts_raw` as false (X1): TIMESTAMP pools are not covered, their command buffers run on
both devices, A answers. `AFR_RESULTS_INIT` keeps its format; its `ts=` field reads `both`.

### 3.10 H10: proxies, formats and usages on B; AFR on the pair

1. `afr.cpp: device_created`: `initial_off_reason(has_b, caps.hetero && !md.b_executes(), md.b_usable(), md.b_executes())`. A hetero B
   that executes no longer turns AFR off; `OffReason::Hetero` remains for a hetero B that cannot execute.
2. `make_proxies` under hetero, before the first `CreateImage` on B: `VkPhysicalDeviceImageFormatInfo2{format, 2D, OPTIMAL, usage |
   TRANSFER_SRC, flags (MUTABLE | EXTENDED_USAGE when mutable)}` with `VkImageFormatListCreateInfo` (view formats) chained when mutable,
   asked of B (`bring.itab.GetPhysicalDeviceImageFormatProperties2`). Not `VK_SUCCESS`, or `maxExtent` smaller than the swapchain's, or
   `maxArrayLayers < layers` -> `step = "b_format"`, `r = VK_ERROR_FORMAT_NOT_SUPPORTED`, `why = OffReason::Format` (the existing
   failure path: `AFR_SWAPCHAIN ... proxy=fail step=b_format vk=VK_ERROR_FORMAT_NOT_SUPPORTED ...`, then `AFR_OFF reason=format`).
3. Proxy sharing: `map_sharing` (3.6.5). Proxy memory: B's own type (unchanged), through the budget.
4. The pattern knob already takes `aaab` (1-32 characters).

See section 8, conflict C4: "AFR off for that swapchain" is device-wide in the code.

### 3.11 H11: address replay

```cpp
// The pair may attempt address replay: same driver, and both report bufferDeviceAddressCaptureReplay.
bool replay_allowed(const DeviceIdentity& a, const DeviceIdentity& b, bool a_capture_replay, bool b_capture_replay);
bool same_driver(const DeviceIdentity& a, const DeviceIdentity& b);
// decide_report under hetero, after finalise_iso: when app_bda and the replay probe did not say yes, b_exec = record_only with
// b_exec_reason "chaos_bda_unreplayed". WDB_TEST_B_EXEC=full does NOT override it (B would run A's raw addresses: GPU page faults,
// ring hangs on the iGPU): the report keeps record_only and logs b_exec_forced=ignored. Only a pair with replay_allowed && replay=yes
// may run full.
```

Test kept in `test_chaos.cpp`: (TwoCard, app_bda, hetero, replay Unknown, force Full) -> `record_only` / `chaos_bda_unreplayed`.

`prepare_device_create` requests capture/replay on both only when `pair.replay_allowed`. `replay_applies` needs `md.bda_replay`,
which is then false on a cross-driver pair, so no A address is ever handed to B there. Tests: NVIDIA vs RADV -> `same_driver` false,
`replay_allowed` false; 9070 XT vs iGPU (both RADV, same driverUUID) -> true / true; twin (both lavapipe) -> true; `decide_report`
(TwoCard, app_bda, hetero, replay Unknown) -> `record_only` / `chaos_bda_unreplayed`; (replay Yes) -> `full`; (not app_bda) -> `full`.

### 3.12 H12 and H13: the twin's hetero option, the kit, the runbook

#### 3.12.1 Two-device software ICD (`tests/twin_icd/twin_icd.c`) [moved to stage 1, see C2]

New knobs (prefix `WDBTWIN_`):

| Knob | Effect on twin 1 (device index 1) |
|---|---|
| `WDBTWIN_HETERO=1` | (a) memory types `{0: HOST_VISIBLE\|HOST_COHERENT (decoy, heap 0), 1: lavapipe's type}`: `vkAllocateMemory` translates 0 and 1 to lavapipe's 0; requirement queries (all six forms) report `memoryTypeBits` bit 1 for lavapipe's bit 0, `alignment * 4` and `size` rounded up to it; `vkGetMemoryHostPointerPropertiesEXT` / `vkGetMemoryFdPropertiesKHR` likewise. (b) queue families `{0: TRANSFER count 1, 1: lavapipe's family 0}`: `vkCreateDevice` queue infos, `vkGetDeviceQueue{,2}`, `vkCreateCommandPool`, CONCURRENT lists in `vkCreateBuffer` / `vkCreateImage`, and the barrier family fields of `vkCmdPipelineBarrier{,2}` / `vkCmdWaitEvents{,2}` / `vkCmdSetEvent2` translate 0 and 1 to 0 (special values kept); queue family queries report the two families. (c) limits: `minUniformBufferOffsetAlignment`, `minStorageBufferOffsetAlignment` and `nonCoherentAtomSize` times 4, `maxImageDimension2D` / `maxFramebufferWidth` / `maxFramebufferHeight` halved, `maxPushConstantsSize` 128. (d) `VK_EXT_custom_border_color` removed from its extension list. Different `deviceID` (+1) |
| `WDBTWIN_HETERO_NOIMG=1` | with `WDBTWIN_HETERO=1`: image requirement queries report bits `0x1` (the decoy only), so H4's restriction is empty for every image |

#### 3.12.2 The kit and the runbook (stage 3)

New script `scripts/run_chaos.sh` (no GPU detection: `--machine owner|tester` presets, or `--gpu-a` / `--gpu-b`), sourcing nothing from
the other kits except `kit_afr_steps.sh`'s helpers that are machine-neutral (`kit_tag_line`, `kit_tsum`, `kit_tmax`). Steps (one
timeout each, one verdict each `yes|no|n/a` with the reason, summary.txt, tarball like the other kits):

| Step | Rung | Command (env common: `WDB_ENABLE=1 WDB_TEST_CHAOS=1 WDB_GPU_A WDB_GPU_B DISABLE_MANGOHUD=1`) | yes when |
|---|---|---|---|
| `c_inventory` | - | `vulkaninfo --summary` (layer off), both BDFs' sysfs facts, Mesa / driver versions | always (facts) |
| `c_install` | - | `install.sh` | installed |
| `c1_bringup` | 1 | `WDB_MODE=mirror vkcheck` | exit 0; `MIRROR_TOPOLOGY ... topology=TwoCard ... hetero=1`; a `MIRROR_CHAOS_DEVICE_B created=1` line; no `MIRROR_FALLBACK` |
| `c1_no_b` | 1 | the same without `WDB_GPU_B` | owner: `MIRROR_FALLBACK reason=chaos_no_b`; the tester: n/a (B is on A's ICD: same as c1) |
| `c2_mirror` | 2 | `WDB_MODE=mirror wdb_smoke --scenario compute,render_dynamic,render_renderpass,fences,binary_chain,timeline` | `SMOKE_RESULT fail=0`; per process `MIRROR_STATS b_submits > b_submits_sync_only`; no `MIRROR_B_DEGRADED` except `reason=chaos_shared_queue_wait` in the timeline process |
| `c3_memory` | 3 | `WDB_MODE=mirror WDB_VERIFY=1 wdb_smoke --scenario hostmem,upload_readback`; again with `WDB_TEST_MEM=shadow`; again with `WDB_TEST_MEM=hostptr` | `fail=0`; `verify_mismatch=0`; `MIRROR_MEM_INIT host_rung_ceiling=` dmabuf / shadow / hostptr respectively; no degrade |
| `c4_present` | 4 | `WDB_MODE=mirror vkcube --c 300`; `wdb_smoke --scenario present,present_static --windowed --width 640 --height 360 --frames 120` | exit 0 / `fail=0`; `hetero=1 b_exec=full`; no degrade |
| `c5_afr_both` | 5 | `WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1`, patterns `ab` and `aaab`: `wdb_smoke --scenario afr_clear,afr_draw,afr_inflight --windowed --width 640 --height 360 --frames 120` | `AFR_INIT state=on`; `verify_mismatch=0`; every `flat=1` line `exact=1`; `AFR_STATS handover_fail=0` |
| `c6_afr_owner` | 6 | `WDB_AFR_EXEC=owner`, patterns `ab`, `aaab` at 640x360; then `afr_fullsize` (2560x1440) with `ab` | `AFR_INIT state=on`; handovers > 0, `handover_fail=0`; `AFR_SWAPCHAIN proxy=ok`; `MIRROR_CHAOS_BUDGET peak` < cap |
| `c7_bda` | 7 | `WDB_MODE=mirror wdb_smoke --scenario bda` | owner: n/a with `b_exec_reason=chaos_bda_unreplayed`, scenario pass on A; the tester: `replay=yes`, `b_exec=full`, pass, no degrade |
| `c_kernel` | - | `dmesg` (sudo -n) / `journalctl -k` since the start: `amdgpu`, `NVRM` lines | facts |

`docs/TWOCARD_RUNBOOK.md` gets a section "Chaos exec: a mismatched pair" (what each step proves, the expected values of section 6,
what a `no` means, how to restore the kit's own layer: run the kit's `install.sh` again).

## 4. The property and limit merge table (H3)

### 4.1 Rules

| Rule | Meaning |
|---|---|
| `min` | the smaller (arrays: element-wise) |
| `max` | the larger (arrays: element-wise) |
| `and` | `VkBool32` AND; bit masks AND |
| `range` | two-element `[lo, hi]`: `[max(lo), min(hi)]` |
| `pick:<v1>,<v2>,...` | enum: of the two values, the one listed first (least capable first) |
| `a` | A's value (identity, informational, or a value only A's side gives the application) |
| `hide` | the struct cannot be merged: its providing extensions are hidden under hetero (`kHeteroHiddenExts`) |

Defaults (applied by the generator when `hetero_merge.txt` names no rule for a member), tried in this order: a `VkBool32` whose name
starts with a capability prefix (`shader*`, `max*`, `supports*`, or contains `Support`) -> `and`, any other `VkBool32` needs an explicit
rule (behavioural members such as `degenerateTrianglesRasterized` would otherwise make a false claim about A) or generation fails; a
`*Flags` (mask) type -> `and` (a `*FlagBits` member holds one bit and has no default); a `uint32_t` whose name ends in `Mask` -> `and`;
name begins `max` -> `min`; name begins `min` -> `max`; name contains `Alignment`, `Granularity` or `AtomSize` -> `max`; name ends
`Bits` (integer) -> `min`; a two-element float array whose name ends `Range` -> `range`. Anything else needs an explicit rule.
Unit case: `supportedImageAlignmentMask` 0x1f000 / 0x3f000 -> 0x1f000.

A further rule, `eq`, exists for behavioural `VkBool32` members: A's value when both are equal; when they differ the member is named
in `unmerged=` (`MIRROR_CHAOS_INTERSECT`) and, for a struct provided only by extensions, its extensions go into `kHeteroHiddenExts`.

Alignment-like values are powers of two on both pairs (verified for every alignment of the two vulkaninfo dumps), so the maximum is
also their least common multiple; `merge` asserts it in debug builds and logs `MIRROR_CHAOS_INTERSECT ... nonpow2=<field>` otherwise.

### 4.2 `VkPhysicalDeviceLimits`, field by field (owner's pair; the tester's pair in appendix A.4)

The unit test `limits: RTX 5080 x iGPU` compares the whole struct against the last column.

| # | Field | Rule | RTX 5080 (A) | iGPU (B) | Shown |
|---|---|---|---|---|---|
| 1 | `maxImageDimension1D` | min | 32768 | 16384 | 16384 |
| 2 | `maxImageDimension2D` | min | 32768 | 16384 | 16384 |
| 3 | `maxImageDimension3D` | min | 16384 | 8192 | 8192 |
| 4 | `maxImageDimensionCube` | min | 32768 | 16384 | 16384 |
| 5 | `maxImageArrayLayers` | min | 2048 | 8192 | 2048 |
| 6 | `maxTexelBufferElements` | min | 268435456 | 536870912 | 268435456 |
| 7 | `maxUniformBufferRange` | min | 65536 | 4294967295 | 65536 |
| 8 | `maxStorageBufferRange` | min | 4294967295 | 4294967295 | 4294967295 |
| 9 | `maxPushConstantsSize` | min | 256 | 256 | 256 |
| 10 | `maxMemoryAllocationCount` | min | 4294967295 | 4294967295 | 4294967295 |
| 11 | `maxSamplerAllocationCount` | min | 4000 | 65536 | 4000 |
| 12 | `bufferImageGranularity` | max | 0x00000400 | 0x00000001 | 0x400 |
| 13 | `sparseAddressSpaceSize` | min | 0x10000000000 | 0x800000000000 | 0x10000000000 |
| 14 | `maxBoundDescriptorSets` | min | 32 | 32 | 32 |
| 15 | `maxPerStageDescriptorSamplers` | min | 1048576 | 8388606 | 1048576 |
| 16 | `maxPerStageDescriptorUniformBuffers` | min | 1048576 | 8388606 | 1048576 |
| 17 | `maxPerStageDescriptorStorageBuffers` | min | 1048576 | 8388606 | 1048576 |
| 18 | `maxPerStageDescriptorSampledImages` | min | 1048576 | 8388606 | 1048576 |
| 19 | `maxPerStageDescriptorStorageImages` | min | 1048576 | 8388606 | 1048576 |
| 20 | `maxPerStageDescriptorInputAttachments` | min | 1048576 | 8388606 | 1048576 |
| 21 | `maxPerStageResources` | min | 4294967295 | 8388606 | 8388606 |
| 22 | `maxDescriptorSetSamplers` | min | 1048576 | 8388606 | 1048576 |
| 23 | `maxDescriptorSetUniformBuffers` | min | 1048576 | 8388606 | 1048576 |
| 24 | `maxDescriptorSetUniformBuffersDynamic` | min | 15 | 16 | 15 |
| 25 | `maxDescriptorSetStorageBuffers` | min | 1048576 | 8388606 | 1048576 |
| 26 | `maxDescriptorSetStorageBuffersDynamic` | min | 16 | 8 | 8 |
| 27 | `maxDescriptorSetSampledImages` | min | 1048576 | 8388606 | 1048576 |
| 28 | `maxDescriptorSetStorageImages` | min | 1048576 | 8388606 | 1048576 |
| 29 | `maxDescriptorSetInputAttachments` | min | 1048576 | 8388606 | 1048576 |
| 30 | `maxVertexInputAttributes` | min | 32 | 32 | 32 |
| 31 | `maxVertexInputBindings` | min | 32 | 32 | 32 |
| 32 | `maxVertexInputAttributeOffset` | min | 2047 | 4294967295 | 2047 |
| 33 | `maxVertexInputBindingStride` | min | 2048 | 2048 | 2048 |
| 34 | `maxVertexOutputComponents` | min | 128 | 128 | 128 |
| 35 | `maxTessellationGenerationLevel` | min | 64 | 64 | 64 |
| 36 | `maxTessellationPatchSize` | min | 32 | 32 | 32 |
| 37 | `maxTessellationControlPerVertexInputComponents` | min | 128 | 128 | 128 |
| 38 | `maxTessellationControlPerVertexOutputComponents` | min | 128 | 128 | 128 |
| 39 | `maxTessellationControlPerPatchOutputComponents` | min | 120 | 120 | 120 |
| 40 | `maxTessellationControlTotalOutputComponents` | min | 4216 | 4096 | 4096 |
| 41 | `maxTessellationEvaluationInputComponents` | min | 128 | 128 | 128 |
| 42 | `maxTessellationEvaluationOutputComponents` | min | 128 | 128 | 128 |
| 43 | `maxGeometryShaderInvocations` | min | 32 | 32 | 32 |
| 44 | `maxGeometryInputComponents` | min | 128 | 64 | 64 |
| 45 | `maxGeometryOutputComponents` | min | 128 | 128 | 128 |
| 46 | `maxGeometryOutputVertices` | min | 1024 | 256 | 256 |
| 47 | `maxGeometryTotalOutputComponents` | min | 1024 | 1024 | 1024 |
| 48 | `maxFragmentInputComponents` | min | 128 | 128 | 128 |
| 49 | `maxFragmentOutputAttachments` | min | 8 | 8 | 8 |
| 50 | `maxFragmentDualSrcAttachments` | min | 1 | 1 | 1 |
| 51 | `maxFragmentCombinedOutputResources` | min | 4294967295 | 8388606 | 8388606 |
| 52 | `maxComputeSharedMemorySize` | min | 49152 | 65536 | 49152 |
| 53 | `maxComputeWorkGroupCount` | min | 2147483647,65535,65535 | 4294967295,65535,65535 | 2147483647,65535,65535 |
| 54 | `maxComputeWorkGroupInvocations` | min | 1024 | 1024 | 1024 |
| 55 | `maxComputeWorkGroupSize` | min | 1024,1024,64 | 1024,1024,1024 | 1024,1024,64 |
| 56 | `subPixelPrecisionBits` | min | 8 | 8 | 8 |
| 57 | `subTexelPrecisionBits` | min | 8 | 8 | 8 |
| 58 | `mipmapPrecisionBits` | min | 8 | 8 | 8 |
| 59 | `maxDrawIndexedIndexValue` | min | 4294967295 | 4294967295 | 4294967295 |
| 60 | `maxDrawIndirectCount` | min | 4294967295 | 4294967295 | 4294967295 |
| 61 | `maxSamplerLodBias` | min | 15 | 16 | 15 |
| 62 | `maxSamplerAnisotropy` | min | 16 | 16 | 16 |
| 63 | `maxViewports` | min | 16 | 16 | 16 |
| 64 | `maxViewportDimensions` | min | 32768,32768 | 16384,16384 | 16384,16384 |
| 65 | `viewportBoundsRange` | range | -65536,65536 | -32768,32767 | -32768,32767 |
| 66 | `viewportSubPixelBits` | min | 8 | 8 | 8 |
| 67 | `minMemoryMapAlignment` | min (C3) | 64 | 4096 | 64 |
| 68 | `minTexelBufferOffsetAlignment` | max | 0x00000010 | 0x00000004 | 0x10 |
| 69 | `minUniformBufferOffsetAlignment` | max | 0x00000040 | 0x00000004 | 0x40 |
| 70 | `minStorageBufferOffsetAlignment` | max | 0x00000010 | 0x00000004 | 0x10 |
| 71 | `minTexelOffset` | max | -8 | -32 | -8 |
| 72 | `maxTexelOffset` | min | 7 | 31 | 7 |
| 73 | `minTexelGatherOffset` | max | -32 | -32 | -32 |
| 74 | `maxTexelGatherOffset` | min | 31 | 31 | 31 |
| 75 | `minInterpolationOffset` | max | -0.5 | -2 | -0.5 |
| 76 | `maxInterpolationOffset` | min | 0.4375 | 2 | 0.4375 |
| 77 | `subPixelInterpolationOffsetBits` | min | 4 | 8 | 4 |
| 78 | `maxFramebufferWidth` | min | 32768 | 16384 | 16384 |
| 79 | `maxFramebufferHeight` | min | 32768 | 16384 | 16384 |
| 80 | `maxFramebufferLayers` | min | 2048 | 1024 | 1024 |
| 81 | `framebufferColorSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 82 | `framebufferDepthSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 83 | `framebufferStencilSampleCounts` | and | 1\|2\|4\|8\|16 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 84 | `framebufferNoAttachmentsSampleCounts` | and | 1\|2\|4\|8\|16 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 85 | `maxColorAttachments` | min | 8 | 8 | 8 |
| 86 | `sampledImageColorSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 87 | `sampledImageIntegerSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 88 | `sampledImageDepthSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 89 | `sampledImageStencilSampleCounts` | and | 1\|2\|4\|8\|16 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 90 | `storageImageSampleCounts` | and | 1\|2\|4\|8 | 1\|2\|4\|8 | 1\|2\|4\|8 |
| 91 | `maxSampleMaskWords` | min | 1 | 1 | 1 |
| 92 | `timestampComputeAndGraphics` | and | true | true | true |
| 93 | `timestampPeriod` | a | 1 | 10 | 1 |
| 94 | `maxClipDistances` | min | 8 | 8 | 8 |
| 95 | `maxCullDistances` | min | 8 | 8 | 8 |
| 96 | `maxCombinedClipAndCullDistances` | min | 8 | 8 | 8 |
| 97 | `discreteQueuePriorities` | min | 2 | 2 | 2 |
| 98 | `pointSizeRange` | range | 1,2047.94 | 0,8191.88 | 1,2047.94 |
| 99 | `lineWidthRange` | range | 1,64 | 0,8 | 1,8 |
| 100 | `pointSizeGranularity` | max | 0.0625 | 0.125 | 0.125 |
| 101 | `lineWidthGranularity` | max | 0.0625 | 0.125 | 0.125 |
| 102 | `strictLines` | and | true | false | false |
| 103 | `standardSampleLocations` | and | true | true | true |
| 104 | `optimalBufferCopyOffsetAlignment` | max | 0x00000001 | 0x00000001 | 0x1 |
| 105 | `optimalBufferCopyRowPitchAlignment` | max | 0x00000001 | 0x00000001 | 0x1 |
| 106 | `nonCoherentAtomSize` | max | 0x00000040 | 0x00000040 | 0x40 |

Notes on the table. `timestampPeriod` (93) is `a`: periods cannot be merged (B's 10 ns against A's 1 ns), A's is shown and B's
timestamps never reach the application (mirror: queries are answered by A; AFR: 3.9.3). `minMemoryMapAlignment` (67) is `min`, not
the brief's `max`: it is a guarantee about the pointers `vkMapMemory` returns, which come from A (or from a page-aligned shadow), so
the larger value would promise the application an alignment A does not give (section 8, C3). `bufferImageGranularity` (12) is
alignment-like (`max`). The sample-count masks are `and` (here `1|2|4|8`: the 5080's 16-sample stencil and no-attachment counts go).

### 4.3 The other members of `VkPhysicalDeviceProperties`

| Member | Rule | Owner's pair |
|---|---|---|
| `apiVersion` | `min` | 1.4.351 (A) vs 1.4.354 (B) -> 1.4.351 |
| `driverVersion`, `vendorID`, `deviceID`, `deviceType`, `deviceName`, `pipelineCacheUUID` | `a` | A's |
| `limits` | 4.2 | |
| `sparseProperties.*` (5 `VkBool32`) | `and` | sparse stays refused (since ruling 61: shown only when the pair's sparse capabilities are equal, so `and` changes nothing then) |

### 4.4 Property structs (`VkPhysicalDeviceProperties2` chain)

The generator (`codegen/hetero.py`, called from `gen.py`) emits `src/generated/hetero_props.{h,cpp}`: for every property struct that
extends `VkPhysicalDeviceProperties2` and is allowed in mirror mode (44 with vk.xml 1.4.365), and for `VkPhysicalDeviceLimits`, a
table `{sType, sizeof, members: {name, offset, kind, count, rule}}` (kinds: `u32`, `i32`, `u64`, `f32`, `bool`, `flags32`,
`flags64`, `enum`, `bytes` (UUIDs, strings), `extent2d`, `u32[n]`, `f32[n]`), plus `kHeteroHiddenExts` and
`merge_property_struct(VkStructureType, void* a, const void* b)` / `merge_limits(VkPhysicalDeviceLimits*, const
VkPhysicalDeviceLimits&)`. Rules come from `codegen/hetero_merge.txt` (`<Struct>.<member-glob> <rule>`, `#` comments; a pattern
matching nothing fails generation) and the defaults of 4.1. Generation fails when a member of a struct provided by a core version (no
extension provider) has no rule; a struct provided only by extensions that has a member without a rule, or a member ruled `hide`, puts
all its providing extensions into `kHeteroHiddenExts`.

Explicit rules (`hetero_merge.txt`, complete for the 44 structs of 1.4.365; every member not listed takes its default):

| Struct.member | Rule | Why |
|---|---|---|
| `VkPhysicalDeviceIDProperties.*`, `VkPhysicalDeviceVulkan11Properties.{deviceUUID,driverUUID,deviceLUID,deviceNodeMask,deviceLUIDValid}` | `a` | identity of the device the application talks to |
| `VkPhysicalDeviceDriverProperties.*`, `VkPhysicalDeviceVulkan12Properties.{driverID,driverName,driverInfo,conformanceVersion}` | `a` | identity (risk R7: application workarounds keyed on A's driver) |
| `*.subgroupSize` (`VkPhysicalDeviceSubgroupProperties`, `Vulkan11Properties`) | `a` | 3.3.5 |
| `*.subgroupSupportedStages`, `*.subgroupSupportedOperations`, `*.supportedStages`, `*.supportedOperations`, `*.quadOperationsInAllStages`, `*.subgroupQuadOperationsInAllStages` | default (`and`) | |
| `*.pointClippingBehavior` | `a` | neither value is a subset of the other; A's shown, `unmerged=` names it when they differ |
| `*.denormBehaviorIndependence`, `*.roundingModeIndependence` | `pick:NONE,32_BIT_ONLY,ALL` | least capable first |
| `*.defaultRobustness{StorageBuffers,UniformBuffers,VertexInputs}` | `pick:DISABLED,DEVICE_DEFAULT,ROBUST_BUFFER_ACCESS,ROBUST_BUFFER_ACCESS_2` | weakest guarantee first |
| `*.defaultRobustnessImages` | `pick:DISABLED,DEVICE_DEFAULT,ROBUST_IMAGE_ACCESS,ROBUST_IMAGE_ACCESS_2` | |
| `*.lineSubPixelPrecisionBits`, `VkPhysicalDeviceSampleLocationsPropertiesEXT.sampleLocationSubPixelBits` | `min` | precision guarantee |
| `VkPhysicalDeviceSampleLocationsPropertiesEXT.sampleLocationCoordinateRange` | `range` | (the extension is hidden anyway, I11) |
| `VkPhysicalDeviceConservativeRasterizationPropertiesEXT.primitiveOverestimationSize` | `max` | the larger overestimation covers both |
| `VkPhysicalDeviceVulkan14Properties.{copySrcLayoutCount,pCopySrcLayouts,copyDstLayoutCount,pCopyDstLayouts,optimalTilingLayoutUUID,identicalMemoryTypeRequirements}` | `a`, except `identicalMemoryTypeRequirements` `and` | host image copy is hidden in mirror mode; the layout arrays are A's |
| `VkPhysicalDeviceLayeredApiPropertiesListKHR.*` | `a` | describes A's driver stack |
| `VkPhysicalDeviceShaderCorePropertiesAMD.*`, `VkPhysicalDeviceShaderCoreProperties2AMD.*` | `hide` | per-GPU hardware description: `VK_AMD_shader_core_properties{,2}` hidden under hetero |
| `VkPhysicalDeviceFragmentShadingRatePropertiesKHR.maxFragmentShadingRateRasterizationSamples` | `min` | one `VkSampleCountFlagBits` bit: the smaller count |
| `VkPhysicalDeviceFragmentShadingRatePropertiesKHR.*` (the rest) | defaults (complete) | the extension is hidden anyway (I11) |
| `VkPhysicalDeviceMeshShaderPropertiesEXT.prefers*` (`VkBool32` hints) | `and` | hints, not capabilities: explicit |
| `VkPhysicalDeviceImageAlignmentControlPropertiesMESA.supportedImageAlignmentMask` | `and` | a mask: the maximum would show alignments only one device supports (both RADV on the tester's pair, the extension visible) |
| `VkPhysicalDeviceConservativeRasterizationPropertiesEXT.{degenerateTrianglesRasterized,degenerateLinesRasterized}` | `eq` | behaviour; differing -> `VK_EXT_conservative_rasterization` hidden |
| `*.{earlyFragmentMultisampleCoverageAfterSampleCounting,earlyFragmentSampleMaskTestBeforeSampleCounting,nonStrictWideLinesUseParallelogram,nonStrictSinglePixelWideLinesUseParallelogram,polygonModePointSize,depthStencilSwizzleOneSupport}` (maintenance5 / Vulkan14) | `eq` | behaviour; core 1.4: differing -> `unmerged=` and `MIRROR_CHAOS_INTERSECT` |

Result for the owner's pair (unit test `properties: RTX 5080 x iGPU`, values in appendix A.3): `maxMemoryAllocationSize` and
`maxBufferSize` `0xfffffffc` (B's 4 GiB), `maxPerSetDescriptors` 22369621, `minSubgroupSize` 32, `maxSubgroupSize` 32,
`requiredSubgroupSizeStages` FRAGMENT|COMPUTE|TASK|MESH, `maxComputeWorkgroupSubgroups` 32, `denormBehaviorIndependence` and
`roundingModeIndependence` `32_BIT_ONLY`, `maxMultiviewViewCount` 8, `framebufferIntegerColorSampleCounts` 1, `storage/uniformTexelBufferOffsetAlignmentBytes`
0x10, `maxInlineUniformBlockSize` 256, `lineSubPixelPrecisionBits` 4, `pointClippingBehavior` A's `USER_CLIP_PLANES_ONLY` (named in
`unmerged=`), `subgroupSize` 32.

### 4.5 The rule for unknown structs

1. A struct in the application's `VkPhysicalDeviceProperties2` chain with no generated table: A's values, `MIRROR_CHAOS_UNMERGED`
   (WARN, once per sType per process). By construction it belongs to an extension the application cannot see.
2. A new property struct after a vk.xml bump: provided by a core version and lacking a rule -> generation fails (the bump must add
   rules); provided by extensions only and lacking a rule -> its extensions are hidden under hetero until a rule is written.
3. The same holds for output structs of `vkGetPhysicalDeviceImageFormatProperties2` / `FormatProperties2` (3.3.4).

## 5. The order of work: three stages

Every stage ends with every existing loop green and one more rung proven on the owner's machine. The loops: `ctest` (unit + mirror
tests), `codegen/gen.py --check`, `scripts/test-mirror-lavapipe.sh` (steps 1-5, and `--twin` step 6), `scripts/test-afr-lavapipe.sh`
(and its twin mode), `scripts/test-degrade-lavapipe.sh`, `scripts/test-hud-lavapipe.sh`, `scripts/test-isolate-lavapipe.sh`,
`scripts/test-sanitize-lavapipe.sh`, `scripts/test-dxvk-lavapipe.sh`, `scripts/test-vkd3d-lavapipe.sh`, `scripts/build-arm64-test.sh`,
`scripts/test-kit-*.sh`. The Mac's disk is nearly full: build directories are deleted after each stage; the native loop on the 5080
machine (`~/wdb-test/chaos`, under `flock ~/wdb-test/.gpu.lock`) is preferred for unit tests and the real runs.

### 5.1 Stage 1: selection, intersection, queue map, memory-type map, B device; rungs (1) and (2)

Stage 1 contains the memory-type map and the merged requirements, which the brief puts in stage 2 (section 8, C1: rung (2) cannot
execute on B without them) and the twin's hetero option, which the brief's task puts in stage 3 (C2).

Work items, in order:

1. `hetero.h` pure functions of 3.2-3.6, 3.8 (reasons, `budget_admit`), 3.11; `test_hetero.cpp` with appendix A fixtures
   (`tests/unit/fixtures/hetero/`: `rtx5080.h`, `igpu_owner.h`, `rx9070xt.h`, `igpu_tester.h`, `ext-rtx5080.txt`, `ext-igpu.txt`,
   `ext-rx9070xt-tester.txt`, `ext-igpu-tester.txt`). Register the file in `CMakeLists.txt` (`wdb_mirror_tests`).
2. `icd_manifest.{h,cpp}` and the `bring_up_icd` change (3.2), `select_b_cross`.
3. Codegen: `hetero.py`, `hetero_merge.txt`, `hetero_props.{h,cpp}`; `mirror.py` directives `b_family`, `b_family_barrier`,
   `b_family_hw`, `b_memtype_hw`, `b_extra`, the completeness check, the `hetero_b_failed` hook in creates and actions, `wd_uc.md` /
   `cb_family`; `mirror_overrides.txt` lines of 3.6.4. `gen.py --check` clean.
4. `chaos.cpp` (`chaos_after_bring_up` semantics; collect both sides always under chaos), `instance.cpp` (pair build, gate, the new
   `hw_` queries, extension / feature / property / format intersection), `hetero.cpp`.
5. `device.cpp` (`prepare_device_create`: II1, II3, II4, II5, II9; `on_device_created`: `HeteroDev`, slots, `MirrorDevice::hetero`;
   `register_queue`), `cmdbuf.cpp` (`CmdPoolExt::family_a`, `CbState::family_a`, `on_create_command_pool`), `memory.cpp` (IV1, IV2,
   IV5, IV8-IV14, IV16-IV19: memory-type map, merged requirements, dedicated sizes, export / import infos, the B budget **enforced**
   at the stage 1 sites of 3.8.3 with `MIRROR_CHAOS_BUDGET` and the `MIRROR_STATS` fields), `sync.cpp` (III3, III4, VII1, VII2,
   `b_known`), `state.h/.cpp` (fields, `create_wrapped`, `b_failed` prefix, `hetero_b_failed`), the hand-written sites of 3.8.1 item 7
   (VII5-VII9) after a grep of every `worse(` / `return rb`, `vkGetDescriptorSetLayoutSupport` (I17), `topology.{h,cpp}` (V1, V2, V5,
   H11; hostptr / dmabuf probes stay skipped in stage 1 with the **new** note text `skipped: hetero B (stage 1)`, documented in
   `MIRROR_LOG_FORMAT.md`, host rung shadow). `config.cpp` / `README.md`: `WDB_TEST_CHAOS_B_MAX_MB`.
6. `afr.cpp`: nothing yet (AFR stays off for a hetero B: `initial_off_reason` unchanged in stage 1).
7. Twin hetero option (3.12.1); `test-mirror-lavapipe.sh --twin` gains T.8 and T.9 (5.1.2).
8. Docs: `DESIGN.md` "Chaos mode" (C2-C10 replaced by a pointer to this document; the safety table updated; invariant 7's hetero
   exception), `MIRROR_LOG_FORMAT.md` (every new line and appended field of 5.5), `README.md` and `config.cpp` knob rows (5.6),
   this document's status line.

#### 5.1.1 Unit tests added in stage 1

All `test_hetero.cpp` cases of 3.2, 3.3.1, 3.3.2, 3.3.4, 3.3.5, 3.4, 3.5, 3.6.1-3.6.5, 3.6.7, 3.8.1, 3.11; `test_hetero_props.cpp`:
`limits: RTX 5080 x iGPU` (all 106 rows of 4.2), `limits: RX 9070 XT x iGPU` (appendix A.4), `properties: RTX 5080 x iGPU` (4.4),
`unknown sType left at A`; `test_chaos.cpp`: the changed hetero case of 3.1, and the existing case "decide_report forces record_only
for a hetero B" (`test_chaos.cpp:153`, which expects `chaos_unmapped` and `replay.ran` false) rewritten into the 3.11 cases (hetero
without `app_bda` -> full; `app_bda` with replay not yes -> record_only / `chaos_bda_unreplayed`; forced full ignored), plus
`probe_topology` under hetero skipping va with `skipped: two cards` and running replay only when `replay_allowed`;
`test_topology.cpp:209` updated to the new stage 1 text `skipped: hetero B (stage 1)`; `test_mirror_unwrap.cpp`: a generated create, a
generated action, a batch create with B's `VK_PIPELINE_COMPILE_REQUIRED` and `vkCmdPipelineBarrier2` with a hetero `HeteroDev` (B fails ->
A-only wrapper; barrier families rewritten per 3.6.4); the pure cases of 3.4.1 (`merge_dedicated`), IV16 (footprint of an image with a
0x10000 and b 0x11000 at offset 0 covers `[0, 0x11000)`), I17 (`merge_layout_support`), 3.6.7 (`submit_waits_unsafe`), 3.8.3
(`budget_admit`), 4.1 (mask rule).

#### 5.1.2 CI cases on the twin (`scripts/test-mirror-lavapipe.sh --twin`)

| Case | Env | Assertions |
|---|---|---|
| T.8 | `WDBTWIN_HETERO=1 WDB_MODE=mirror WDB_TEST_CHAOS=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:02:00.0`, `wdb_smoke all` | every scenario passes; `MIRROR_CHAOS ... policy=exec b_icd=same`; `MIRROR_CHAOS_MAP memtype a=0 ... b=1 ... how=equal`; `MIRROR_CHAOS_MAP queue a_family=0 ... b_family=1`; `MIRROR_TOPOLOGY topology=TwoCard ... hetero=1 pair_driver=same` with `b_exec=full` in every process except `bda`'s, where it is `full` when the replay probe said yes and `record_only` with `b_exec_reason=chaos_bda_unreplayed` otherwise (both accepted; the line says which); no `MIRROR_B_DEGRADED` (lavapipe has one queue: no shared slot); `MIRROR_STATS b_submits > b_submits_sync_only`; the application's extension list (vkcheck under the layer) lacks `VK_EXT_custom_border_color`; `minUniformBufferOffsetAlignment` shown = 4 x lavapipe's |
| T.9 | T.8 plus `WDBTWIN_HETERO_NOIMG=1`, `wdb_smoke --scenario compute,render_dynamic` | both pass; exactly one `MIRROR_B_DEGRADED reason=chaos_reqs_unmapped` per process that creates an image; `b_calls_after_degrade=0` |
| T.9b | T.8 plus a twin knob making B's `vkAllocateDescriptorSets` fail (`WDBTWIN_FAIL_DESCSETS=1`) | `SMOKE_RESULT ... fail=0`; one `MIRROR_B_DEGRADED reason=chaos_b_error what=vkAllocateDescriptorSets` |
| T.10 | T.8 with `WDB_TEST_CHAOS_B_MAX_MB=1`, `wdb_smoke --scenario compute,hostmem` | one `MIRROR_B_DEGRADED reason=chaos_b_budget` per process, both pass (moved from stage 2) |
| T.12 | T.8 with `WDBTWIN_LOSE_AFTER=20`, `wdb_smoke --scenario compute,fences,timeline` | every scenario passes; one `MIRROR_B_DEGRADED reason=chaos_b_error`; `b_calls_after_degrade=0` |
| T.13 | T.8 with `WDBTWIN_HANG_AFTER=20` | one `chaos_b_lag_timeout` degrade, then `MIRROR_B_ABANDONED` at destroy; process exit 0 within the bench timeout |
| T.14 | T.8 with `WDB_TEST_B_ABANDON=now` and with `=hold` (also under `WDB_MODE=afr`, sanitize-bench style) | pass; exit 0 |
| T.1-T.7 | unchanged | unchanged (H13) |

#### 5.1.3 Real machine (owner): rungs (1) and (2)

Commands in 6.2; expected log in 6.3. Rung (1) is vkcheck; rung (2) is `c2_mirror`'s wdb_smoke list, plus one run with
`WDB_TEST_B_ABANDON=now` and one with `WDB_B_FAIL=lost` (expect `MIRROR_CHAOS_FAIL_POLICY requested=lost used=degrade`). The verdict also
checks that the kernel log has no `NVRM` Xid lines. `run_stage1.sh`'s chaos step now executes B: its verdict gains
`MIRROR_CHAOS_BUDGET peak` below the cap.

### 5.2 Stage 2: host memory, the B budget, LINEAR layouts, present; rungs (3) and (4)

Work items:

0. Pre-step: a standalone 64 KiB and 16 MiB CPU-map check of an NVIDIA-exported dma-buf imported by RADV, outside the layer (3.7
   item 6). Until it passes, `probe_dmabuf` stays skipped on a cross-driver pair.
1. `topology.cpp`: lift the hetero skip of `probe_hostptr`, and of `probe_dmabuf` on a same-driver pair only (H7, 3.7 item 6).
2. `memory.cpp`: IV3, IV4 (import types), IV15 (`linear_layouts_equal` at bind), the budget at the import sites (`alloc_dmabuf`,
   `alloc_hostptr`) and the probes' B side.
3. (moved to stage 1: `WDB_TEST_CHAOS_B_MAX_MB`.)
4. Tests: `linear_layouts_equal` cases; T.11: T.8 with `WDB_VERIFY=1 WDB_TEST_MEM=hostptr`
   `--scenario hostmem,upload_readback` -> `verify_mismatch=0`, `host_rung_ceiling=hostptr`.
5. Real machine: rungs (3) and (4) (6.4).

### 5.3 Stage 3: AFR on the pair; rungs (5) to (7); kit and runbook

Work items:

1. `afr.cpp` (3.10 item 1; `verify_tol`), `afr_present.cpp` / `afr_present_thread.cpp` (III11-III13, IX1, the budget at
   `make_staging` / `make_proxies`), `xfer_select.cpp` (III10, `Bench::family_d`), `afr_results.cpp` (X1), `afr_present_logic.h`
   (`verify_diff`, `verify_ok`), `AFR_VERIFY` / `AFR_STATS` fields (AFR.md).
2. `config.cpp` / `README.md`: `WDB_AFR_VERIFY_TOL`.
3. Tests: `verify_diff` cases (3.9.1); `test_afr_logic.cpp`: `initial_off_reason` unchanged; twin `test-afr-lavapipe.sh` hetero case
   (`WDBTWIN_HETERO=1`, exec=both verify=1 pattern `ab`, `afr_clear,afr_draw`): `AFR_INIT state=on`, `verify_mismatch=0`, `tol=2`
   on every `AFR_VERIFY` line and `exact=1` (lavapipe renders identically on both).
4. `scripts/run_chaos.sh` (3.12.2) and `scripts/test-kit-chaos.sh` (the kit's judging functions against canned logs, as the other
   `test-kit-*.sh` do); `TWOCARD_RUNBOOK.md` section.
5. Real machine: rungs (5), (6) on the owner's machine; rung (7) is `n/a` there and is run on the tester's machine with the kit
   (`./run_chaos.sh --machine tester`).

### 5.4 Files touched (for the parallel branches)

Other branches change device selection (`icd.cpp`), `hide.cpp` and the topology probe. This work touches:

| File | Change | Size |
|---|---|---|
| `src/layer/mirror/icd.cpp` | `bring_up_icd` only: manifest candidates after the loaded ones (under chaos with `WDB_GPU_B`), `select_b_cross` instead of `select_b_chaos`, the `b_icd_other` / `b_icd_path` fields, hetero forced for a B on another ICD | about 40 lines |
| `src/layer/mirror/icd.h` | two `IcdBringup` fields | 2 lines |
| `src/layer/mirror/topology.{h,cpp}` | `ProbeInput` fields; `host_probe_skip` loses the hetero clause; `probe_topology`'s hetero branch (replay by `replay_allowed` with the mapped type, va skipped); `decide_report`'s hetero block (H11 instead of `chaos_unmapped`); `MIRROR_TOPOLOGY` two appended fields | about 50 lines |
| `src/layer/hide.cpp`, `src/layer/mirror/policy.cpp` | **none** (the intersection lives in instance.cpp / hetero.cpp) | - |
| everything else | sections 5.1-5.3 | |

### 5.5 Log lines (all new lines and appended fields; documented in `MIRROR_LOG_FORMAT.md` "Chaos mode" and `AFR.md`)

| Line | Level, frequency | Format |
|---|---|---|
| `MIRROR_CHAOS` | INFO, per bring-up | existing; `policy=` gains `exec`; appended ` b_icd=<same\|other>` |
| `MIRROR_ICD_DIAG manifest` | INFO, per manifest library opened | `MIRROR_ICD_DIAG manifest path=<json> library=<so> loaded=<0\|1> devices=<n>` |
| `MIRROR_CHAOS_MAP memtype` | INFO, once per process, per A type | `MIRROR_CHAOS_MAP memtype a=<i> a_flags=<f>/h<n> b=<j\|none> b_flags=<f>/h<n>\|- how=<equal\|class\|none> class=<device\|upload\|readback\|refused>` |
| `MIRROR_CHAOS_MAP queue` | INFO, once per process, per A family | `MIRROR_CHAOS_MAP queue a_family=<i> a_flags=<G\|C\|T\|SB\|VD\|VE\|OF> a_count=<n> b_family=<j\|none> b_flags=<..>\|- b_count=<n>\|-` |
| `MIRROR_CHAOS_MAP queue_slot` | INFO, per created A queue | `MIRROR_CHAOS_MAP queue_slot a=<f>:<i> b=<f>:<i>\|none shared=<0\|1>` |
| `MIRROR_CHAOS_INTERSECT` | INFO, per instance | `MIRROR_CHAOS_INTERSECT api=<x.y.z> exts_a=<n> exts_b=<n> exts_shown=<n> hidden_b_missing=<n> hidden_unmergeable=<n> limits_changed=<n> unmerged=<struct.member,...\|-> nonpow2=<field,...\|->` |
| `MIRROR_CHAOS_UNMERGED` | WARN, once per sType per process | `MIRROR_CHAOS_UNMERGED stype=<name> in=<command>` |
| `MIRROR_CHAOS_CHAIN_DROPPED` | WARN, once per sType per process | `MIRROR_CHAOS_CHAIN_DROPPED stype=<name> reason=not_on_b` |
| `MIRROR_CHAOS_DEVICE_B` | INFO, per device | `MIRROR_CHAOS_DEVICE_B created=<0\|1> queues=<family:count,...> exts=<n> subgroup_force=<0\|1> replay=<0\|1> vk=<VkResult>` |
| `MIRROR_CHAOS_REQS` | INFO first 8 differing per process, then DEBUG | 3.4 |
| `MIRROR_CHAOS_LINEAR` | INFO first 8 per process, then DEBUG | 3.5.1 (stage 2): `MIRROR_CHAOS_LINEAR image=0x<wrapper> format=<n> aspect=0x<x> mip=<n> layer=<n> a_offset=<n> b_offset=<n> a_row=<n> b_row=<n> a_array=<n> b_array=<n> a_depth=<n> b_depth=<n>` |
| `MIRROR_CHAOS_FAIL_POLICY` | WARN, once per process | `MIRROR_CHAOS_FAIL_POLICY requested=lost used=degrade` |
| `MIRROR_CHAOS_BUDGET` | INFO, at destroy and at a budget degrade | 3.8.3 |
| `MIRROR_EXT_DROPPED` | WARN | existing; new `reason=chaos_not_on_b` |
| `MIRROR_B_DEGRADED` | ERROR | existing; reasons of 3.8.1 |
| `MIRROR_FALLBACK` | ERROR | existing; new `reason=chaos_unmappable` with `detail=`; `chaos_report_only` retired |
| `MIRROR_TOPOLOGY` | INFO | existing; appended ` pair_driver=<same\|cross\|-> b_icd=<same\|other\|->` (`-` without hetero); `b_exec_reason=chaos_bda_unreplayed` |
| `MIRROR_STATS` | INFO | appended under hetero only: ` chaos_b_bytes=<n> chaos_b_peak=<n> chaos_reqs_differ=<n> chaos_sg_forced=<n> chaos_sg_unforced=<n> chaos_family_rewrites=<n>` |
| `AFR_VERIFY` | INFO / ERROR | appended ` tol=<n> px=<n> diff_px=<n> max_delta=<n> flat=<0\|1> exact=<0\|1>` |
| `AFR_STATS` | INFO | appended ` verify_ok_tol=<n>` |
| `AFR_SWAPCHAIN` | WARN | existing; new `step=b_format`, `step=b_budget` (proxy memory) and `step=xfer:b_budget` (a transport slot; stage 3, S12) |

The `MIRROR_CHAOS_MAP` lines join the log-cap exemption of the `CHAOS_DIFF` block (bounded, once per process).

### 5.6 Knob rows (`src/common/config.cpp` known-knob table and `README.md`)

| Knob | Default | Row text |
|---|---|---|
| `WDB_TEST_CHAOS` | `0` | testing: 1 makes a physical device that is not identical to A device B (`WDB_GPU_B`, possibly on another driver; else the only other device on A's ICD) and B executes: the application sees what both support (extensions, features, limits, formats), memory types and queue families are mapped, and any B failure degrades B (`MIRROR_CHAOS*` lines, `docs/CHAOS_EXEC.md`). Needs a discrete A or an explicit `WDB_GPU_A`; not with `WDB_TEST_SAME_DEVICE` (boolean) |
| `WDB_GPU_B` | unset | PCI address of GPU B (under `WDB_TEST_CHAOS=1` it may be on another driver: every ICD is searched) |
| `WDB_TEST_CHAOS_B_MAX_MB` | `256` | testing, chaos only: the most the layer allocates on device B, in MiB (1..65536); past it B degrades (`reason=chaos_b_budget`) before the driver is asked |
| `WDB_AFR_VERIFY_TOL` | `auto` | afr: per-channel tolerance (0..255) of `WDB_AFR_VERIFY`; `auto` = 2 for a chaos pair, 0 otherwise; a frame passes with at most 0.5 % of its pixels outside it, a one-colour frame only when exact |

## 6. Proving each stage on the real machine

### 6.1 The machine and the common environment

Owner's machine: `ssh owner@owner-pc` (fish login shell: always `bash -s <<'EOF'`), no sudo. A = `0000:01:00.0` (RTX 5080,
NVIDIA 615.78.08), B = `0000:79:00.0` (iGPU, RADV, Mesa 26.2.5). The iGPU is `boot_vga=1`: **every** run sets `WDB_GPU_A`. The
desktop exports `MANGOHUD=1`: every run sets `DISABLE_MANGOHUD=1`. Native toolchain present (cmake 4.4, ninja, g++ 16.2). Runs take
`flock ~/wdb-test/.gpu.lock` (other lanes use the same machine). The wave-2 kit's layer is installed; installing this one replaces it
(restore: the kit's `install.sh`).

Upload and build (from the Mac; `$S` is the scratchpad, `$W` the worktree):

```sh
git -C $W archive --format=tar.gz --prefix=chaos/ HEAD wdb > $S/chaos-src.tgz
scp $S/chaos-src.tgz owner@owner-pc:wdb-test/
ssh owner@owner-pc bash -s <<'EOF'
set -eu
cd ~/wdb-test && rm -rf chaos && tar -xzf chaos-src.tgz && rm chaos-src.tgz
cmake -S chaos/wdb -B chaos/build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DWDB_BUILD_TESTS=ON > chaos/cmake.log
ninja -C chaos/build > chaos/build.log
ctest --test-dir chaos/build --output-on-failure > chaos/ctest.log; tail -3 chaos/ctest.log
python3 chaos/wdb/codegen/gen.py --check --out chaos/wdb/src/generated
mkdir -p chaos/pkg/lib && cp chaos/build/libVkLayer_wdb_afr.so chaos/pkg/lib/
cp chaos/wdb/layer/VkLayer_wdb_afr.json.in chaos/wdb/scripts/install.sh chaos/pkg/ && sh chaos/pkg/install.sh
cat > chaos/env.sh <<'EOT'
export DISABLE_MANGOHUD=1 XDG_RUNTIME_DIR=/run/user/1000 DISPLAY=:0 WAYLAND_DISPLAY=wayland-1
export XAUTHORITY=$(ls -t /run/user/1000/xauth_* | head -1)
export WDB_ENABLE=1 WDB_TEST_CHAOS=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:79:00.0
export BIN=$HOME/wdb-test/chaos/build
EOT
EOF
```

Each run below is `ssh owner@owner-pc bash -s <<'EOF'` with `. ~/wdb-test/chaos/env.sh; L=~/wdb-test/chaos/logs/<name>; mkdir -p $L;
export WDB_LOG_DIR=$L; flock ~/wdb-test/.gpu.lock <command>`, then `grep -h '<TAG> ' $L/layer-*.log`. Logs come back with `scp -r`.

### 6.2 Stage 1: rungs (1) and (2)

```sh
# rung 1
WDB_MODE=mirror timeout -k 5 120 $BIN/tools/vkcheck/vkcheck > $L/vkcheck.out 2>&1; echo rc=$?
# the C0 rule still holds without WDB_GPU_B (NVIDIA's ICD has no other device)
env -u WDB_GPU_B WDB_MODE=mirror timeout -k 5 120 $BIN/tools/vkcheck/vkcheck > $L/vkcheck-no-b.out 2>&1
# rung 2
WDB_MODE=mirror $BIN/tools/wdb_smoke/wdb_smoke --scenario compute,render_dynamic,render_renderpass,fences,binary_chain,timeline \
  --out $L --timeout 120 --global-timeout 600 > $L/smoke.out 2>&1; echo rc=$?
WDB_MODE=mirror WDB_VERIFY=1 $BIN/tools/wdb_smoke/wdb_smoke --scenario compute --out $L/verify --timeout 120 > $L/smoke-verify.out 2>&1
```

### 6.3 What the layer log must show (stage 1)

Rung (1), `vkcheck` exit 0 (it prints "pci bus info unavailable": the mirror hides `VK_EXT_pci_bus_info`, expected), one process log:

```
MIRROR_ICD path=<RADV's ICD library> iface=<n> selected=<b icd>:<b device> b_bdf=0000:79:00.0 match=deviceID(0x2c02!=0x13c0),vendorID(0x10de!=0x1002),driverVersion(...),driverUUID,memory(types=5/11,heaps=2/2),limit:...
MIRROR_CHAOS a=NVIDIA_GeForce_RTX_5080,0000:01:00.0,0x2c02,discrete b=AMD_Ryzen_7_9800X3D_8-Core_Processor_(RADV_RAPHAEL_MENDOCINO),0000:79:00.0,0x13c0,integrated diff=... policy=exec b_icd=other
MIRROR_CHAOS_MAP memtype a=0 a_flags=-/h1 b=none b_flags=- how=none class=device
MIRROR_CHAOS_MAP memtype a=1 a_flags=DL/h0 b=0 b_flags=DL/h1 how=equal class=device
MIRROR_CHAOS_MAP memtype a=2 a_flags=HV|HC/h1 b=2 b_flags=HV|HC/h0 how=equal class=upload
MIRROR_CHAOS_MAP memtype a=3 a_flags=HV|HC|HCH/h1 b=5 b_flags=HV|HC|HCH/h0 how=equal class=readback
MIRROR_CHAOS_MAP memtype a=4 a_flags=DL|HV|HC/h0 b=3 b_flags=DL|HV|HC/h1 how=equal class=upload
MIRROR_CHAOS_MAP queue a_family=0 a_flags=G|C|T|SB a_count=16 b_family=0 b_flags=G|C|T|SB b_count=1
MIRROR_CHAOS_MAP queue a_family=1..5 ... b_family=0 ...
MIRROR_CHAOS_INTERSECT api=1.4.351 ... hidden_b_missing=3 ... unmerged=VkPhysicalDeviceVulkan11Properties.pointClippingBehavior ...
MIRROR_DEVICE_CREATE ... (unchanged format)
MIRROR_CHAOS_DEVICE_B created=1 queues=0:1 exts=<n> subgroup_force=1 replay=0 vk=VK_SUCCESS
MIRROR_TOPOLOGY topology=TwoCard same_physical=0 ... vm_isolated=yes vm_basis=two_devices ... replay=skipped/VK_SUCCESS va_overlap=skipped/VK_SUCCESS ... b_exec=full ... host_rung=shadow hostptr=skipped/VK_SUCCESS dmabuf=skipped/VK_SUCCESS ... hetero=1 pair_driver=cross b_icd=other
MIRROR_CHAOS_MAP queue_slot a=0:0 b=0:0 shared=0
```

and no `MIRROR_FALLBACK`, no `MIRROR_B_DEGRADED`, no `MIRROR_ASSERT`, no `MIRROR_B_CALL_AFTER_DEGRADE`. No `NVRM: ... VA Space alloc
failed` in the kernel log from these runs (the replay probe does not run on a cross-driver pair). Without `WDB_GPU_B`:
`MIRROR_FALLBACK action=pass_through reason=chaos_no_b`, vkcheck exit 0.

Rung (2): `SMOKE_RESULT pass=6 fail=0`; per scenario process `MIRROR_STATS ... b_submits=<n> b_submits_sync_only=<m>` with `n > m`;
`MIRROR_CHAOS_MAP queue_slot a=0:0 b=0:0 shared=1`, `a=0:1 b=0:0 shared=1`, `a=2:0 b=0:0 shared=1`; in the `timeline` process exactly
one `MIRROR_B_DEGRADED reason=chaos_shared_queue_wait what=vkQueueSubmit object=semaphore:0x...` (the cross-queue stage), in no other
process any degrade; the verify run: `VERIFY_OK` with `verify_mismatch=0`. Kernel log: no `amdgpu ... Not enough memory for command
submission`, no `amdgpu ... ring ... timeout`.

### 6.4 Stage 2: rungs (3) and (4)

```sh
# as run in stage 2 (section 12: --no-bda, E8; `env` because an expanded ${mem:+X=y} word is not an assignment: rc=127)
for mem in auto shadow hostptr; do
  tm=$mem; [ $mem = auto ] && tm=
  env WDB_MODE=mirror WDB_VERIFY=1 WDB_TEST_MEM=$tm flock ~/wdb-test/.gpu.lock timeout -k 5 300 $BIN/tools/wdb_smoke/wdb_smoke --no-bda \
    --scenario hostmem,upload_readback --out $L/mem-$mem --timeout 120 > $L/mem-$mem.out 2>&1; echo $mem rc=$?
done
env WDB_MODE=mirror WDB_TEST_CHAOS_B_MAX_MB=1 WDB_VERIFY=1 flock ~/wdb-test/.gpu.lock timeout -k 5 300 $BIN/tools/wdb_smoke/wdb_smoke --no-bda \
  --scenario hostmem,upload_readback --out $L/budget --timeout 120 > $L/budget.out 2>&1; echo budget rc=$?
env WDB_MODE=mirror flock ~/wdb-test/.gpu.lock timeout -k 5 30 vkcube --c 300 --width 640 --height 360 > $L/vkcube.out 2>&1; echo vkcube rc=$?
env WDB_MODE=mirror flock ~/wdb-test/.gpu.lock timeout -k 5 300 $BIN/tools/wdb_smoke/wdb_smoke --no-bda --scenario present,present_static \
  --windowed --width 640 --height 360 --frames 120 --out $L/present --timeout 120 > $L/present.out 2>&1; echo rc=$?
```

Expected: `MIRROR_TOPOLOGY ... host_rung=hostptr hostptr=yes/VK_SUCCESS dmabuf=skipped/VK_SUCCESS ... hetero=1` (3.7 item 6); the
three memory runs `fail=0`, `MIRROR_MEM_INIT host_rung_ceiling=` `hostptr` / `shadow` / `hostptr`, `verify_mismatch=0`, `MIRROR_CHAOS_BUDGET cap_mb=256
used=... peak=<well below 268435456>`; vkcube exit 0 (an API 1.0 application: `internal_added=-`, probes `skipped ... not enabled`,
`host_rung=shadow`), `hetero=1 b_exec=full`, `b_submits > b_submits_sync_only`; present runs `fail=0`; no degrade anywhere.

### 6.5 Stage 3: rungs (5), (6) and (7)

```sh
for p in ab aaab; do
  WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=$p $BIN/tools/wdb_smoke/wdb_smoke \
    --scenario afr_clear,afr_draw,afr_inflight --windowed --width 640 --height 360 --frames 120 --out $L/both-$p --timeout 180
  WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p $BIN/tools/wdb_smoke/wdb_smoke \
    --scenario afr_clear,afr_draw,afr_inflight --windowed --width 640 --height 360 --frames 120 --out $L/owner-$p --timeout 180
done
WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab $BIN/tools/wdb_smoke/wdb_smoke --scenario afr_fullsize --windowed --frames 120 \
  --out $L/fullsize --timeout 300
WDB_MODE=mirror $BIN/tools/wdb_smoke/wdb_smoke --scenario bda --out $L/bda --timeout 120
# then the kit: cd ~/wdb-test/chaos && wdb/scripts/run_chaos.sh --machine owner
```

As run in stage 3 (section 13, S7: `--no-bda` as in D1 / E8, `env` + `flock` + `timeout` as in 6.4):

```sh
for p in ab aaab; do
  env WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=$p WDB_LOG_DIR=$L/both-$p flock ~/wdb-test/.gpu.lock timeout -k 5 400 \
    $BIN/tools/wdb_smoke/wdb_smoke --no-bda --scenario afr_clear,afr_draw,afr_inflight --windowed --width 640 --height 360 --frames 120 --out $L/both-$p --timeout 180
  env WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p WDB_LOG_DIR=$L/owner-$p flock ~/wdb-test/.gpu.lock timeout -k 5 400 \
    $BIN/tools/wdb_smoke/wdb_smoke --no-bda --scenario afr_clear,afr_draw,afr_inflight --windowed --width 640 --height 360 --frames 120 --out $L/owner-$p --timeout 180
done
env WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_LOG_DIR=$L/fullsize flock ~/wdb-test/.gpu.lock timeout -k 5 400 \
  $BIN/tools/wdb_smoke/wdb_smoke --no-bda --scenario afr_fullsize --windowed --frames 120 --out $L/fullsize --timeout 300
env WDB_MODE=mirror WDB_LOG_DIR=$L/bda flock ~/wdb-test/.gpu.lock timeout -k 5 200 $BIN/tools/wdb_smoke/wdb_smoke --scenario bda --out $L/bda --timeout 120
# the kit, without installing anything (the owner's installed layer stays):
WDB_CHAOS_LOGROOT=~/wdb-test/chaos/kitlogs src/scripts/run_chaos.sh --machine owner --layer-dir ~/wdb-test/chaos/manifest \
  --bin ~/wdb-test/chaos/build --lock ~/wdb-test/.gpu.lock
```

Expected: `AFR_XFER_SELFTEST ... rung=dmabuf ... result=fail ... dir=b2a` and `rung=hostptr ... result=ok`, `AFR_XFER ... rung=hostptr
basis=hostptr_selftest`; `AFR_INIT state=on ... transport=hostptr`; `AFR_SWAPCHAIN ... proxy=ok`; exec=both: `AFR_VERIFY ... result=ok
... tol=2`, every afr_clear line `flat=1 exact=1`, `verify_mismatch=0`; exec=owner: `AFR_STATS handovers>0 handover_fail=0`, with
`aaab` about a quarter of the frames handed over; fullsize: `SMOKE_EXTENT ... 2560x1440`, `AFR_SWAPCHAIN ... extent=2560x1440 ... proxy=ok`,
`MIRROR_CHAOS_BUDGET peak` below the cap; bda: `MIRROR_TOPOLOGY ... app_bda=1 b_exec=record_only ... b_exec_reason=chaos_bda_unreplayed`,
the scenario passes (A alone executes; rung (7) is `n/a` on this pair). On the tester's machine (kit, `--machine tester`): `pair_driver=same`,
`replay=yes`, `b_exec=full`, bda passes, no degrade.

## 7. Risks, most likely first

| # | Risk | Evidence | Mitigation in this spec |
|---|---|---|---|
| R0 | A CPU map of an NVIDIA-exported dma-buf imported by RADV raises SIGBUS inside the application's `vkCreateDevice` (nothing in the layer catches it) | brief: hostshare SIGBUS above 4K on the owner's pair; `probe_dmabuf` maps 64 KiB; the stage 2 pre-step: SIGBUS at 4 KiB, 64 KiB and 16 MiB | 3.7 item 6: never on a cross-driver pair until a standalone 64 KiB / 16 MiB check passes (stage 2 pre-step) |
| R1 | Shared B queue deadlocks or serialises: the iGPU has one graphics queue, every A queue of the 5080 maps to it | queue tables (appendix A.2); wdb_smoke `timeline` cross-queue wait-before-signal | 3.6.7 detects the deadlocking case and degrades; others are serialised by `bq_mutex` (slow, correct) |
| R2 | The iGPU's 512 MiB carve-out: allocations or command submissions beyond it lose B (`DEVICE_LOST`, `Not enough memory for command submission`) | brief; p2p_bench / hostshare runs | the B budget, enforced from stage 1 at every site stage 1 enables (3.8.3); every loss degrades |
| R3 | A B failure inside a generated create or action, or a hand-written path that returns `worse` / `rb`, reaches the application | invariant 7 today; the sites of 3.8.1 item 7 | `hetero_b_failed` in every create, batch create and action; `create_wrapped`; the explicit list of 3.8.1 item 7 and its grep; twin T.9, T.9b, T.12-T.14 |
| R4 | Different rasterisers: AFR verification differs by more than the tolerance on anti-aliased or interpolated content | H9 | tolerance plus the 0.5 % rule; flat frames exact; the `AFR_VERIFY` fields give the size of the difference for the lead to judge |
| R5 | Subgroup size: B's vertex / geometry stages cannot be forced to 32; a shader relying on the size gives other results on B | requiredSubgroupSizeStages on the iGPU: F, C, task, mesh only | counted (`chaos_sg_unforced`); wdb_smoke does not depend on it; open question Q5 |
| R6 | dma-buf: the layer's self-test passed once in 31 processes where the standalone probe always failed on the 5080 | FACTS open item 2 | the transport self-test decides per process; under hetero the B->A direction fails first, so hostptr is chosen |
| R7 | Application workarounds keyed on A's identity (driverID NVIDIA) run on B (RADV) | `VkPhysicalDeviceDriverProperties` is `a` | none (test mode); vkd3d-proton / DXVK are not in the ladder |
| R8 | Manifest-loaded ICDs: loading RADV a second time in a process where the loader did not load it; a `device_select` layer or `VK_LOADER_DRIVERS_SELECT` that hid it from the application | loader behaviour | loaded objects first; manifests only under chaos with `WDB_GPU_B`; `RTLD_LOCAL`; closed unless chosen |
| R9 | AFR results (occlusion, statistics) from B differ in value from A's | different rasterisers | valid values; only timestamps are forced to A (3.9.3) |
| R10 | Formats an application uses without asking (D24S8 on the 5080, unsupported on the iGPU) fail on B | appendix A.1 | H3 shows them unsupported; ignoring that degrades B |
| R11 | The application's own external memory / fd imports reach B with the same fd (pre-existing); the number may name another file by then, and an fd of one driver is never valid on another | `alloc_paired` passes the chain; `mirror_unwrap.cpp` forwards `VkImportMemoryFdInfoKHR` | under `caps.hetero` an allocation (or semaphore / fence) whose chain carries `VkImportMemoryFdInfoKHR`, `VkImportMemoryHostPointerInfoEXT`, `VkImport{Semaphore,Fence}FdInfoKHR` or an application export info is made on A alone: B degrades with `chaos_app_external` before any B call, the fd is never passed to B (IV18, IV19) |
| R12 | `pick_import_type` and the shadow's coherence read B's table at A's index today: a missed site corrupts memory silently on B | IV2, IV3, IV14 | every site listed; `WDB_VERIFY=1` in rungs (2) and (3) |
| R13 | The memcpy handover on NVIDIA is slow (207-397 ms per frame) | FACTS open item 1 | not used on this pair (hostptr expected); if hostptr fails, rung (6) still passes functionally but slowly |

## 8. Where the brief cannot be followed as written

| # | Brief | Evidence | What this spec does |
|---|---|---|---|
| C1 | Stage split: the memory-type map and merged requirements in stage 2, rung (2) at the end of stage 1 | rung (2)'s scenarios allocate device memory on B; without H5 B allocates with A's index into its own table (5080 type 1 is `DL` at heap 0; iGPU type 1 is the 32-bit `DL` type that no image may use); without H4 B binds at offsets valid for A only (5080 `bufferImageGranularity` 0x400 vs 0x1, alignments differ) | H4 / H5 move into stage 1; stage 2 keeps the host rungs, the budget enforcement, LINEAR layouts and present |
| C2 | The twin's hetero option in stage 3 (the task's ordering) | H13 says it exists so that "the maps and the intersection run in CI without hardware"; the maps arrive in stage 1 | the twin's hetero option and its CI cases are in stage 1 |
| C3 | H3: `minMemoryMapAlignment` = max | it is a guarantee of `vkMapMemory`; the pointer comes from A (64 on the 5080) or a page-aligned shadow; showing B's 4096 promises what A does not give | `min` (= 64 on the owner's pair) |
| C4 | H10: "turns AFR off for that swapchain" | `turn_off(md, why)` is per device and AFR never comes back on (AFR.md A10) | the existing device-wide turn-off with `step=b_format`; per-swapchain AFR would be new machinery (Q4) |
| C5 | H6: "lowest index wins" | on both pairs every A family that has compute or transfer maps to B family 0, which has one queue; B's four compute queues (family 1) are never used, and the tester's identical family layouts are collapsed too | implemented as written; Q2 offers "same index when it qualifies, else lowest" |
| C6 | H1 rung (2): "sync scenarios with B executing" | wdb_smoke `timeline` has a cross-queue wait-before-signal; with one B graphics queue it cannot run on B (R1) | rung (2) passes with one expected `chaos_shared_queue_wait` degrade in the timeline process; Q1 |
| C7 | H7: "the AFR transport self-test must pass the mapped types" | the transport already picks every type from each device's own table (`xd.mem[d]`); only queue families are A's | families mapped (3.6.6); no type change needed |
| C8 | H3 lists `nonCoherentAtomSize` with the alignments, and the code uses one `atom` for both sides | `MemDev::atom` is A's | `atom = max(A, B)` (IV5), as the brief intends |

## 9. Open questions for the lead

1. **Q1 (C6).** Accept rung (2) with the one expected `chaos_shared_queue_wait` degrade in the `timeline` process, or drop the
   cross-queue stage from rung (2) (a `wdb_smoke` option to use one queue), or ask for B-side holding of such batches (new machinery)?
2. **Q2 (C5).** Keep "lowest index wins", or "the same index when it qualifies, else the lowest" (identity on the tester's identical
   layouts, B family 1's compute queues used for A's async compute)?
3. **Q3 (C3).** Confirm `minMemoryMapAlignment = min`.
4. **Q4 (C4).** Device-wide AFR off for a format B cannot proxy: acceptable for a test mode?
5. **Q5 (3.3.5).** Force A's subgroup size on B's fragment and compute stages (this spec's default), or show B's and leave both
   devices at their defaults?
6. **Q6 (3.5.1).** Degrade on a LINEAR layout mismatch, or let B keep running with a known-stale LINEAR image?
7. **Q7.** The B budget counts imports (dma-buf, host pointer) at their full size although they do not use the carve-out. Count only
   B-owned allocations instead?
8. **Q8 (H12).** The kit is a new `run_chaos.sh` independent of the other kits' GPU detection (which counts AMD cards only and is
   being changed by another branch). Acceptable, or should the chaos steps live in `run_stage3.sh` once the vendor-neutral detection
   lands?
9. **Q9.** Commit trailer: the task asked for `Co-Authored-By: Claude Fable 5.2`, the harness and every commit on this branch use
   `Claude Opus 5.5`; the spec commit uses the latter.

## 10. Corrections from the critique (2026-11-18)

Every finding was checked against the code (each claim about a line holds at 5edcdf6) and applied in place above:

| # | Finding | Where applied |
|---|---|---|
| 1 | dedicated allocations with differing sizes | IV17, 3.4.1 |
| 2 | B's cold pipeline cache and `FAIL_ON_PIPELINE_COMPILE_REQUIRED`; batch creates keep A's element | VI1, 3.8.1 item 5 |
| 3 | hand-written allocators return B-only pool errors; layout support | VII5-VII9, I17 |
| 4 | device-level requirement queries use B's real create info | 3.4 (`b_create_info`), III7b, IV11 |
| 5 | `note_bind` req_size is not A-only | IV16 |
| 6 | application export infos reach B | 2.1, IV18 |
| 7 | `supportedImageAlignmentMask` | 4.1 (mask rule), 4.4 |
| 8 | `VK_EXT_external_memory_host` is LAYER_INTERNAL | 3.3.1 test |
| 9 | queue granularity and timestamp bits | I10, 3.6.1 |
| 10 | SIGBUS on cross-driver dma-buf CPU maps (blocker) | 3.7 item 6, 5.2 item 0, 6.4, R0 |
| 11 | `worse` / `return rb` sites (blocker) | 3.8.1 item 7, VII5-VII10, 5.1, T.9b |
| 12 | `verify_ok` at tol 0; 10-bit rounding | 3.9.1 |
| 13 | `HeteroDev` lifetime with a stuck present thread | 3.1 |
| 14 | the B budget enforced from stage 1 | 3.8.3, 5.1, T.10, R2 |
| 15 | forced full execution over unreplayed addresses | 3.11 |
| 16 | `map_sharing` for requirement queries | 3.4, III7b |
| 17 | B failure cases in CI and on the machine | T.12-T.14, 5.1.3 |
| 18 | existing tests that stage 1 changes | 5.1.1 |
| 19 | application imports under hetero | IV19, XII, R11, 3.8.1 item 3 |
| 20 | `b_known` order within a submit, hetero-only | 3.6.7 |
| 21 | behavioural `VkBool32` members; manifest opening | 4.1, 4.4; 3.2 step 2 |

## 11. Stage 1 as built (2026-11-18)

Where the implementation differs from the text above, and why:

| # | Spec | Built | Why |
|---|---|---|---|
| D1 | 6.2 / 6.3: rung (2) is `wdb_smoke --scenario ...` and expects `b_submits > b_submits_sync_only` | rung (2) runs `wdb_smoke --no-bda ...` (new option) | wdb_smoke enables `bufferDeviceAddress` whenever the device offers it, so under H11 every process on the owner's cross-driver pair is `record_only` (`chaos_bda_unreplayed`) and B never executes. `--no-bda` keeps H11 intact and lets B execute; the H11 path itself is proven by a run without it (`b_exec=record_only b_exec_reason=chaos_bda_unreplayed`, every scenario passes on A). The same holds on the twin (lavapipe has no capture/replay): H.1 uses `--no-bda`, H.1b proves H11 |
| D2 | 5.1.2 twin cases T.8, T.9, T.9b, T.10, T.12-T.14 | named H.1-H.7 (plus H.1b) in `test-mirror-lavapipe.sh --twin` | T.8 already names the abandon loop of that script |
| D3 | 3.6.2: an A queue info's pNext goes to B's info when its extension is in the intersection | dropped for B | the only such struct in practice is global priority; B's queue infos are rebuilt per B family |
| D4 | 3.4.1: a side that requires a dedicated allocation smaller than the application's size clamps its maps / flushes (`MemExt::size_d`) | B degrades (`chaos_dedicated_size`) when B's dedicated size would be smaller than the application's allocation; A allocates its own size | the shadow, the twins and the copies all use the application's size; clamping every one of them is stage 2 work. Neither real pair hits it |
| D5 | 2.1: the hand-written `per_device_ci` sites in a `b_family_hw` line or the completeness check | `b_create_info` covers buffers / images (create and requirements); fences / semaphores drop the application's export info | no other hand-written `per_device_ci` site carries a queue family |
| D6 | 3.2: `collect_chaos_info` always runs under chaos | `build_pair` queries what it needs itself | the collector's snapshot is shaped for the report, not for the maps |
| D7 | IV16: unit case for an image footprint | `req_size_of` (glue, memory.cpp); no pure unit case | the size is a driver query, not a decision |

Proven on the owner's machine (RTX 5080 + iGPU, RADV): rung (1) vkcheck `topology=TwoCard hetero=1`, device B created on RADV's ICD;
rung (2) compute, render_dynamic, render_renderpass, fences, binary_chain and timeline pass with B executing, one
`chaos_shared_queue_wait` in the timeline process, `WDB_VERIFY=1` without a mismatch, A's subgroup size forced on B.

## 12. Stage 2 as built (2026-11-18)

| # | Spec | Built | Why |
|---|---|---|---|
| E1 | 3.7 item 6: note `skipped: cross-driver dma-buf CPU map (SIGBUS above 4K)` | `skipped: cross-driver dma-buf CPU map (SIGBUS)` | the pre-step saw SIGBUS at 4 KiB as well |
| E2 | 3.7 item 4: the import with `want` = B's flags of the mapped type (equality, as `pick_import_type`) | `pick_import_type_b`: equality first, then a coherent host-visible type that adds at most `HOST_CACHED` | RADV allows only `HV\|HC\|HCACHED` for a host pointer; with equality the hostptr rung never took an upload allocation on the owner's pair |
| E3 | 3.8.1 item 6: `create_wrapped` degrades B on any B failure under hetero | not at the two import sites (`alloc_dmabuf`, `alloc_hostptr`): the import is undone and the allocation falls back to the shadow rung | a refused import is a property of the memory, not a B failure; B keeps executing with the shadow. A refused budget admission there still degrades B (`chaos_b_budget`, inside `b_alloc_admit`) |
| E4 | 3.5.1: compare the layouts at bind | compared once at `vkCreateImage` (valid before memory is bound), kept on the wrapper (`ImageExt::linear_differ`), acted on before B's bind | the subresource list (format, mips, layers) is known at creation; the bind only checks the memory class |
| E5 | 3.5.1: `linear_layouts_equal(a, b, n)` | plus `normalise_linear_layout(l, layers, type)` | Vulkan leaves `arrayPitch` undefined for a non-array image and `depthPitch` for a non-3D one: drivers may write anything there |
| E6 | 3.8.3: the probes' B side counted against the budget | admitted only (`ProbeInput::b_cap`): a probe whose B allocation is larger than the cap is skipped (`skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)`) | the probes run inside `vkCreateDevice` before `HeteroDev` exists and free everything before it returns |
| E7 | 5.2 item 4: T.11 (`WDB_TEST_MEM=hostptr`, `verify_mismatch=0`) | `test-mirror-lavapipe.sh --twin` H.8 with `WDB_TEST_MEM=hostptr,shadow_cached`; `VERIFY_MISMATCH` counted, not asserted | stage 1's renaming (D2). lavapipe's only type is `HOST_CACHED` (readback class, never shared): `shadow_cached` makes it upload so the hostptr rung is used. That configuration shows `VERIFY_MISMATCH kind=twin` intermittently **without hetero as well** (A/B, 3 runs each: 2 lines on two identical twins, 3 on the hetero twin): a pre-existing property of the hostptr rung with a reclassified cached type, not a chaos defect. On the real pair (no reclassification) 6 verify runs had no mismatch |
| E8 | 6.4: `wdb_smoke --scenario ...` | `wdb_smoke --no-bda --scenario ...` | D1: without it H11 keeps every process record-only and `host_rung=direct_a` |
| E9 | 6.4: `MIRROR_MEM_INIT host_rung_ceiling=shadow` for `WDB_TEST_MEM=shadow` | `host_rung_ceiling=hostptr ... test_mem_shadow=1 no_shared=1`, `shared_allocs=0` | the existing code caps the shared rungs per allocation under `shadow` and leaves the device ceiling (unchanged outside hetero) |

Proven on the owner's machine (RTX 5080 + iGPU): `hostptr=yes`, `dmabuf=skipped`, `host_rung=hostptr`; hostmem and upload_readback
pass in the auto, shadow and hostptr variants with `WDB_VERIFY=1` and no mismatch, B executing, shared (hostptr) allocations made;
a 1 MiB budget degrades B with `chaos_b_budget` at an import and the scenarios pass; vkcube (`host_rung=shadow`, B executing) and
the present / present_static scenarios at 640x360 pass with no degrade.

## 13. Stage 3 as built (2026-11-18)

| # | Spec | Built | Why |
|---|---|---|---|
| S1 | 3.9.1: `verify_compare` calls `verify_diff` only when the bytes differ and `tol > 0` | as written; at `tol=0` a mismatch line prints `diff_px=- max_delta=-` (not computed) and `px=` the texel count | the per-texel pass is what the critique kept out of non-chaos runs; `-` says it was not run rather than inventing 0 |
| S2 | 3.9.2: `flat=<0\|1>` on every line | `flat` is computed for every verify frame (`frame_flat`: one overlapping `memcmp` of A's frame, the same order of cost as the existing compare) | the line is uniform as the spec asks, and the kit's "every `flat=1` line `exact=1`" needs it on exact frames too; a verify frame outside chaos costs one more pass over host memory it already compares |
| S3 | 3.9.1: an undecoded format compares bytes | `supported=0`, `diff_px=- max_delta=-`, verdict exact only | as the spec; listed because the line differs from a decoded one |
| S4 | IX3: `make_staging` on B through the budget | no B site exists at this head: `make_staging` is only called for A (the verify buffer SV); the transport's own B slots (`xfer.cpp`) are the B staging and are counted | nothing to count |
| S5 | 3.8.3: refused budget at an AFR site turns the step into an AFR failure | `b_alloc_admit` degrades B (as at every other site), then the AFR step fails: proxies `step=b_budget` -> `AFR_OFF reason=b_degraded`; transport slots `step=b_budget` (the self-test or the channel fails, B degraded) | one budget rule everywhere (H8) |
| S6 | 5.3 item 3: twin `test-afr-lavapipe.sh` hetero case | `--twin` step 11, sub-case 11.3 (`afr_clear,afr_draw`, exec=both, verify, pattern `ab`), with `--no-bda` and `WDB_TEST_MEM=shadow_cached` | `--no-bda`: D1 (lavapipe has no capture/replay, so a BDA application keeps B record-only and AFR off); `shadow_cached`: what every other twin AFR case uses (lavapipe's only type is cached) |
| S7 | 6.5: `wdb_smoke` without `--no-bda` for the AFR runs | `--no-bda` in every AFR run and in the kit's c2-c6 (the kit asks `wdb_smoke --help` for the option) | D1 / E8: without it every AFR process on the owner's pair is `AFR_INIT state=off reason=hetero` (B record-only, `chaos_bda_unreplayed`) |
| S8 | 3.12.2: `run_chaos.sh` installs the kit's layer (`c_install`) | options `--layer-dir` (load from a manifest directory through `VK_IMPLICIT_LAYER_PATH`, install nothing, `c_install` n/a), `--bin` (tools from a build tree), `--lock` (every GPU step under `flock`), `--steps` | the owner's machine has another kit's layer installed under the same name and other engineers' runs: the kit must run without touching either |
| S9 | 5.3 item 4: `test-kit-chaos.sh` "as the other test-kit-*.sh do" (in Docker) | sources `run_chaos.sh` with `WDB_CHAOS_SOURCE_ONLY=1` and runs the judging functions natively against canned logs shaped like the owner's real runs (35 cases) | the judges only read files (grep / sed / awk); no Linux userland is needed |
| S10 | 3.6.6: `Bench::family_d[2]`; Slot B family | `Bench::family_d[2]`; the Slot keeps A's family and `b_family_of(md, family)` (state.h, pure `hetero::b_family_or_same`) maps it wherever B is called; an unmapped family (`kNone`) fails the B side (`step=b_family`) before any B call | one helper for every B-family site; `kNone` can never reach B's driver |
| S11 | X1 | `ts_raw` forced off under hetero in `results_device_created` (`AFR_RESULTS_INIT ... ts=both`) | as the spec |
| S12 | (not in the spec) | `step_demotes("b_budget")` is false, and a failed `transport_make_stages` with B out of use turns AFR off with `reason=b_degraded` instead of `internal` | found on the real pair: a slot refused by the budget demoted to the next rung, which then failed `b_out_of_use`, and `AFR_OFF` said `internal`; the step can only occur under hetero |

Proven on the owner's machine (RTX 5080 + iGPU, RADV; layer log evidence `scratchpad/chaos-exec-evidence/s3/`):

- Transport: `AFR_XFER_SELFTEST rung=dmabuf result=fail step=channel:c_import vk=VK_ERROR_OUT_OF_DEVICE_MEMORY dir=b2a` (NVIDIA
  refuses RADV's dma-buf; one kernel line `NVRM: memMap_IMPL: CPU mapping not supported for addressSpace: 0x1` per process, gone
  with `WDB_AFR_TRANSPORT=hostptr`), `rung=hostptr result=ok p_type=3 c_type=5`, `AFR_XFER rung=hostptr basis=hostptr_selftest`.
- Rung (5), exec=both with verify, 640x360, 120 frames, `afr_clear,afr_draw,afr_inflight`: pattern `ab` 60 handovers per scenario,
  `aaab` 30; `verify_ok` = handovers, `verify_mismatch=0`, every `AFR_VERIFY` line `tol=2 ... exact=1` (NVIDIA and RADV produced
  identical bytes for these scenes: `verify_ok_tol=0`); `afr_clear` lines `flat=1 exact=1`; no degrade.
- Rung (6), exec=owner, the same scenarios with `ab` and `aaab`: `presents_deferred_b` = handovers (60 / 30 per scenario),
  `handover_fail=0`, `presents_stale=0`, B executing (`b_submits > b_submits_sync_only`), B peak 8.3 MiB; `afr_fullsize` with `ab`:
  `SMOKE_EXTENT ... surface=2560x1440 match=1`, `AFR_SWAPCHAIN ... extent=2560x1440 ... proxy=ok depth=2 transport=hostptr`, 60
  handovers, `handover_us_p50=2611`, `a_cbs_skipped=60 b_cbs_exec=60` (B rendered its frames), `MIRROR_CHAOS_BUDGET peak=138977280`
  (133 MiB of the 256 MiB cap).
- Rung (7): `bda` in mirror mode: `app_bda=1 b_exec=record_only b_exec_reason=chaos_bda_unreplayed pair_driver=cross`, the scenario
  passes on A: `n/a` on a cross-driver pair (H11). The tester's same-driver pair has not been run.
- The kit (`run_chaos.sh --machine owner --layer-dir ~/wdb-test/chaos/manifest --bin ~/wdb-test/chaos/build --lock ~/wdb-test/.gpu.lock`,
  2026-11-18 10:41-10:44 UTC): `c_inventory` yes, `c_install` n/a (`--layer-dir`), `c1_bringup` yes, `c1_no_b` yes
  (`chaos_no_b`), `c2_mirror` yes (6 processes with B executing, one `chaos_shared_queue_wait`), `c3_memory` yes (ceiling hostptr in
  all three variants, E9), `c4_present` yes, `c5_afr_both` yes (ab 180 handovers, aaab 90, all verified, none by the tolerance),
  `c6_afr_owner` yes (ab 180, aaab 90, full size 60, B peak 133 MiB), `c7_bda` n/a (cross-driver), `c_kernel` yes (amdgpu 0, NVRM 18
  `memMap_IMPL` lines, Xid 0).
- H8 at the AFR sites (exec=owner ab, `afr_inflight`): `WDB_TEST_CHAOS_B_MAX_MB=6` degrades B at a transport slot (`MIRROR_B_DEGRADED
  reason=chaos_b_budget what=afr_xfer object=bytes:921600`, `AFR_SWAPCHAIN ... proxy=fail step=xfer:b_budget`, `AFR_OFF
  reason=b_degraded frame=0`), the scenario passes on A, `b_calls_after_degrade=0`; with `WDB_B_FAIL=lost` as well,
  `MIRROR_CHAOS_FAIL_POLICY requested=lost used=degrade` and the same. `WDB_TEST_B_ABANDON=now`: pass, 60 handovers. `=hold`:
  pass, but on real amdgpu the never-ending B job is ended by the kernel: `amdgpu 0000:79:00.0: ring gfx_0.0.0 timeout ... Ring
  gfx_0.0.0 reset succeeded ... device wedged, but no recovery needed` (one per process, about 3 s after the stall), after which the
  layer's drain finds B idle (no abandon). A test knob behaving differently on hardware, not a layer defect; do not use `hold` on
  the real pair unless a ring reset of B is wanted.

## 14. Ruling 42 as built: address replay across drivers, tried once (2026-11-18)

Ruling 42 (addendum 4) allows one bounded attempt at address replay on a cross-driver pair, behind `WDB_TEST_XREPLAY=probe` (off by
default; unknown values warn and stay off). **Answer on the owner's pair: no. RADV cannot place a block at any address NVIDIA hands
out**, so the knob reports `no` with the addresses and the pair keeps H11's fallback (B records only, the application runs on A).

### 14.1 What was built

| Piece | Where | What |
|---|---|---|
| Who may try | `hetero.h` `xreplay_refusal` (pure, `test_hetero.cpp`) | the knob; a cross-driver pair (`same_driver`: H11's own replay applies); two physical devices (`not_two_card`); **B's** driver known and RADV (`b_driver_unknown`, `b_nvidia` by name: ruling 32, `b_not_radv`); both report `bufferDeviceAddressCaptureReplay` (`no_capture_replay`). Computed once per pair in `build_pair` (`HeteroPair::xreplay` / `xreplay_skip`). Test mode is implied: the pair exists only under `WDB_TEST_CHAOS=1` |
| When it runs | `hetero.h` `xreplay_run` (pure, tested) | at device creation, for an application that enables bufferDeviceAddress (`app_no_bda`) on devices created with capture/replay (`not_created`); `prepare_device_create` requests capture/replay on both for such a pair |
| The probe | `topology.cpp` `probe_replay_x` | once per process per pair (cached by both devices' UUIDs; a later device's note ends `(cached)`); A: a 64 KiB device-local capture block and a buffer at offset 0; **B is given A's device address** as its opaque value (across drivers A's opaque value means nothing to B; RADV reads its opaque value as the GPU address), B's mapped type (H5), the budget as every probe; B binds a capture-replay buffer and a plain buffer at offset 0 |
| Verdict | `topology.h` `xreplay_verdict` (pure, `test_topology.cpp`) | `yes` only when B's allocation succeeded and **both** B addresses equal A's exactly; `no` on `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` or any other address; `unknown` otherwise. It becomes `replay=` / `bda_replay_b=` of `MIRROR_TOPOLOGY`, and H11 decides `b_exec` as before (`yes`: `full`; else `record_only`, `chaos_bda_unreplayed`) |
| Log | `MIRROR_ICD_DIAG probe name=bda_replay_x` (`MIRROR_LOG_FORMAT.md`) | one line: both drivers, `a_addr`, `b_addr`, `b_plain_addr`, the verdict; `result=skipped` with the reason when the knob is set and a condition fails |
| On yes | `memory.cpp` `alloc_paired` / `a_block_address` | every `DEVICE_ADDRESS` allocation takes the existing replay path with the same substitution: B is given A's device address of offset 0 of A's block (a temporary buffer bound there), not A's opaque value; no address from A, or B refusing it, is today's per-allocation refusal (`MIRROR_ASSERT BDA replay refused ...`, `b_exec=record_only` from then on) |

The per-device driver flag: the analysis on `w5-dx12` (`vkd3d-on-wdb.md` 10.8 item 2) found `report.nvidia` set from A's driver but
used to judge B's answers. That flag (and `judge_replay`) does not exist on this branch: here B's answer is judged only by its own
`VkResult` (`replay_outcome`, `xreplay_verdict`, `alloc_paired`: `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` is the refusal whatever A
is), and every driver test of ruling 42 reads **B's** identity (`xreplay_refusal`). Nothing to correct here; the join must keep the
flag per device when it brings `judge_replay` in.

### 14.2 The standalone experiment (before any layer change)

1. The kit's `bda_probe` (`~/wdb-test/join/kit/wdb-9fdc25d-x86_64/bin/bda_probe --gpu-a 0000:01:00.0 --gpu-b 0000:79:00.0 --count
   200 --budget 128M`): it already does cross-device replay, handing B **A's opaque** values. On this pair: every attempt refused,
   `bda_devlocal_*_invalid_opaque=200` of 200 in each variant (`free_b_first`, `free_a_first`, `native_first`), first failure `B
   replay allocate INVALID_OPAQUE_CAPTURE_ADDRESS id=0 size=1585152 addr=0xe000000000`; A's own shader reads all fine
   (`inverse_ok=196`). Exit 1 (the probe's verdict), no crash, no kernel line.
2. `tools/probes/xreplay_probe/xreplay_probe.cpp` (new, standalone; built by hand: `g++ -std=c++20 xreplay_probe.cpp -lvulkan`;
   since the join also in the CMake build and the kit as `bin/xreplay_probe`, the loader dlopen'd): every Vulkan call in a forked child; A and B in one process as in the layer; refuses to run unless B is RADV.
   For each of NVIDIA's classes (device-local type 1, host-visible type 2, host-cached type 3, combined type 4) and 64 KiB, 1, 16 and
   64 MiB: A's device address, opaque memory value and opaque buffer value, then B (RADV type 0 / 2 / 5 / 3) given (1) A's device
   address, (2) A's opaque value, (3) a control: A's address with the upper 17 bits set. Result (NVIDIA 615.78.08, Mesa 26.2.5):

| | Addresses |
|---|---|
| NVIDIA, every class | device addresses `0xe000000000` upward, packed in allocation order across classes (`0xe000000000`, `0xe000010000`, `0xe000110000`, ... `0xe005110000` host, `0xe00a220000` cached, `0xe00f330000` combined): one range just under 2^40, 64 KiB granularity. **Opaque memory value = device address** in every case; opaque buffer value 0 |
| RADV native | plain `0xffff800100020000`; capture/replay `0xffffbfffffaf0000` (the top of the upper half), opaque = address |
| B given A's device address / A's opaque value | `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS`, 32 of 32, every class and size |
| control (upper half) | 64 KiB and 1 MiB: `VK_SUCCESS` at exactly the value asked (`0xffff80e000000000` ...); 16 and 64 MiB: refused |

### 14.3 Why it cannot work across these two drivers

- **Range.** NVIDIA's device addresses live in the lower half of the 48-bit space (`0xe0_0000_0000`, below 2^40). RADV allocates every
  buffer object, and every capture/replay block, from the sign-extended **upper** half (`0xffff8000_00000000` and up; its winsys asks
  libdrm's VA manager for the high range on every allocation), and a replay address outside that range is refused with
  `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS`. The control proves it is the range and nothing else: the same low bits in the upper half
  are accepted to the byte. No NVIDIA address can therefore be reproduced on RADV, for any memory class vkd3d-proton uses; the
  application holds NVIDIA's (low) values, and B's shaders would dereference those.
- **Alignment** (a second, independent obstacle): even in the upper half, 16 and 64 MiB blocks at NVIDIA's 64 KiB-aligned addresses
  were refused; RADV aligns large buffer objects' virtual addresses more coarsely (the PTE fragment size) and refuses a required
  address that is not so aligned.
- The probe in the layer (`wdb_smoke --scenario bda`, mirror, the pair, `WDB_TEST_XREPLAY=probe`, 2026-11-18): `MIRROR_ICD_DIAG
  probe name=bda_replay_x result=no vk=VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS a_addr=0xe000000000 b_addr=0x0 b_plain_addr=0x0
  a_driver=4:NVIDIA b_driver=3:radv`; `MIRROR_TOPOLOGY ... replay=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS ... app_bda=1
  b_exec=record_only ... b_exec_reason=chaos_bda_unreplayed pair_driver=cross`; `SMOKE_RESULT pass=1 fail=0` (both processes); the
  knob unset: `replay=skipped`, the H11 note unchanged, no `bda_replay_x` line. Rung 7 stays `n/a` on this pair.

What would have to be true for it to work:

1. RADV would have to place a replayed block in the **lower** half when the requested address lies there (a Mesa change: the
   amdgpu kernel driver's VM covers the lower half too; RADV simply never allocates from it), and NVIDIA's addresses would have to
   fall inside the range the amdgpu VM lets a process map and that is not already used by RADV's own lower-half reservations;
   and RADV would have to accept NVIDIA's 64 KiB alignment for large blocks (or NVIDIA would have to align them at 2 MiB).
2. Or the device that hands out the application's addresses would have to be the one whose range the other can reproduce: A =
   RADV, B = NVIDIA. That reverses the pair (the application would run on the iGPU) and puts NVIDIA's driver on the replay side,
   which ruling 32 forbids (it crashed in its driver on an occupied address under Wine).
3. Or both devices on the same driver: the tester's pair (RX 9070 XT + the same iGPU, both RADV) replays under H11 without this
   knob (`replay_allowed`, the capture/replay range of one driver on both), which is how rung 7 is meant to be proven.

Direct3D 12 on this pair therefore stays as before: B record-only, AFR off, the game correct on A. Section 14.4 records the
Direct3D 12 test program on the pair with the knob set.

### 14.4 Two defects found by the first run, and Direct3D 12 on the pair with the knob

The first Direct3D 12 run with the knob (d3d12_tri, mirror) showed the probe's `no` followed, at vkd3d-proton's first
address-using allocation, by `MIRROR_ASSERT BDA replay refused on B (address 0xe000000000)` and `MIRROR_B_DEGRADED
reason=chaos_create what=vkAllocateMemory vk=VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS`: B degraded instead of only recording. Two
causes, both fixed (`memory.cpp`):

1. `replay_applies` needed only `bda_replay` (both created with capture/replay) and `vm_isolated=yes`, so on a hetero pair whose probe
   said `no` every address-using allocation still handed B an address. Now, under hetero, replay applies only when the probe said
   `yes` (`bda_replay_b=yes`), as H11 states. A pair whose probe said no is record-only from creation and allocates B plainly.
2. The per-allocation refusal's retry (`alloc_paired`: B refused, allocate again without the address) rebuilt B's chain with
   `replay_chain(a[1]->pNext, 0, ...)` after `a[1]->pNext` had already been replaced by the chain carrying the address; `replay_chain`
   copied that `VkMemoryOpaqueCaptureAddressAllocateInfo` node again, so the retry asked for the refused address and was refused,
   and B degraded. `replay_chain` now drops an existing capture address node (the application's own never reaches it:
   `replay_applies` excludes it). This path had no coverage before (vkd3d-on-wdb.md 10.5) and is reachable on any pair after a
   probe's yes.

After the fixes (layer from this branch through a private manifest directory, `VK_IMPLICIT_LAYER_PATH`, the log's
`process filter: ACTIVE` and the `bda_replay_x` line, which no installed kit has, confirm it), on the pair (`WDB_TEST_CHAOS=1
WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:79:00.0 WDB_TEST_XREPLAY=probe`):

- `wdb_smoke --scenario bda` (mirror): `SMOKE_RESULT pass=1 fail=0` in both processes, `bda_replay_x result=no` as above,
  `b_exec=record_only b_exec_reason=chaos_bda_unreplayed`, no `MIRROR_ASSERT`, no degrade, no WARN. Knob unset: unchanged from H11.
- d3d12_tri through Proton Experimental (`experimental-11.0-20261105c`, vkd3d-proton `vkd3d-1.1-5704-g563eb6caa`), 300 frames,
  256x256, with a local copy of `scripts/run_translate_hw.sh` (dx12 lane) that **leaves out `WDB_TEST_SAME_DEVICE=1`** so the pair is
  used, the prefix copied from the dx12 lane's: `d3d12_tri` mirror PASS (30 of 30 readbacks), `d3d12_tri` afr_both (exec=both,
  verify) PASS, `d3d12_tri --history off` afr_owner PASS; rc 0, no core dump, desktop alive. In every run `bda_replay_x result=no
  a_addr=0xe000000000`, `b_exec=record_only`, `b_state=healthy`, AFR `state=off reason=hetero frames_b=0`; the only WARNs are
  vkd3d-proton's 128-byte UAV in upload memory (`MIRROR_SHADOW_STORAGE_BIND` / `_UAV_BIND`, as on one card,
  `vkd3d-on-wdb.md` 10.3). Alternate frames with both devices rendering, and each device rendering its own frames, are not
  reachable on this pair (B never executes an address-using application); `--history off` was used for the owner run because
  this branch has no dependency synchronisation.
- On the build machine (remote, the owner's PC): ctest 7 of 7 (the new unit cases in `test_hetero.cpp` / `test_topology.cpp`). On
  the dev Mac: `codegen/gen.py --check` clean, `scripts/test-mirror-lavapipe.sh --twin` PASS, `scripts/test-afr-lavapipe.sh --twin`
  PASS (the twin has no RADV B, so the knob's probe never runs there; the gate and the verdict are unit-tested).


## Appendix A. Fixtures (from `nv5080/gpu0-5080.txt`, `nv5080/gpu1-igpu.txt`, the tester's `chaos_report` run of 2026-11-17)

### A.1 Memory types (flags hex / heap)

| Device | Types | Heaps |
|---|---|---|
| RTX 5080 (owner A) | `0: 0x0/h1, 1: 0x1/h0, 2: 0x6/h1, 3: 0xe/h1, 4: 0x7/h0` | `h0 17094934528 DL, h1 24551592960` |
| iGPU, owner (B; RADV 26.2.5) | `0: 0x1/h1, 1: 0x1/h1, 2: 0x6/h0, 3: 0x7/h1, 4: 0x7/h1, 5: 0xe/h0, 6: 0xe/h0, 7: 0xc1/h1, 8: 0xc6/h0, 9: 0xc7/h1, 10: 0xce/h0` | `h0 5634863104, h1 11269734400 DL` |
| RX 9070 XT (the tester A; RADV 26.2.4) | `0: 0x1/h1, 1: 0x1/h1, 2: 0x6/h0, 3: 0x7/h1, 4: 0x7/h1, 5: 0xe/h0, 6: 0xe/h0` | `h0 32395735040, h1 17095983104 DL` |
| iGPU, the tester (B) | as the owner's iGPU | `h0 11514404864, h1 23028813824 DL` |

Image usability (memory-type "usable for" lists): the 5080 lists `D24_UNORM_S8_UINT` and `X8_D24_UNORM_PACK32`; the iGPU lists
`D16_UNORM`, `D32_SFLOAT`, `S8_UINT`, `D16_UNORM_S8_UINT`, `D32_SFLOAT_S8_UINT` only.

### A.2 Queue families (flags / count)

| Device | Families |
|---|---|
| RTX 5080 | `0: G\|C\|T\|SB x16, 1: T\|SB x2, 2: C\|T\|SB x8, 3: T\|SB\|VD x2, 4: T\|SB\|VE x2, 5: T\|SB\|OF x1` |
| iGPU (both machines) | `0: G\|C\|T\|SB x1, 1: C\|T\|SB x4, 2: VD x1, 3: VE x1, 4: SB x1` |
| RX 9070 XT | `0: G\|C\|T\|SB x1, 1: C\|T\|SB x4, 2: VD x1, 3: VE x1, 4: SB x1` |

### A.3 Properties used by the tests (5080 / owner's iGPU)

`apiVersion` 1.4.351 / 1.4.354; `driverID` NVIDIA_PROPRIETARY / MESA_RADV; `subgroupSize` 32 / 64; `minSubgroupSize` 32 / 32;
`maxSubgroupSize` 32 / 64; `requiredSubgroupSizeStages` V|TC|TE|G|F|C|TASK|MESH (14 bits) / F|C|TASK|MESH; `maxComputeWorkgroupSubgroups`
32 / 4294967295; `maxMemoryAllocationSize` 0xffffffffffffffff / 0xfffffffc; `maxBufferSize` 0x10000000000 / 0xfffffffc;
`maxPerSetDescriptors` 4294967295 / 22369621; `denormBehaviorIndependence`, `roundingModeIndependence` ALL / 32_BIT_ONLY;
`pointClippingBehavior` USER_CLIP_PLANES_ONLY / ALL_CLIP_PLANES; `maxMultiviewViewCount` 32 / 8; `framebufferIntegerColorSampleCounts`
1|2|4|8 / 1; `storageTexelBufferOffsetAlignmentBytes`, `uniformTexelBufferOffsetAlignmentBytes` 0x10 / 0x4; `maxInlineUniformBlockSize`
256 / 4194304; `lineSubPixelPrecisionBits` 8 / 4; `maxPushDescriptors` 32 / 32; `minImportedHostPointerAlignment` 0x1000 / 0x1000;
`VkPhysicalDeviceVulkan12Features.bufferDeviceAddressMultiDevice` 1 / 0; `.vulkanMemoryModelAvailabilityVisibilityChains` 1 / 0.
Extensions: 291 / 245 names (fixture files copied from the dumps); allowed and on A only: `VK_EXT_pageable_device_local_memory`,
`VK_KHR_cooperative_matrix`, `VK_KHR_unified_image_layouts`; allowed and on B only: `VK_AMD_device_coherent_memory`,
`VK_AMD_shader_core_properties{,2}`, `VK_EXT_shader_atomic_float2`, `VK_EXT_shader_stencil_export`, `VK_MESA_image_alignment_control`,
`VK_VALVE_mutable_descriptor_type`.

### A.4 the tester's pair (RX 9070 XT / iGPU, both RADV 26.2.4)

Limits that differ (C1 report and the vulkaninfo JSON): `maxImageDimension2D` 32768 / 16384, `maxImageDimension3D` 16384 / 8192;
equal: `minUniformBufferOffsetAlignment`, `minStorageBufferOffsetAlignment`, `minTexelBufferOffsetAlignment` 4,
`nonCoherentAtomSize` 64, `bufferImageGranularity` 1, `minMemoryMapAlignment` 4096, `timestampPeriod` 10, `maxPushConstantsSize` 256,
`maxComputeSharedMemorySize` 65536. The unit test `limits: RX 9070 XT x iGPU` loads both `VkPhysicalDeviceLimits` from the two JSON
profiles (copied to `tests/unit/fixtures/hetero/`) and expects every field equal to A's except the two above (B's). Memory map and
queue map: 3.5 and 3.6.1. Same driver: yes (driverID MESA_RADV both, one driverUUID), so `replay_allowed` follows the
`bufferDeviceAddressCaptureReplay` features (both 1 in the C1 report: `CHAOS_DIFF kind=bda_replay a=1 b=1`).

## 14. Join fixes (2026-11-18, branch join-chaos: the independent checker's defects)

| Defect | Was | Now |
|---|---|---|
| a, H8 at the create calls | `WDB_MIRROR_STRICT=1` turned a failure of B (B's `vkCreateDevice`, `chaos_unmappable`, no queue plan, `chaos_no_b`) into `VK_ERROR_INITIALIZATION_FAILED` for the application | `hetero::strict_fails`: under `WDB_TEST_CHAOS=1` a failure with a `chaos_*` reason, or any failure once B is a mismatched device, never fails the application; one WARN `MIRROR_CHAOS_STRICT requested=1 used=0`, then `MIRROR_FALLBACK action=pass_through strict=0` and B is not used. Outside chaos, and for an identical B in chaos mode with a non-chaos reason, strict is unchanged |
| b, dedicated sizes (D4) | A required a dedicated allocation smaller than the merged size the application was shown; A got its own size, the application mapped / flushed the merged size | when A requires a dedicated allocation, `merge_reqs` shows A's own size. A's allocation is exactly its requirement (the only valid size: VUID-VkMemoryDedicatedAllocateInfo-image-01433 / buffer-01435 forbid the merged size with the dedicated info, and A cannot drop the info it requires), and every range the application can map, flush or invalidate lies inside it. Clamping was rejected: it keeps A valid but leaves the application's writes past A's end through its mapping undefined. B: a larger own size keeps the dedicated info with that size (valid on B, covers the application's ranges), required or not; a required smaller size still degrades B (`chaos_dedicated_size`). An allocation whose two sizes differ takes the shadow rung, not a shared host range of one size |
| c, extensions (II1, 3.3.1) | an extension the application enabled that B lacks was dropped for A as well | `hetero::route_app_ext`: A gets everything the application enabled that the mirror lets it see; B only what B has (`MIRROR_EXT_DROPPED reason=chaos_not_on_b device=B`). B degrades where it cannot follow: a create without B's entry point fails on B (`chaos_b_error`), a command buffer missing a command on B is B-incomplete and AFR runs that frame on A |
| d, owner routes (3.6.7) | `chaos_shared_queue_wait` was checked before B's half, after A's half had gone out without the command buffers B owns: the frame's work ran on neither | under an owner route (`hold_b`) the check runs with B's queue held and before A's half is built (`hetero::shared_wait_check_at`); refused, B degrades and A's half is the whole frame, the remedy of a B that already went. Mirror mode keeps the check before B's half |
| e, evidence | rung 2's `WDB_VERIFY=1` run compared nothing (`VERIFY_OK n=0`) | `run_chaos.sh` c2 adds a verify pass (`WDB_VERIFY=1 WDB_TEST_MEM=shadow`, the same scenarios, `c2/verify/`); its verdict carries `verify_ok=<n>` summed over the processes, or says the pass compared nothing |

`run_stage3.sh --chaos-pair` no longer repeats the ladder: its step `chaos_ladder` runs `run_chaos.sh` (TWOCARD_RUNBOOK.md 5a).

