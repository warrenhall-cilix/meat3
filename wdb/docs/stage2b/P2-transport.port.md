# P2-transport: port guide for the integrator (2026-11-17)

How to put the present handover onto the transport module (`src/layer/mirror/xfer.h`) once P1's present thread has
landed. This replaces section 8 of `P2-transport.md`: that section was written against Stage 2a's `afr_present.cpp`; P1
rewrites the file and defines the transport-shaped seam itself (`P1-present-thread.md` section 7, five `transport_*`
functions over `AfrSwap::Stage`). The port fills those five functions with `xfer` calls; nothing else in P1's design
moves, with the one signature change in step 3. It also folds in the P2 critique's corrections 4 (misuse is a failure,
who releases slots), 5 (per-slot lost sides), 6 (the ImageUse values) and 7 (`make_staging` stays for `SV`).

What the lane delivered and what it did not: `xfer` (three rungs, fallback, destroy), the self-test and the decision at
device creation, the bench, the probe and bench step 7 are built and green. No client uses the module yet: the handover
still copies through its own `SB` / `SA`, so on lavapipe `AFR_INIT xfer=hostptr` is logged while frames still go through
memcpy. That is the state this guide ends.

## 0. Before you start

- Build P1 to its commit C4 (transport interface carved out, memcpy body, Stage 2a path on stage 0) and keep its benches
  green. Then do the steps below as one commit, "AFR 2b integration: handover on the transport".
- The oracle: `WDB_AFR_TRANSPORT=memcpy` must reproduce Stage 2a exactly. `tests/unit/test_xfer_record.cpp` already proves
  the memcpy command stream equals Stage 2a's `cmd_copy_out` / `cmd_copy_in` for the ImageUse values of section 2, and
  `pick_staging_type` reproduces 2a's memory types (RADV 5 / 2, lavapipe 0). After the port, AFR bench steps 4-6 must pass
  under `WDB_AFR_TRANSPORT=memcpy` with identical `AFR_STATS` counters, and under the default (hostptr on lavapipe).
- `xfer_internal.h` has `b_release_entry` (a copy of `afr_present.cpp`'s `b_release` taking a prepared entry). Moving both
  into `state.h` (P2 spec 7.5) is optional cleanup; nothing depends on it.

## 1. Data

In `AfrSwap` (P1 2.4):

```cpp
struct Stage { Staging sv; uint32_t last_ring = UINT32_MAX; Slot* last_slot = nullptr; };  // sb, sa go: the channel's slot k
Stage stage[kMaxDepth + 1]; uint32_t nstage = 0, stage_next = 0;
xfer::Channel* ch = nullptr;   // one channel per swapchain, Dir::BtoA, nstage slots; slot k <-> stage k
```

`s.bytes = xfer::slot_bytes(*s.ch)` (equal to 2a's `w * h * layers * texel` for every format 2a accepts: one region,
tightly packed, `xfer_logic.h plan_layout`). `make_staging`, `pick_type` and `cmd_copy_out` stay in `afr_present.cpp`:
`SV` (A's verify buffer) and the verify copy are not transfers (critique 7).

## 2. The ImageUse values (critique 6)

```cpp
constexpr VkAccessFlags kAny = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
// copy-out on B: proxy[img] in PRESENT_SRC_KHR, left in PRESENT_SRC_KHR
xfer::ImageUse out{s.proxy[img], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAny};
// copy-in on A: the swapchain image from UNDEFINED (overwritten whole), left in PRESENT_SRC_KHR
xfer::ImageUse in{s.a_img[img], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAny};
```

The role fixes the rest (`xfer_logic.h`, above `ImageUse`): producer in = ImageUse src -> TRANSFER/TRANSFER_READ, producer
out = TRANSFER/0 -> ImageUse dst, consumer in = ImageUse src -> TRANSFER/TRANSFER_WRITE, consumer out =
TRANSFER/TRANSFER_WRITE -> ImageUse dst. These are exactly 2a's barriers (the golden test checks them).

## 3. The five functions

| P1 seam (`P1-present-thread.md` 7) | Body after the port |
|---|---|
| `const char* transport_make_stages(MDev& md, AfrSwap& s, uint32_t nstage, VkResult* r)` | `xfer::ChannelDesc d; d.shape = {s.format, {w, h, 1}, 1 mip, s.layers, VK_IMAGE_ASPECT_COLOR_BIT}; d.dir = xfer::Dir::BtoA; d.slots = nstage; d.client = "handover"; d.tag = s.app;` then `s.ch = xfer::create(md, d, &step, r)`. Null: return a static `"xfer:<step>"` (make_proxies logs `AFR_SWAPCHAIN ... proxy=fail step=xfer:<step>` and turns AFR off, Internal, as 2a does for a staging failure). Then `SV` per stage under verify with `make_staging` as today. The 2a `Format` check stays in front: it gives the same answer as `xfer::supports` for every format 2a accepts. Caller context: `make_proxies` (app thread, B gated, `BSanctioned` open for B's creates); `create` re-checks `b_usable()` itself and opens its own scope. |
| `void transport_record_out(MDev&, const VkuDeviceDispatchTable& tb, VkCommandBuffer cb, AfrSwap& s, uint32_t img, uint32_t k)` | If slot k is still `Consuming` (its last copy-in was seen finished by P1 1.3 step 3: the stage's `last_ring` entry's `a_fence` signalled), `xfer::release_slot(*s.ch, k)` first. Then `xfer::record_produce(*s.ch, k, tb, cb, qe.family, out)`. **Returns bool now** (critique 4): false = misuse, nothing recorded; the caller treats it as a copy-out record failure (`handover_fail++`, `turn_off(Internal)`, record `Stale`). The family is the B copy-out queue's (`qe.family`: B's family index equals A's). |
| `bool transport_b_to_a(MDev& md, AfrSwap& s, uint32_t k, bool b_usable, uint64_t* copy_ns)` | **Gains a hook parameter**: `bool transport_b_to_a(MDev&, AfrSwap&, uint32_t k, bool b_usable, const xfer::HostHook* hook, uint64_t* copy_ns)`. Body: `if (!b_usable && !xfer::producer_coherent(*s.ch)) return false;` (P1 1.4 step 1: a non-coherent B view that needs a B invalidate is Stale), then `return xfer::host_step(*s.ch, k, hook, copy_ns) == VK_SUCCESS;`. Why the hook: on the shared rungs there is one copy of the bytes, so the DEBUG pixels and the verify compare must read them before the test mark writes into them; 2a's order (pixels, verify, mark) is kept by doing all three inside the hook, which `host_step` calls after its invalidate and before its flush. |
| `void transport_record_in(MDev&, const VkuDeviceDispatchTable& ta, VkCommandBuffer cb, AfrSwap& s, uint32_t img, uint32_t k)` | `xfer::record_consume(*s.ch, k, ta, cb, rec.family, in)`; **returns bool**: false = treat as a failed copy-in (P1 1.4 step 4: `ring.a_stuck`, `turn_off(HandoverFail)`, present waiting for `fwd`). `rec.family` is the family of the queue the copy-in is submitted on. |
| `const uint8_t* transport_b_bytes(AfrSwap& s, uint32_t k)` | `xfer::peek(*s.ch, k)`. Only for readers outside the host step; inside it, use the hook's `bytes` (they are what the consumer reads: memcpy `SA`, hostptr the range, dmabuf the exporter's map). |

The hook (present thread, in `process` step 2; replaces 2a's host-copy block):

```cpp
struct HookCtx { MDev* md; AfrSwap* s; uint32_t k, idx; bool debug, verify; char px0[9], pxc[9]; bool uniform; ... };
void handover_hook(void* c, uint8_t* bytes, VkDeviceSize n) {
    // 1. DEBUG: px0 / pxc / uniform from `bytes` (2a code, unchanged but for the pointer)
    // 2. verify (exec=both): memcmp(stage[k].sv.map, bytes, n), AFR_VERIFY line and counters exactly as 2a
    //    (the A verify fence was waited for before transport_b_to_a, P1 1.4 step 2)
    // 3. WDB_TEST_AFR_MARK: the 32x32 0xFF stamp into `bytes`, layer by layer (2a code)
}
```

`host_step` then flushes the written view when it is not coherent (memcpy: `SA` on A, as 2a). `copy_ns` is the memcpy
time only (about 0 on the shared rungs): `handover_copy_ns` keeps its meaning, `handover_copy_us_avg` drops to ~0 there.

## 4. Slot lifetime (critique 4 and 5)

- P1 guarantees a stage slot is not reused before its copy-in finished (1.3 step 3 waits for the `last_ring` entry's
  `a_fence`). That wait is where the slot is released: `release_slot(k)` at the next `transport_record_out(k)` as in the
  table, or eagerly when the present thread retires the ring entry. A slot used by a copy-in on family X and later
  produced from a present on family Y is covered, because the wait is keyed by the stage (`last_ring` / `last_slot`), not
  by the family (the critique's scenario of section 4 does not arise in P1's design).
- Failure exits, per record and per handed swapchain:
  - B copy-out not submitted (record or submit error, B out of use under the lock): `abort_slot(ch, k, kBusyNone)`.
  - B fence wait timed out or failed (ring entry `Parked`): `abort_slot(ch, k, kBusyB)` (B is out of use by then: `fail_b`
    ran).
  - Host step failed or `Stale` before the copy-in: `abort_slot(ch, k, kBusyNone)` (B finished: its fence was seen).
  - Copy-in submitted but its fence not seen at destroy, or `ring.a_stuck` after a submit: `abort_slot(ch, k, kBusyA)`.
  - Copy-in recorded but not submitted (`a_stuck` from a reset fence): `abort_slot(ch, k, kBusyNone)`.
- `release_swap`: `xfer::destroy(md, s.ch, a_idle ? xfer::kBusyNone : xfer::kBusyA, teardown)` replaces the frees of `sa`
  and `sb`; `s.ch = nullptr`. Lost slots carry their own sides (`Slot::lost_busy`), so an A-busy abort never leaks B's side
  and a B-busy slot goes through `b_release` (deferred until B is idle). `handover_dev_destroy` passes `teardown = true`.

## 5. Logs and statistics

- `AFR_SWAPCHAIN` gains ` xfer=<rung> slots=<n>` after P1's appended fields (`xfer::rung(*s.ch)`, `xfer::slots(*s.ch)`);
  `staging_bytes` becomes `nstage * bytes` on memcpy and `nstage * bytes` of shared memory otherwise (one copy).
- The `AFR_STATS xfer_*` fields (already logged) start counting: `xfer_channels` per swapchain, `xfer_bytes` and
  `xfer_host_us_avg` per handed-over image.
- `AFR_XFER_CHANNEL client=handover` is INFO, one per swapchain.

## 6. Benches to add or switch on at integration

- `test-afr-lavapipe.sh` 7.1 / 7.3: add `AFR_SWAPCHAIN ... xfer=hostptr` (resp. `xfer=dmabuf`), `AFR_STATS xfer_bytes > 0`,
  and `xfer_channels > 0`; 7.2: `xfer_host_us_avg > 0`; 7.5: switch the fail knob from the bench's channel to the handover
  (`WDB_TEST_XFER_FAIL=hostptr:1` without `WDB_TEST_XFER_BENCH`) and assert `AFR_SWAPCHAIN ... xfer=memcpy`,
  `xfer_channel_fail=1`, frames still equal `AFR_EXPECT`.
- `run_stage2.sh`: `smoke_afr_both_<rung>` / `smoke_afr_owner_ab_<rung>` for `hostptr` and `memcpy` (P2 spec 10.4), and the
  existing smoke steps then check `AFR_SWAPCHAIN ... xfer=dmabuf`.
- F14 as ruled (DECISIONS 4): `exec=both` with every knob at its default keeps 2a's pixels, routing and counters; the copies
  now go over the shared rung (O2 of the spec). The byte-for-byte oracle is `WDB_AFR_TRANSPORT=memcpy`.

## 7. Shared-file edits this lane made (for the merge)

`afr.h` (Options fields, `AfrDev::xd`, Stats counters, `xfer_logic.h` include), `afr.cpp` (knob parsing, `xfer::select`
before `AFR_INIT`, `AFR_INIT xfer=`, `AFR_STATS` fields, `xfer::dev_free`), `state.h` (`MDev::ext_foreign`, `families`),
`mirror.h` (`DeviceCreate::ext_foreign`), `device.cpp` (afr-only `VK_EXT_queue_family_foreign`, `families`), `config.cpp`
(five knob rows), `log.cpp` (`AFR_XFER ` / `AFR_XFER_FALLBACK ` cap-exempt), `CMakeLists.txt` (sources, tests, the probe).
All additive.
