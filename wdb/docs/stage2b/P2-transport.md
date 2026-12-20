# P2-transport: the transfer ladder dmabuf > hostptr > memcpy (ARCH D3), build spec

Package spec for Stage 2b, 2026-11-17. It elaborates ARCH.md D3 against the Stage 2a code (`wdb/src/layer/mirror/afr*.{h,cpp}`,
`topology.*`, `memory.cpp`). It assumes AFR.md, DESIGN.md invariants 1-22 and ARCH F10-F14. Names of functions are
given; line numbers are left out (the 2a code is being edited by reviewers).

Short names: **P** = producer device of one transfer, **C** = consumer device. **A** = device 0, **B** = device 1.
"Slot" = one transfer buffer (one image's worth of bytes) of a channel. "Client" = code that uses the transport: the
present handover (package P1, ARCH D2) and dependency transfers (ARCH D8 package).

## 0. Settled facts this spec rests on

| Fact | Source |
|---|---|
| lavapipe 25.0.7 (bench image `wdb-mirror-lavapipe:72f3be6ed2`): `VK_EXT_queue_family_foreign` present; external buffer properties for `TRANSFER_SRC\|TRANSFER_DST`: `DMA_BUF` features `0x4` (import only), `OPAQUE_FD` `0x6` (export + import), `HOST_ALLOCATION` `0x4` (import). Exporting dma-buf memory fails (`VK_ERROR_OUT_OF_DEVICE_MEMORY`). | Measured for this spec: `scratchpad/design2b/exp/p2-transport/xfer.c` |
| On lavapipe, with two `VkDevice`s: hostptr (one anonymous mmap imported on both) and opaque-fd (memory exported by the producer, imported by the consumer) carry an OPTIMAL image both ways (B->A and A->B) with GPU copies only, using the FOREIGN release/acquire protocol of section 5.3; 0 bad bytes over 3 frames each; **0 validation messages** with `VK_LAYER_KHRONOS_validation` (a negative control with a wrong family index produced 40 VUIDs, so the layer was active). | same experiment |
| RADV 26.2.4 on the RX 9070 XT: memory types 0,1 `DL`; 2 `HV\|HC` (GTT write-combined); 3,4 `DL\|HV\|HC` (ReBAR); 5,6 `HV\|HC\|HCached` (GTT cached). Every host-visible type is coherent. `minImportedHostPointerAlignment=4096`. The existing buffer-only dmabuf and hostptr probes pass between two devices on the card. API 1.0 applications (vkcube) get no internal extensions. | `tester-triage/facts.md` sections 2-4 |
| RADV: buffers accept `DMA_BUF` freely; images only with `DRM_FORMAT_MODIFIER` tiling. The host-pointer import's only valid type is the GTT cached one. Export intent must be declared at allocation. Mesa PRIME: linear buffer, non-device-local type, released to FOREIGN. | `research/cross-gpu-transfer.md` 2.2, 2.3, 2.5, 2.6 |
| `decide_host_rung` returns `Shadow` for lavapipe before it looks at a probe; `probe_hostptr` and `probe_dmabuf` are sequential, CPU-only and test memory, not buffers or GPU copies; `alloc_hostptr` / `alloc_dmabuf` take the application's allocate info, return wrapped memory and match memory types by exact flags. | `topology.cpp`, `memory.cpp`; `understand/gap-handover-layer-owned-work-and-transport.md` 6.1-6.2 |

## 1. Scope

This package builds:

1. `xfer`: one interface that moves an image's bytes from one device to the other through a **linear buffer slot**, in
   either direction, over one of three rungs (`dmabuf`, `hostptr`, `memcpy`), with the queue-family ownership
   protocol, memory-type selection, alignment rules, lifetime and invariant-22 handling inside it.
2. The **rung capability**: prerequisites from extensions and external-memory properties, a **functional self-test**
   at device creation (a pattern written through one device is read back through the other, both directions), and the
   decision, stored in `md.report.caps.xfer` (invariant 11).
3. The **run-time fallback**: a channel that cannot be made on the device's current rung demotes the device to the
   next rung, logs it, and retries.
4. The port of the Stage 2a handover's `SB`/`SA` staging to an `xfer` channel (the only mechanical change to a client).
5. Tests: pure unit tests, a recording-table unit test, lavapipe bench step 7, a standalone probe tool, and the
   one-card kit steps including an in-layer transfer benchmark.

Not in this package: the present thread, record queue and slot rotation (P1), what is transferred and when (D8
package), sync_fd (ARCH D10), VRAM peer-to-peer (D10), shared images with DRM modifiers.

## 2. Decisions (where ARCH leaves a choice open)

| # | Decision | Reason |
|---|---|---|
| T1 | The transport moves bytes through **buffers only**: `vkCmdCopyImageToBuffer` on P into a slot, `vkCmdCopyBufferToImage` on C from it. Never an exported image. | RADV refuses `DMA_BUF` on non-modifier images; buffers need no modifier negotiation (research 2.2, 2.5). |
| T2 | **The producer exports** (dmabuf rung). Each channel has a fixed direction, so for B->A, B exports and A imports; for A->B the reverse. | Research 6.1 / Mesa PRIME. The exporter's BO is explicit-sync, so the producer's writes never wait on the consumer's implicit fences. |
| T3 | Exporter memory type: **host-visible, not device-local, preferring `HOST_CACHED`** (RADV type 5). `WDB_TEST_XFER_MEM=wc` prefers a non-cached one (type 2, Mesa PRIME's choice) for the two-card measurement. | The layer reads slot bytes on the CPU (AFR_FRAME pixels at DEBUG, `WDB_AFR_VERIFY`, the test mark, the self-test). Reads through write-combined memory are tens of ms per 1440p frame (research 2.7). GPU DMA into snooped system memory is assumed full rate on Zen; measured on two cards (section 11). |
| T4 | One `VkBuffer` + one `VkDeviceMemory` **per slot per side**, bound at offset 0. A channel has 1-8 slots; the client chooses how many. | Offset 0 removes every offset-alignment rule; slots are independent; a frame-sized slot is far below `maxMemoryAllocationSize`. |
| T5 | **Both shared rungs require `VK_EXT_queue_family_foreign` enabled on A and B**, and always use FOREIGN release/acquire on both sides of every use (section 5.3). Without it the device's rung is `memcpy` (basis `no_foreign`). The extension is added to the device's internal list **only in afr mode**. | FOREIGN is the only ownership family valid between two physical devices (EXTERNAL needs equal UUIDs). Enabling it in mirror mode would change `MIRROR_DEVICE_CREATE internal_added`, breaking F14. |
| T6 | The self-test runs **once per device at device creation**, inside `afr::device_created`, only in afr mode with AFR initially on. Both directions must pass for a rung to be chosen. | No application thread can reach the device's queues before `vkCreateDevice` returns, so layer queue work there cannot race the application (see Objection O3 on invariant 9). Both clients need both directions; the cards are identical. |
| T7 | Self-test order: from the cap downwards (`dmabuf`, `hostptr`), skipping rungs whose prerequisites fail, stopping at the first that passes. `memcpy` is never self-tested (it is the Stage 2a path) and is always available. | A device-creation cost of one or two tiny transfers. |
| T8 | Run-time fallback is **per device and permanent**: a channel creation that fails on rung R (for any reason except "B out of use") demotes the device's live rung to the next one below R, logs `AFR_XFER_FALLBACK`, and retries. Channels already made keep their rung. Transfer-time failures (submit errors, timeouts) are the clients' D1 business, never a demotion. | Mirrors "AFR never comes back on" (F7); a rung that fails once on a driver is not trusted again; existing channels already passed their own creation. |
| T9 | Test-only handle override `WDB_TEST_XFER_HANDLE=opaque_fd`: the dmabuf rung's code runs with `OPAQUE_FD` handles. Honoured only when A and B have equal `deviceUUID` and `driverUUID` (same physical device, e.g. `WDB_TEST_SAME_DEVICE=1`). | It is the only way the bench image can run the export / fd / import / FOREIGN code of the dmabuf rung (lavapipe cannot export dma-bufs); out of spec between two cards, so it is refused there. Not a rung. |
| T10 | Host-pointer ranges are `mmap(MAP_PRIVATE\|MAP_ANONYMOUS\|MAP_NORESERVE)`, aligned to `max(page, minImportedHostPointerAlignment(A), (B))`, zero-filled at creation (pre-faults the pages), `madvise(MADV_DONTFORK)`; no `MADV_NOHUGEPAGE`. | amdgpu userptr requires anonymous memory (research 2.6); a fork (Steam, Proton helpers) must not turn the pinned range copy-on-write under the GPU; the dirty tracker never sees these ranges, so the huge-page opt-out of `alloc_hostptr` does not apply. |
| T11 | The `memcpy` rung records exactly Stage 2a's commands and picks exactly 2a's memory types (producer staging prefers `HOST_CACHED`, consumer staging prefers `HOST_COHERENT`). | `WDB_AFR_TRANSPORT=memcpy` is the byte-for-byte Stage 2a oracle (section 9). |
| T12 | Images only, whole images (every mip, layer and aspect of the shape). Multi-planar formats and `samples > 1` are refused (`xfer::supports` says why). | Handover and D8 transfer whole resources; MSAA images cannot be copied to buffers. |
| T13 | `WDB_AFR_TRANSPORT` and the test knobs are read once in `afr::parse_options` and enter the capability decision as inputs (the precedent is `WDB_TEST_MEM=shadow` entering `decide_host_rung` as `force_shadow`). No other code reads them. | Invariant 11. |

## 3. Files

| File | New / changed | Content |
|---|---|---|
| `src/layer/mirror/xfer_logic.h` | new | Pure: `Rung`/`Handle`/`Dir` enums, knob parsing, `Shape`, `plan_layout`, `supports`, memory-type pick rules, host-pointer length rules, the slot state machine and ownership protocol decisions. No Vulkan calls, no layer state. |
| `src/layer/mirror/xfer.h` | new | The interface clients use (section 5). |
| `src/layer/mirror/xfer.cpp` | new | Channels: create (all three rungs), destroy, record, host step, slot state. |
| `src/layer/mirror/xfer_select.cpp` | new | Prerequisite queries, the self-test runner, the selection, `AFR_XFER*` init lines, `WDB_TEST_XFER_BENCH`. |
| `src/layer/mirror/topology.h/.cpp` | changed | `enum class XferRung` lives here as `xfer::Rung` alias target; `Capabilities::xfer`; `TopologyReport::xfer_basis`, `xfer_dmabuf`, `xfer_hostptr`; pure `decide_xfer_rung` + `xfer_rung_basis`. |
| `src/layer/mirror/device.cpp` | changed | afr mode only: `VK_EXT_queue_family_foreign` in the internal list; `DeviceCreate::ext_foreign`, `MDev::ext_foreign`; the queue-family list for the self-test (`MDev::families`). |
| `src/layer/mirror/state.h` | changed | `ext_foreign`, `families`; `b_release` / `b_release_entry` moved here from `afr_present.cpp` (section 7.3). |
| `src/layer/mirror/afr.h/.cpp` | changed | `Options` fields for the knobs; `AfrDev::xd` (`xfer::Dev*`); `device_created` calls `xfer::select`; `AFR_INIT` and `AFR_STATS` appended fields; `Stats` appended counters. |
| `src/layer/mirror/afr_present.cpp` | changed | `AfrSwap::sb/sa` replaced by one `xfer::Channel*`; `cmd_copy_out`/`cmd_copy_in`/host copy replaced by `xfer::record_produce`/`record_consume`/`host_step` (section 8). |
| `src/common/config.cpp` | changed | Knob rows (section 6). |
| `src/common/log.cpp` | changed | `cap_exempt`: `AFR_XFER ` and `AFR_XFER_FALLBACK ` continue past the log cap. |
| `tests/unit/test_xfer_logic.cpp`, `tests/unit/test_xfer_record.cpp` | new | Section 10.1. |
| `tests/unit/test_topology.cpp` | changed | `decide_xfer_rung` table. |
| `tools/probes/xfer_probe/xfer_probe.c` + `CMakeLists.txt` | new | The experiment of section 0, productised (section 10.2). |
| `scripts/test-afr-lavapipe.sh` | changed | Step 7 (section 10.3). |
| `scripts/run_stage2.sh`, `scripts/package.sh` | changed | Kit steps (section 10.4); package the probe. |
| `docs/AFR.md`, `docs/MIRROR_LOG_FORMAT.md` | changed | Addendum and line formats (written by the docs package from this spec). |

## 4. Data structures

### 4.1 Pure types (`xfer_logic.h`, namespace `wdb::mirror::xfer`)

```cpp
enum class Rung : uint8_t { Dmabuf, Hostptr, Memcpy };          // order = preference; "next" = +1
enum class Handle : uint8_t { DmaBuf, OpaqueFd, Host, None };   // what the shared memory is exchanged as
enum class Dir : uint8_t { BtoA, AtoB };                         // producer -> consumer
enum class Cap : uint8_t { Auto, Dmabuf, Hostptr, Memcpy };     // WDB_AFR_TRANSPORT (Auto == Dmabuf as a ceiling)
enum class ExportMem : uint8_t { Cached, Wc };                  // WDB_TEST_XFER_MEM

inline uint32_t producer(Dir d) { return d == Dir::BtoA ? 1 : 0; }
inline uint32_t consumer(Dir d) { return d == Dir::BtoA ? 0 : 1; }
const char* to_string(Rung); const char* to_string(Handle); const char* to_string(Dir);   // "dmabuf" "hostptr" "memcpy"; "dma_buf" "opaque_fd" "host" "-"; "b2a" "a2b"
std::optional<Cap> parse_cap(std::string_view);                 // auto|dmabuf|hostptr|memcpy, case-insensitive, trimmed
std::optional<Handle> parse_test_handle(std::string_view);      // dma_buf|opaque_fd
std::optional<ExportMem> parse_export_mem(std::string_view);    // cached|wc
struct FailKnob { Rung rung; uint32_t nth; };                    // WDB_TEST_XFER_FAIL=<rung>:<n>, n >= 1
std::optional<FailKnob> parse_fail(std::string_view);
struct BenchKnob { uint32_t n; VkExtent2D ext[4]; };             // WDB_TEST_XFER_BENCH=WxH[,WxH...] (1-4 entries)
std::optional<BenchKnob> parse_bench(std::string_view);

constexpr uint32_t kMaxSlots = 8;
constexpr uint32_t kMaxRegions = 32;

struct Shape {                       // what one slot carries: a whole image
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};             // depth 1 for 2D
    uint32_t mips = 1, layers = 1;
    VkImageAspectFlags aspects = 0;  // COLOR, or DEPTH and/or STENCIL; 0 = derive from the format
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};
struct Layout {
    VkDeviceSize bytes = 0;          // the slot's size
    uint32_t nregions = 0;
    VkBufferImageCopy regions[kMaxRegions];
};
// nullptr and *out filled, or the reason: "format" (undefined, multi-planar, unknown size) | "msaa" | "regions"
// (more than kMaxRegions) | "too_large" (bytes > max_bytes) | "empty".
const char* plan_layout(const Shape& s, VkDeviceSize max_bytes, Layout* out);
inline bool supports(const Shape& s, VkDeviceSize max_bytes, const char** why);  // plan_layout != nullptr
```

`plan_layout` rules (unit-tested, section 10.1): one region per (mip, aspect), each covering all layers
(`imageSubresource.layerCount = layers`), `bufferRowLength = bufferImageHeight = 0` (tightly packed), extent of mip m =
`max(1, e >> m)` per axis. Bytes per texel block from `vk_format_utils.h` (`vkuFormatTexelBlockSize`, block extent via
`vkuFormatTexelBlockExtent`; sizes round up to whole blocks). Depth aspect: 16-bit depth = 2 bytes, 24-bit and 32-bit
depth = 4 bytes (the Vulkan buffer packing for D24), stencil = 1 byte (`vkuFormatDepthSize` / `vkuFormatStencilSize`
for the bit counts). Region offsets are aligned up to `lcm(block_bytes, 4)` (spec: `bufferOffset` a multiple of the
texel block size, and of 4 for depth/stencil). A plain 2D colour swapchain shape gives exactly Stage 2a's single region
`{0, 0, 0, {COLOR, 0, 0, layers}, {0,0,0}, {w, h, 1}}` and `bytes = w*h*layers*texel`.

Memory-type picks (pure, over a `VkPhysicalDeviceMemoryProperties` and an allowed-bits mask; never a type with
`PROTECTED` or `DEVICE_COHERENT_AMD`/`DEVICE_UNCACHED_AMD`; returns `UINT32_MAX` for none):

```cpp
// dmabuf exporter: pass 1 HOST_VISIBLE and not DEVICE_LOCAL, preferring HOST_CACHED (Cached) or not HOST_CACHED (Wc);
// pass 2 (UMA drivers such as lavapipe whose only types are device-local) any HOST_VISIBLE, same preference.
uint32_t pick_export_type(const VkPhysicalDeviceMemoryProperties&, uint32_t bits, ExportMem);
// dmabuf importer: among bits (= GetMemoryFdPropertiesKHR bits & the buffer's bits) the type whose propertyFlags equal
// `want` (the exporter's flags), else the first allowed. OPAQUE_FD: the exporter's index (spec: must match).
uint32_t pick_import_type(const VkPhysicalDeviceMemoryProperties&, uint32_t bits, VkMemoryPropertyFlags want);
// hostptr: bits = host-pointer bits & buffer bits; first HOST_VISIBLE type, preferring HOST_CACHED.
uint32_t pick_hostptr_type(const VkPhysicalDeviceMemoryProperties&, uint32_t bits);
// memcpy: Stage 2a's afr_present.cpp pick_type(need=HOST_VISIBLE, prefer): producer prefer HOST_CACHED,
// consumer prefer HOST_COHERENT.
uint32_t pick_staging_type(const VkPhysicalDeviceMemoryProperties&, uint32_t bits, bool producer_side);
```

Expected results (asserted by unit tests with the facts.md table and a lavapipe table): RADV exporter `Cached` -> 5,
`Wc` -> 2; RADV importer of a type-5 export -> 5 when RADV's fd bits contain it; RADV hostptr -> 5; RADV memcpy
producer -> 5, consumer -> 2 (Stage 2a's choices); lavapipe (one type 0 = `DL|HV|HC|HCached`) -> 0 everywhere.

Host-pointer length:

```cpp
// align = max(page, align_a, align_b); 0 when either device reports 0, a value is not a power of two, or align > 2 MiB.
uint64_t host_align(uint64_t page, uint64_t align_a, uint64_t align_b);
// len = round_up(max(bytes, req_size_p, req_size_c), align); every buffer's requirement alignment must divide 0 (always).
uint64_t host_len(uint64_t bytes, uint64_t req_p, uint64_t req_c, uint64_t align);
```

Slot state machine and ownership protocol (pure, section 5.3):

```cpp
enum class SlotState : uint8_t { Free, Producing, Ready, Consuming, Lost };
struct SlotOwn { bool p_released = false, c_released = false; };   // the side released it to FOREIGN at its last use
// The barriers a recording must emit on side d for a shared rung: acquire first? (only after a release on that side),
// release last? (always). Memcpy: neither.
struct OwnPlan { bool acquire; bool release; };
OwnPlan own_plan(Rung r, const SlotOwn& o, bool producer_side);
// Transition table; false = misuse (counted, the call does nothing).
bool slot_step(SlotState* s, SlotState expect, SlotState next);
```

### 4.2 Capability (`topology.h`)

```cpp
enum class XferRung : uint8_t { Dmabuf, Hostptr, Memcpy };   // xfer::Rung is `using Rung = XferRung;`
struct Capabilities { /* existing fields unchanged */ XferRung xfer = XferRung::Memcpy; };
struct TopologyReport { /* existing */ const char* xfer_basis = "not_requested"; ProbeResult xfer_dmabuf, xfer_hostptr; };

struct XferInput {
    bool afr = false;                 // afr mode and AFR initially on for this device
    bool fns = false;                 // GetPhysicalDeviceExternalBufferProperties on both instances' tables
    bool foreign = false;             // VK_EXT_queue_family_foreign enabled on A and B
    bool ext_dmabuf = false;          // md.ext_dmabuf, plus GetMemoryFdKHR on both and GetMemoryFdPropertiesKHR on both
    bool ext_host = false;            // md.ext_host, plus GetMemoryHostPointerPropertiesEXT on both
    bool dmabuf_props = false;        // the handle (DMA_BUF, or OPAQUE_FD under the test override) EXPORTABLE|IMPORTABLE
                                      // for TRANSFER_SRC|TRANSFER_DST buffers on A and on B, compatibleHandleTypes has it
    bool host_props = false;          // HOST_ALLOCATION IMPORTABLE on A and on B
    uint64_t host_align = 0;          // xfer::host_align(...), 0 = unusable
    bool opaque_requested = false;    // WDB_TEST_XFER_HANDLE=opaque_fd
    bool same_uuid = false;           // deviceUUID and driverUUID equal on A and B
    Cap cap = Cap::Auto;              // WDB_AFR_TRANSPORT
    Tri dmabuf_test = Tri::Unknown;   // self-test outcome; Unknown = not run
    Tri hostptr_test = Tri::Unknown;
};
bool xfer_prereq(const XferInput&, XferRung r, const char** why);   // may this rung be self-tested at all?
XferRung decide_xfer_rung(const XferInput&);
const char* xfer_rung_basis(const XferInput&);
```

`xfer_prereq` reasons, in this order: `not_requested` (!afr), `cap` (rung above the cap), `no_extensions` (!fns, or the
rung's ext flag false: API 1.0 apps land here), `no_foreign`, `opaque_needs_same_device` (opaque requested and
!same_uuid: the dmabuf prerequisite fails), `dmabuf_not_exportable` (!dmabuf_props), `hostptr_not_importable`
(!host_props), `hostptr_align` (host_align == 0).

`decide_xfer_rung`: `!afr` -> Memcpy. Else the highest rung `<= cap` with `xfer_prereq` true and its test `Yes`; else
Memcpy. Basis strings (one word, logged): `not_requested`, `cap_memcpy`, `dmabuf_selftest`, `hostptr_selftest`, and when
falling to memcpy the reason of the highest rung tried: `selftest_failed`, or the prerequisite reason of the highest
rung `<= cap` (`no_extensions`, `no_foreign`, ...). There is **no lavapipe clause** (the `decide_host_rung` lavapipe rule
must not be copied: hostptr is precisely the rung the bench can run).

### 4.3 Run-time state (`xfer.h` / `xfer.cpp`)

```cpp
struct Dev {                                     // per device, AfrDev::xd; made by xfer::select, freed in afr::device_free
    std::atomic<uint8_t> live{0};                // current Rung (<= caps.xfer); only ever increases (demotes)
    Handle handle = Handle::None;                // DmaBuf / OpaqueFd for the dmabuf rung
    ExportMem export_mem = ExportMem::Cached;
    bool dedicated[2] = {};                      // DEDICATED_ONLY for the handle on device d (VkMemoryDedicatedAllocateInfo)
    uint64_t host_align = 0;
    VkDeviceSize max_alloc = 0;                  // min of both devices' maxMemoryAllocationSize (Vulkan 1.1 props), else 1 GiB
    VkPhysicalDeviceMemoryProperties mem[2];     // the real tables (A: instance table, not the budget-scaled view; B: bring.b_mem)
    std::optional<FailKnob> fail;                // WDB_TEST_XFER_FAIL
    std::atomic<uint32_t> creates[3] = {};       // channel creations attempted per rung (the fail knob counts these)
};

struct Side {                                    // one device's view of a slot
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;                      // memcpy: both; dmabuf: producer side only; hostptr: none (see Slot::host)
    uint32_t type = UINT32_MAX;
    bool coherent = true;
};
struct Slot {
    Side side[2];                                // indexed by device (0 = A, 1 = B)
    uint8_t* host = nullptr;                     // hostptr: the mmap range (aligned start)
    void* host_base = nullptr; size_t host_base_len = 0;   // what munmap gets (may start before `host`)
    SlotState state = SlotState::Free;
    SlotOwn own;
    uint64_t uses = 0;
};
struct Channel {
    MDev* md = nullptr;
    Rung rung = Rung::Memcpy;
    Handle handle = Handle::None;
    Dir dir = Dir::BtoA;
    Shape shape;
    Layout layout;
    uint32_t nslots = 0;
    Slot slot[kMaxSlots];
    const char* client = "";                     // "handover" | "dep" | "selftest" | "bench" (static strings)
    uint64_t tag = 0;                            // the client's object for logs (swapchain wrapper, resource)
};
```

Ownership: a `Channel` belongs to exactly one client object (the handover's `AfrSwap`, a D8 per-resource record, the
self-test, the bench) and is destroyed by it. `Dev` belongs to `AfrDev`.

## 5. The interface (`xfer.h`)

### 5.1 Device level

```cpp
// afr::device_created, before AFR_INIT, only when md.afr exists and AFR is initially on. Runs the prerequisite queries
// and the self-test (section 6.2), fills md.report.caps.xfer / xfer_basis / xfer_dmabuf / xfer_hostptr, creates
// md.afr->xd, logs AFR_XFER_SELFTEST lines and one AFR_XFER line, then (WDB_TEST_XFER_BENCH only) the benchmark.
// Never fails the device: on any trouble the rung is memcpy.
void select(MDev& md);
// The device's live rung (what the next create starts from). Memcpy without state.
Rung live(const MDev& md);
```

### 5.2 Channels

```cpp
struct ChannelDesc { Shape shape; Dir dir; uint32_t slots; const char* client; uint64_t tag; };

// Makes the buffers of every slot on both devices, starting at the device's live rung and falling back (T8).
// Caller: any thread, no lock required, md.afr->xd non-null; a B call is made only after md.b_usable() was checked
// (inside BSanctioned). Returns null with *step / *r on failure (also when even memcpy failed). Logs AFR_XFER_CHANNEL.
Channel* create(MDev& md, const ChannelDesc& d, const char** step, VkResult* r);

// Which devices may still access some slot of the channel (the client knows from its fences).
enum Busy : uint8_t { kBusyNone = 0, kBusyA = 1, kBusyB = 2 };
// Destroys the channel. Side d's objects are destroyed only when d is not busy; a busy A side is leaked (WARN
// AFR_XFER_LEAK), a busy B side requires that B is already out of use (the client declared it failed) and goes through
// b_release (deferred until B is idle, invariant 22). `teardown`: device destroy after the B drain (b_release semantics).
// Slots in state Lost count as busy on both sides. Never waits. Frees the Channel struct.
void destroy(MDev& md, Channel* ch, uint8_t busy, bool teardown);

struct ImageUse {
    VkImage image;                  // a real handle on the device the command buffer belongs to
    VkImageLayout before;           // producer: the image's layout now; consumer: may be UNDEFINED (whole image overwritten)
    VkImageLayout after;            // the layout the image is left in
    VkPipelineStageFlags src_stage; // what must finish before the copy (Stage 2a uses ALL_COMMANDS)
    VkAccessFlags src_access;       // Stage 2a: producer MEMORY_WRITE, consumer MEMORY_WRITE
    VkPipelineStageFlags dst_stage; // what waits for the copy afterwards (Stage 2a: ALL_COMMANDS)
    VkAccessFlags dst_access;       // Stage 2a: MEMORY_READ|MEMORY_WRITE
};

// P side: records into `cb` (allocated from a pool of `family` on the producer device; `t` = that device's table, for
// B dtab(&md,1) inside the caller's BSanctioned scope): [acquire slot from FOREIGN] + image barrier before -> TRANSFER_SRC
// + CopyImageToBuffer(all regions) + image barrier TRANSFER_SRC -> after + release slot to FOREIGN (shared rungs) or
// a TRANSFER_WRITE -> HOST_READ buffer barrier (memcpy). Slot Free -> Producing. No Vulkan call other than Cmd*.
void record_produce(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img);

// Host step, after the client saw the producer's submit complete (its fence). Producing -> Ready.
//   1. producer view not coherent: InvalidateMappedMemoryRanges on the producer (B: gated + BSanctioned; skipped when B is
//      out of use, the bytes are then whatever the mapping shows)
//   2. memcpy rung: memcpy(consumer map, producer map, layout.bytes)
//   3. hook(ctx, bytes, n): `bytes` = what the consumer will read (memcpy: consumer map; hostptr: the range; dmabuf: the
//      exporter's mapping); the hook may read and write them (AFR_FRAME pixels, WDB_AFR_VERIFY compare, test mark)
//   4. the written view not coherent: FlushMappedMemoryRanges on the device that maps it
// Returns the host-copy time (step 2) in *copy_ns. VK_SUCCESS, or the first failing call's result (the slot stays Producing).
struct HostHook { void (*fn)(void* ctx, uint8_t* bytes, VkDeviceSize n); void* ctx; };
VkResult host_step(Channel& ch, uint32_t slot, const HostHook* hook, uint64_t* copy_ns);

// C side: [acquire from FOREIGN] + image barrier before -> TRANSFER_DST + CopyBufferToImage(all regions) + image barrier
// TRANSFER_DST -> after + release to FOREIGN (shared rungs; memcpy: nothing around the copy). Ready -> Consuming.
void record_consume(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img);

// After the client saw the consumer's submit complete: Consuming -> Free (the slot may be produced again).
void release_slot(Channel& ch, uint32_t slot);
// A transfer that will not complete normally. busy: who may still touch the slot (kBusyNone: back to Free; else Lost,
// never used again; destroy treats it as busy on both sides).
void abort_slot(Channel& ch, uint32_t slot, uint8_t busy);

// Accessors: rung, bytes per slot, slots, direction; and a const view of the producer-side bytes for debug readers
// outside a host step (nullptr when not host-visible). Reading it while the slot is Producing is the caller's error.
Rung rung(const Channel&); VkDeviceSize slot_bytes(const Channel&); uint32_t slots(const Channel&); Dir dir(const Channel&);
const uint8_t* peek(const Channel&, uint32_t slot);
```

### 5.3 Ownership and barrier protocol (shared rungs)

Per slot and side, `own_plan`:

- Producer recording: `acquire` iff `own.p_released` (the producer released it at its previous use); `release` always.
- Consumer recording: `acquire` always (the producer's release precedes it); `release` always. Its acquire is
  formally the counterpart of the producer's release. The consumer releases at the end so that the consumer's buffer
  object is not owned by it when the producer writes the same memory next time.
- First use of a slot on the producer: no acquire (a resource is owned by the first family that uses it).

Barriers (all `VkBufferMemoryBarrier`, whole slot, `offset 0, size VK_WHOLE_SIZE`):

| Where | srcStage -> dstStage | srcAccess -> dstAccess | src family -> dst family |
|---|---|---|---|
| producer acquire | TOP_OF_PIPE -> TRANSFER | 0 -> TRANSFER_WRITE | FOREIGN -> `family` |
| producer release | TRANSFER -> BOTTOM_OF_PIPE | TRANSFER_WRITE -> 0 | `family` -> FOREIGN |
| consumer acquire | TOP_OF_PIPE -> TRANSFER | 0 -> TRANSFER_READ | FOREIGN -> `family` |
| consumer release | TRANSFER -> BOTTOM_OF_PIPE | 0 -> 0 | `family` -> FOREIGN |
| memcpy producer (Stage 2a `to_host`) | TRANSFER -> HOST | TRANSFER_WRITE -> HOST_READ | IGNORED |

Image barriers stay `VK_QUEUE_FAMILY_IGNORED` (images are never shared). Ordering between the devices is the client's
CPU wait on the producer's fence before `host_step` and its wait on the consumer's fence before `release_slot` (ARCH D2:
no sync_fd). The kernel's implicit dma-buf fence wait on the importer is a backstop only, never relied on.

Memcpy rung records exactly Stage 2a: producer = `cmd_copy_out` (image barrier, copy, image barrier back, `to_host`
barrier), consumer = `cmd_copy_in` (image barrier, copy, image barrier). The image barriers' stages and accesses come from
`ImageUse`, which the handover fills with 2a's values (section 8), so the memcpy stream is byte-identical.

### 5.4 Locking and threading

- `xfer` holds no lock of its own across a driver call. `Dev::live` and the counters are atomics.
- A channel is used by one client object; each slot is used by one transfer at a time. The client provides the
  happens-before between its steps on a slot (P1: its record-queue mutex; D8: its scheduler lock; self-test and bench:
  one thread). `create`/`destroy` of one channel are never concurrent with any other call on it.
- `record_*` need the caller to own `cb`'s pool (external synchronisation) and nothing else.
- `host_step` may run on any thread, including P1's present thread; it makes B calls (invalidate/flush, which are not
  queue operations, so invariant 9 does not apply) gated on `md.b_usable()` inside `BSanctioned`.
- Queue operations are the client's. The self-test and the bench (the only queue users inside `xfer`) take
  `aq_mutex(A queue)` (P1's D1 accessor) then `b_queue_mutex(B queue)`, never the reverse (ARCH D1 lock order).
- Heap: `create` allocates (the `Channel`, Vulkan objects); `record_*`, `host_step`, `release_slot` allocate nothing
  (invariant 10, F9).

## 6. Capability, self-test, knobs, log lines

### 6.1 Device creation changes (`device.cpp`, afr mode only)

- After the `kInternal` loop: `if (v11 && st->afr.requested && both("VK_EXT_queue_family_foreign")) add("VK_EXT_queue_family_foreign");`
  `DeviceCreate::ext_foreign = has_name(out.a_exts, "VK_EXT_queue_family_foreign")`, copied to `MDev::ext_foreign`.
  `MIRROR_DEVICE_CREATE` is unchanged in format; in afr mode its `internal_added` list gains the name (appended last).
- `MDev::families`: the queue families of `a_info.pQueueCreateInfos` (no protected-flag entries), in order. Filled for
  every mirror device (a vector copy, no log change).

### 6.2 `xfer::select(md)` step by step

1. If `!md.afr || !md.afr->on()`: `caps.xfer = Memcpy`, basis `not_requested` (AFR off: `afr_off`), create `xd` with
   `live = Memcpy`, log `AFR_XFER` and return.
2. Gather `XferInput`: function pointers; `ext_foreign`; external buffer properties for usage
   `TRANSFER_SRC|TRANSFER_DST` and the handle (`DMA_BUF`, or `OPAQUE_FD` under the override) and `HOST_ALLOCATION` from
   `GetPhysicalDeviceExternalBufferProperties` on A (`md.inst->inst->table`, `md.phys_a`) and B
   (`md.inst->bring.itab`, `bring.phys`), recording `DEDICATED_ONLY` per device; `minImportedHostPointerAlignment` of
   both (move the `host_align` lambda of `mem_device_created` to a free function `query_host_align(itab, phys)` in
   `memory.h` and use it in both places); `deviceUUID`/`driverUUID` from `VkPhysicalDeviceIDProperties`;
   `maxMemoryAllocationSize` from `VkPhysicalDeviceMaintenance3Properties`.
3. Pick the self-test queue: the first family in `md.families` whose A properties have `GRAPHICS`, `COMPUTE` or
   `TRANSFER`; queue index 0. A: `md.tab[0]->GetDeviceQueue(md.dev[0], f, 0, &qa)` then
   `md.data->set_loader_data(md.dev[0], qa)` (the loader has not set the dispatch word of this handle yet; layers below
   key their maps on it). B: `icd_get_queue(md.icd_b, f, 0)` (prepares the dispatch word; idempotent; `register_queue`
   calls it again later). No family, or `set_loader_data` null: every self-test is skipped with step `no_queue` /
   `no_loader_data_callback`.
4. For `r` in `Dmabuf, Hostptr` while nothing passed: if `xfer_prereq(in, r)` is false, record `skipped` with the
   reason; else run `selftest(md, r)` (6.3), record `Yes`/`No`.
5. `caps.xfer = decide_xfer_rung(in)`, `xfer_basis = xfer_rung_basis(in)`; `xd->live = caps.xfer`; log `AFR_XFER`.
6. `WDB_TEST_XFER_BENCH` set: run the bench (6.5).

### 6.3 Self-test of one rung

Shape `R8G8B8A8_UNORM`, extent 67x33x1, 1 mip, 1 layer (8844 bytes: not a page multiple, odd row length), channel with
2 slots, `client="selftest"`, forced to rung `r` (internal `create_on(md, desc, r, ...)`, no fallback, no fail knob).
Objects (all destroyed at the end, all made through the same helpers the channels use): per device a command pool on
the chosen family (`RESET_COMMAND_BUFFER`), one primary command buffer (A: `set_loader_data`; B:
`prepare_icd_dispatchable`), one fence, one test image (OPTIMAL, `TRANSFER_SRC|TRANSFER_DST`, device-local preferred),
one host-visible pattern buffer (producer side: upload source; consumer side: readback target).

For `dir` in `BtoA, AtoB`, for `slot` in `0, 1`:
1. Fill P's pattern buffer: byte `i` = `(i * 131 + slot * 17 + uint(dir) * 59 + 7) & 0xff`.
2. P records: `CopyBufferToImage(pattern -> test image)` (UNDEFINED -> TRANSFER_DST), barrier to TRANSFER_SRC, then
   `record_produce(slot, ImageUse{before=TRANSFER_SRC_OPTIMAL, after=TRANSFER_SRC_OPTIMAL, TRANSFER/TRANSFER_WRITE ->
   TRANSFER/TRANSFER_READ})`. Submit (B: under `b_queue_mutex`, `b_usable()` re-checked), wait the fence, bounded by
   `kSelftestWaitNs = min(2 s, WDB_WAIT_LIMIT_MS)` in 50 ms slices.
3. `host_step(slot, no hook)`.
4. C records `record_consume(slot, ImageUse{before=UNDEFINED, after=TRANSFER_SRC_OPTIMAL, ...})`, then
   `CopyImageToBuffer(test image -> C's readback buffer)` + TRANSFER_WRITE -> HOST_READ barrier. Submit, wait.
5. Invalidate if not coherent; compare with the pattern; first difference offset on mismatch. `release_slot(slot)`.

Failure handling: the first failing step stops this rung's test. A wait timeout on B calls
`fail_b(md, "afr xfer selftest", "fence:0x..", "selftest_timeout", VK_TIMEOUT, VK_SUCCESS)` (D1: B degrades, AFR turns
off at the next `begin_present`), the slot is `abort_slot(..., kBusyB)` and the B objects go through `b_release`; a
wait timeout on A leaks the A objects (WARN). Any other failure destroys everything directly (nothing is pending).
Total cost on lavapipe and RADV: four transfers of 8.8 KB per rung tested, a few milliseconds.

### 6.4 Knobs (`config.cpp` rows; parsed in `afr::parse_options`, afr mode only; malformed = one WARN, default kept)

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_TRANSPORT` | `auto` | `auto\|dmabuf\|hostptr\|memcpy`: the highest rung the device may use (testing). The rung is still the self-tested capability below it. |
| `WDB_TEST_XFER_HANDLE` | `dma_buf` | testing: `opaque_fd` runs the dmabuf rung with OPAQUE_FD handles; only when A and B are the same physical device (else WARN at selection, dmabuf prerequisite `opaque_needs_same_device`). |
| `WDB_TEST_XFER_MEM` | `cached` | testing: `cached\|wc`: the dmabuf exporter's memory preference (T3). |
| `WDB_TEST_XFER_FAIL` | unset | testing: `<rung>:<n>`: the n-th channel creation on that rung (counted per device, self-test excluded) fails at its import step (dmabuf/hostptr: `VK_ERROR_INVALID_EXTERNAL_HANDLE` before the consumer's import; memcpy: `VK_ERROR_OUT_OF_DEVICE_MEMORY` before the consumer's allocation). |
| `WDB_TEST_XFER_BENCH` | unset | testing: `WxH[,WxH...]` (1-4): after selection, time every rung that passed (plus memcpy) at these extents (6.5). |

`WDB_AFR_HANDOVER` is unchanged (`host` only) and is P1's to retire or redefine.

### 6.5 Bench (`WDB_TEST_XFER_BENCH`)

For each rung in {the selected rung and every lower shared rung whose self-test passed, memcpy}, each extent, formats
`R8G8B8A8_UNORM` and `R16G16B16A16_SFLOAT`, each direction: a 1-slot channel (`client="bench"`), the self-test's
objects at that size, 5 warm-up + 60 measured transfers. Per transfer: `produce_ns` (submit to fence seen), `host_ns`
(host_step), `consume_ns` (submit to fence seen), `total_ns`. One line per combination. The whole bench stops after
30 s (`AFR_XFER_BENCH ... stopped=time`). Images are not rendered (UNDEFINED -> copy): the bench measures the copies.

### 6.6 Log lines (formats; fields are only ever appended)

- `AFR_XFER_SELFTEST dev=D<n> rung=<dmabuf|hostptr> handle=<dma_buf|opaque_fd|host> result=<ok|fail|skipped> reason=<prereq reason|-> step=<step|-> vk=<VkResult> dir=<b2a|a2b|-> slot=<0|1|-> first_diff=<off|-> p_type=<i|-> c_type=<i|-> us=<n>` — INFO (fail: WARN).
  Steps: `no_queue`, `no_loader_data_callback`, `objects`, `channel:<create step>`, `p_record`, `p_submit`, `p_wait`,
  `host_step`, `c_record`, `c_submit`, `c_wait`, `compare`.
- `AFR_XFER dev=D<n> rung=<r> basis=<b> cap=<auto|...> handle=<h> export_mem=<cached|wc> foreign=<0|1> host_align=<n> dmabuf=<ok|fail|skipped> hostptr=<ok|fail|skipped> dedicated=<a><b>` — INFO, cap-exempt.
- `AFR_XFER_CHANNEL dev=D<n> client=<c> tag=0x<h> dir=<b2a|a2b> rung=<r> slots=<n> bytes=<slot bytes> regions=<n> format=<f> extent=<w>x<h>x<d> mips=<m> layers=<l> p_type=<i> c_type=<i> result=<ok|fail> step=<s|-> vk=<r>` — INFO for handover/dep, DEBUG for selftest/bench; fail is WARN.
  Create steps: `shape:<plan reason>`, `p_buffer`, `p_memory_type`, `p_memory`, `p_bind`, `p_map`, `export_fd`,
  `fd_props`, `c_buffer`, `c_memory_type`, `c_import`, `c_bind`, `c_map`, `host_align`, `mmap`, `host_props`,
  `p_import`, `test_fail`, `b_out_of_use`, `host_memory`.
- `AFR_XFER_FALLBACK dev=D<n> from=<r> to=<r> client=<c> step=<s> vk=<r>` — WARN, cap-exempt, once per demotion.
- `AFR_XFER_LEAK dev=D<n> client=<c> side=<A|B> slots=<n> bytes=<n> reason=<busy|range_held>` — WARN.
- `AFR_XFER_MISUSE dev=D<n> client=<c> slot=<i> op=<produce|host|consume|release> state=<s>` — WARN, first 8 per process.
- `AFR_XFER_BENCH dev=D<n> rung=<r> dir=<d> extent=<w>x<h> format=<f> bytes=<n> n=<n> total_p50_us=<n> total_p99_us=<n> produce_p50_us=<n> host_p50_us=<n> consume_p50_us=<n> gbps=<bytes/total_p50, 2 decimals>[ stopped=time]` — INFO.
- `AFR_INIT` appended: ` xfer=<rung>`. `AFR_SWAPCHAIN` appended: ` xfer=<rung> slots=<n>`.
- `AFR_STATS` appended: ` xfer=<live rung> xfer_cap=<caps.xfer> xfer_channels=<n> xfer_channel_fail=<n> xfer_fallbacks=<n> xfer_bytes=<n> xfer_host_us_avg=<n> xfer_misuse=<n>`
  (`xfer_*` counters process-wide in `afr::Stats`, self-test and bench excluded; `xfer_bytes` = bytes of completed host
  steps; `xfer_host_us_avg` = host-step copy time per host step).

## 7. Channel creation, per rung

Common: `plan_layout(shape, xd.max_alloc)`; `nslots` in 1..8; `Dev::creates[rung]++` and the fail knob checked; all
objects of all slots are made before success; any failure rolls back everything made so far (A directly; B inside
`const BSanctioned rollback;` and directly, nothing was ever submitted) and returns the step. B calls only after
`md.b_usable()` (else step `b_out_of_use`, no demotion). Buffers: `size = layout.bytes`,
`usage = TRANSFER_SRC|TRANSFER_DST` (both: the same create info serves either direction), `EXCLUSIVE`; shared rungs
chain `VkExternalMemoryBufferCreateInfo{handle}` on both sides.

### 7.1 memcpy

Per slot: P buffer + memory (`pick_staging_type(mem[P], bits, producer_side=true)`) + bind + map whole;
C buffer + memory (`producer_side=false`) + bind + map whole. Identical to 2a's `make_staging` (move that function into
`xfer.cpp`).

### 7.2 hostptr

Per slot: create P and C buffers, read both requirements; `len = host_len(bytes, reqP.size, reqC.size, xd.host_align)`;
`mmap(len + align - page)` and trim to an `align`-aligned start of `len` bytes (when `align == page`, a plain `mmap(len)`);
`memset(0)`; `madvise(MADV_DONTFORK)` (failure: WARN once, continue). For P then C:
`GetMemoryHostPointerPropertiesEXT(HOST_ALLOCATION, host)` -> bits; type = `pick_hostptr_type(mem[d], bits & req.memoryTypeBits)`;
`AllocateMemory{VkImportMemoryHostPointerInfoEXT{HOST_ALLOCATION, host}, allocationSize = len, type}`; bind at 0.
No `vkMapMemory`: the host view is `host`. Coherence: the imported type must be `HOST_COHERENT` on both devices
(RADV type 5 and lavapipe type 0 are); flushing a host range that is not mapped through Vulkan is not possible, so a
non-coherent hostptr type fails creation with step `host_props` and the ladder falls back.

### 7.3 dmabuf (and the opaque test handle)

Per slot:
1. P buffer; `type = pick_export_type(mem[P], req.memoryTypeBits, xd.export_mem)`;
   `AllocateMemory{VkExportMemoryAllocateInfo{handle}[, VkMemoryDedicatedAllocateInfo{buffer} if dedicated[P]], req.size, type}`;
   bind; `MapMemory` whole (the exporter type is host-visible by construction): the host view.
2. `GetMemoryFdKHR(P, {mem, handle})` -> `fd` (a new fd; ours until the import consumes it).
3. C buffer; DMA_BUF: `GetMemoryFdPropertiesKHR(C, DMA_BUF, fd)` -> bits; type =
   `pick_import_type(mem[C], bits & req.memoryTypeBits, flags of P's type)`. OPAQUE_FD: type = P's index (must match),
   size = P's allocation size (must match).
4. `AllocateMemory{VkImportMemoryFdInfoKHR{handle, fd}[, dedicated], allocationSize = P's allocation size (>= C's req.size, else step c_memory_type), type}`.
   Success: the fd is the driver's. Failure: `close(fd)`. Every other exit after step 2 closes `fd` exactly once.
5. Bind C's buffer at 0. The consumer's import is not mapped.

### 7.4 Run-time fallback (inside `create`)

```
r = live(md)
loop:
  ch = create_on(md, desc, r, &step, &res)          // fail knob checked here
  if ch: counters, AFR_XFER_CHANNEL ok, return ch
  log AFR_XFER_CHANNEL fail; xfer_channel_fail++
  if step == b_out_of_use or r == Memcpy: return null
  next = r + 1; CAS xd.live from r to next (another thread may have demoted already: then read live)
  if this call demoted: AFR_XFER_FALLBACK from=r to=next; xfer_fallbacks++
  r = max(next, live(md))
```

### 7.5 Destroy

Order: every slot's A side, then every slot's B side; within a side the buffer before its memory (b_release runs the
deferred list oldest first).

- A not busy: `DestroyBuffer`, `FreeMemory` (unmaps) directly. A busy: leaked, `AFR_XFER_LEAK side=A`.
- B: through `b_release(md, md.tab[1]->DestroyBuffer, buf, teardown)` then the memory. `b_release` is moved from
  `afr_present.cpp` to `state.h` unchanged, plus `b_release_entry(MDev&, const Deferred&, bool teardown)` taking a
  prepared entry (`b_release` builds its entry with `deferred_destroy` and calls it). B busy while `md.b_usable()`:
  misuse (the client must have failed B first); treated as busy-A-style leak of the B side, `AFR_XFER_LEAK side=B`.
- hostptr range: unmapped only after both imports are freed. When B's memory free is performed now (B healthy or
  settled) and A's import was freed: `munmap` right after. When B's free is deferred: the entry is built with
  `run = &free_import_then_unmap` (a file-local copy of `memory.cpp free_memory_then_unmap`: FreeMemory on B, then
  `munmap(aux[0], aux[1])`), `aux = {host_base, host_base_len}` only if A's import was freed, else `aux = {0,0}` and the
  run skips the unmap (`AFR_XFER_LEAK reason=range_held`). A leaked A side leaks the range.
- dmabuf: each side's memory is freed independently; the kernel keeps the pages until both are gone.

## 8. Port of the Stage 2a handover (the first client)

In `afr_present.cpp` (whoever lands second of P1 and this package merges; the interface does not change):

- `AfrSwap`: `Staging sb, sa` -> `xfer::Channel* ch = nullptr; uint32_t ch_slot = 0;` (`sv` stays: it is A's verify
  buffer, not a transfer). `s->bytes` = `xfer::slot_bytes(*ch)`.
- `make_proxies`: instead of the two `make_staging` calls, `ch = xfer::create(md, {shape(format, extent, 1 mip, layers,
  COLOR), Dir::BtoA, slots, "handover", s->app}, &step, &r)` with `slots = 1` in Stage 2a's blocking handover (P1 sets
  depth + 1). A failure keeps 2a's handling (`AFR_SWAPCHAIN ... proxy=fail step=xfer:<step>`, `turn_off(Internal)`).
  The `Format` check stays where it is; `xfer::supports` gives the same answer for every 2a-accepted format.
- `cmd_copy_out(tb, b_out, proxy, ...)` -> `xfer::record_produce(*ch, slot, tb, b_out, qe.family, ImageUse{proxy,
  PRESENT_SRC_KHR, PRESENT_SRC_KHR, ALL_COMMANDS, MEMORY_WRITE, ALL_COMMANDS, 0})`. (2a's "back" barrier has
  `srcAccess 0`, `dstAccess MEMORY_READ|WRITE`; `ImageUse` carries exactly 2a's values; the unit golden test checks.)
- Host copy block: `xfer::host_step(*ch, slot, &hook, &copy_ns)`; the hook does, in 2a's order, the DEBUG pixel
  readout, the verify compare against `sv` (verify's own A submit and wait stay before the host step, unchanged) and
  the test mark. `uniform` at DEBUG scans every texel as in 2a (the view is cached memory on every rung by default;
under `WDB_TEST_XFER_MEM=wc` the scan is slow and that knob is only for `xfer_bench`, which has no handover).
- `cmd_copy_in(ta, a_in, img, s)` -> `xfer::record_consume(*ch, slot, ta, a_in, qe.family, ImageUse{img, UNDEFINED,
  PRESENT_SRC_KHR, ALL_COMMANDS, MEMORY_WRITE, ALL_COMMANDS, MEMORY_READ|MEMORY_WRITE})`.
- After the copy-in fence is next seen signalled (2a's `wait_a` at the start of the next handover on the family, or the
  destroy wait): `release_slot`. On every 2a failure exit: `abort_slot` with `kBusyB` when B's fence was lost, `kBusyA`
  when A's copy-in may be pending, else `kBusyNone`.
- `release_swap`: `xfer::destroy(md, ch, busy, teardown)` with `busy = (a_idle ? 0 : kBusyA) | (b_fence_lost ? kBusyB : 0)`
  replaces `free_staging_a(sa)` / `free_staging_b(sb)`.
- Statistics: `handover_bytes`, `handover_copy_ns` keep their meaning (`copy_ns` from `host_step`: about 0 on shared rungs).

With `WDB_AFR_TRANSPORT=memcpy` this port must reproduce Stage 2a exactly (section 9).

## 9. What stays the same, and the proof (F1, F14)

| Claim | Mechanism | Proof |
|---|---|---|
| Mirror mode: byte-for-byte Stage 2a (F1, F14) | `xfer::select` is only reached from `afr::device_created` when `md.inst->afr.requested`; `VK_EXT_queue_family_foreign` only added when `st->afr.requested`; `MDev::families` adds no log; nothing else of this package runs in mirror mode. | `test-mirror-lavapipe.sh` passes unchanged; bench 7.8 asserts no `AFR_XFER` line in a mirror run and `MIRROR_DEVICE_CREATE internal_added=` equal to the Stage 2a baseline string. Unit: `decide_xfer_rung({afr=false,...}) == Memcpy, basis not_requested`. |
| afr mode, `WDB_AFR_TRANSPORT=memcpy`: the handover is Stage 2a's | T11: same commands, same memory types, same host copy. | `test_xfer_record.cpp` golden sequence equal to 2a's `cmd_copy_out` / `cmd_copy_in` (recorded from the 2a functions copied into the test as reference); `pick_staging_type` asserts (RADV 5 / 2, lavapipe 0); bench 7.2 runs steps 4-6's assertions under memcpy. |
| afr mode, any rung: the presented pixels are B's frame | the ladder carries bytes exactly (no format conversion) | bench 7.1-7.4 under `exec=both WDB_AFR_VERIFY=1`: `verify_mismatch=0`, `AFR_FRAME` px0/pxc equal `AFR_EXPECT`. |
| Existing `AFR_*`/`MIRROR_*` fields keep their meaning | fields appended only (6.6) | `log2summary.py` and the bench parsers keep working; bench 4.x/5.x/6.x unchanged. |

F14's literal reading for afr mode `exec=both` is discussed in Objection O2.

## 10. Test plan

### 10.1 Unit tests (ctest, step 1 of every bench)

`tests/unit/test_xfer_logic.cpp`:
- `parse_cap/test_handle/export_mem/fail/bench`: every valid spelling (case, spaces), malformed values, `fail` with `n=0`,
  bench with 0 and 5 extents rejected.
- `plan_layout`: B8G8R8A8 2560x1440 -> 1 region, 14,745,600 B; 2560x2 -> 20,480 B (the degenerate xcb extent of
  facts.md); A2R10G10B10 500x500 -> 1,000,000 B; RGBA16F 3840x2160 -> 66,355,200 B; 2 layers -> one region,
  `layerCount 2`, double bytes; 67x33 with 4 mips (sizes 67x33, 33x16, 16x8, 8x4; offsets aligned to 4); BC7 67x33
  (17x9 blocks x 16 B = 2448 B); D32_SFLOAT_S8_UINT 64x64 (depth 16384 B, stencil 4096 B at offset 16384); D24_UNORM_S8
  (4 B depth); R32G32B32_SFLOAT 3x1 mip chain offsets multiples of 12 and 4; refused: G8_B8R8_2PLANE (`format`),
  4 samples (`msaa`), UNDEFINED (`format`), > max (`too_large`), extent 0 (`empty`), 40 mips x 2 aspects (`regions`).
- Picks with the RADV table (types 0-6 of facts.md) and the lavapipe table: the expected indices of section 4.1;
  PROTECTED and DEVICE_COHERENT_AMD never chosen; empty bits -> none.
- `host_align`: (4096, 4096, 4096) -> 4096; (4096, 65536, 4096) -> 65536; (4096, 0, 4096) -> 0; (4096, 12288, 4096) -> 0
  (not a power of two); 4 MiB -> 0. `host_len`: 120000 B at 4096 -> 122880; requirement larger than bytes wins.
- `own_plan` / `slot_step`: first produce (no acquire, release), consume (acquire, release), second produce (acquire,
  release), memcpy (nothing); misuse transitions (consume a Free slot, produce a Ready slot, release a Producing slot)
  return false; Lost is terminal.

`tests/unit/test_topology.cpp` (append): `decide_xfer_rung` / `xfer_rung_basis` / `xfer_prereq` truth table: not afr;
cap memcpy; cap hostptr with dmabuf passing (-> hostptr if hostptr passed, else memcpy `selftest_failed`); no foreign
(-> memcpy `no_foreign` even when both tests would pass); lavapipe-shaped input (dmabuf not exportable, hostptr Yes ->
hostptr `hostptr_selftest`); opaque requested and different UUIDs (dmabuf prereq false `opaque_needs_same_device`);
API 1.0 shape (no fns -> `no_extensions`); both tests No -> `selftest_failed`.

`tests/unit/test_xfer_record.cpp`: a `VkuDeviceDispatchTable` whose `CmdPipelineBarrier`, `CmdCopyImageToBuffer`,
`CmdCopyBufferToImage` append a normalised record (stages, accesses, layouts, families, regions) to a vector; channels
built by a test-only constructor (`xfer::test_channel(Rung, Shape, slots)`, no Vulkan objects). Asserts:
memcpy streams equal the 2a reference streams for the handover's `ImageUse` values; shared-rung streams carry the
barriers of the 5.3 table on first and second use; regions equal `plan_layout`'s.

### 10.2 Standalone probe `tools/probes/xfer_probe`

The experiment `scratchpad/design2b/exp/p2-transport/xfer.c`, productised (C, no layer code): two `VkDevice`s on one
physical device (`--device <i>`; with two physical devices on the two-card rig, `--a <i> --b <j>`), rungs
`dmabuf`, `opaque_fd` (same device only), `hostptr`, both directions, 3 frames, FOREIGN protocol; `--validation`
enables `VK_LAYER_KHRONOS_validation` with a debug messenger that counts messages. Output lines
`XFER_PROBE rung=<r> dir=<d> result=<ok|setup_failed|mismatch> step=<s> vk=<r> bad_bytes=<n>` and
`XFER_PROBE_SUMMARY validation=<0|1> vuids=<n>`. It checks the protocol outside the layer, on lavapipe (bench 7.0) and
on RADV (kit).

### 10.3 Lavapipe bench: `scripts/test-afr-lavapipe.sh` step 7

Environment as `afr_env` (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug`),
scenarios `afr_clear afr_draw afr_inflight`, 30 frames, windowed under xvfb, using the existing `afr_each` / `afr_run`
assertions (AFR_INIT state=on, frames_b > 0, handovers > 0, handover_fail=0, AFR_FRAME = AFR_EXPECT, no MIRROR_LEAK,
b_calls_after_degrade=0) plus:

| Sub | Env | Extra assertions from the layer log |
|---|---|---|
| 7.0 | `xfer_probe` without and with `--validation` | `opaque_fd` and `hostptr` ok both directions; `dmabuf result=setup_failed`; `vuids=0` |
| 7.1 | (default `auto`), owner ab and both+verify | `AFR_XFER rung=hostptr basis=hostptr_selftest dmabuf=skipped hostptr=ok`; one `AFR_XFER_SELFTEST rung=dmabuf result=skipped reason=dmabuf_not_exportable`; `AFR_XFER_SELFTEST rung=hostptr result=ok`; `AFR_SWAPCHAIN ... xfer=hostptr`; `AFR_STATS xfer=hostptr xfer_fallbacks=0 xfer_bytes > 0`; verify_mismatch=0 |
| 7.2 | `WDB_AFR_TRANSPORT=memcpy`, owner ab and both+verify | `AFR_XFER rung=memcpy basis=cap_memcpy`; no `AFR_XFER_SELFTEST ... result=ok`; `xfer_host_us_avg > 0` |
| 7.3 | `WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_HANDLE=opaque_fd`, owner ab and both+verify | `AFR_XFER rung=dmabuf handle=opaque_fd basis=dmabuf_selftest foreign=1`; `AFR_XFER_CHANNEL client=handover rung=dmabuf result=ok` |
| 7.4 | `WDB_AFR_TRANSPORT=dmabuf` (real DMA_BUF), owner ab | `AFR_XFER rung=hostptr` with `dmabuf=skipped` (`dmabuf_not_exportable`): the cap is a ceiling, the ladder continues |
| 7.5 | `WDB_TEST_XFER_FAIL=hostptr:1`, owner ab; and `WDB_TEST_XFER_HANDLE=opaque_fd WDB_AFR_TRANSPORT=dmabuf WDB_TEST_XFER_FAIL=dmabuf:1` | `AFR_XFER_FALLBACK from=hostptr to=memcpy step=test_fail` (resp. `from=dmabuf to=hostptr`); `AFR_SWAPCHAIN ... xfer=memcpy` (resp. `hostptr`); `xfer_fallbacks=1 xfer_channel_fail=1`; frames still equal AFR_EXPECT |
| 7.6 | `WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000` under 7.1's and 7.3's env | 6.1's assertions (AFR_OFF, B degraded, scenario passes on A, `b_calls_after_degrade=0`, within 30 s) plus no `AFR_XFER_LEAK side=A`; the deferred hostptr free runs or is leaked with B without a crash (exit 0, no ASan report in the ASan lane) |
| 7.7 | API 1.0 path: `wdb_smoke --api 1.0` if the smoke tool supports it, else vkcube under xvfb | `AFR_XFER rung=memcpy basis=no_extensions`; handover still works |
| 7.8 | `WDB_MODE=mirror` (afr_clear, mirror env) | no `AFR_XFER` line; `internal_added=` string equal to the 2a value recorded in the script (`VK_KHR_external_memory,...,VK_EXT_external_memory_host` as in `LOG:65` of the gap report) |
| 7.9 | `WDB_TEST_XFER_BENCH=256x256,640x480` | an `AFR_XFER_BENCH` line per (rung in hostptr, memcpy; and dmabuf under opaque in a second run) x 2 formats x 2 dirs x 2 extents; numbers not judged (lavapipe timing says nothing) |

Steps 4, 5 and 6 keep running with the default, which on lavapipe becomes hostptr after commit 4 (section 12); they must
stay green. A dmabuf run with real DMA_BUF handles cannot happen in this image (no udmabuf); 7.3 covers its code with
OPAQUE_FD except `GetMemoryFdPropertiesKHR` and the DMA_BUF handle itself.

### 10.4 One RX 9070 XT (`run_stage2.sh`, two devices on one card, `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`)

New steps (each with its own timeout, results into `summary.txt`):

| Step | What | Must show |
|---|---|---|
| `xfer_probe` (60 s) | `xfer_probe --device <A> --validation` (validation only when installed) | `dmabuf`, `opaque_fd`, `hostptr` ok both directions; `vuids=0` when validation ran |
| `xfer_select` (180 s) | vkcheck under `WDB_MODE=afr` | `AFR_XFER rung=dmabuf basis=dmabuf_selftest handle=dma_buf foreign=1 export_mem=cached host_align=4096 dmabuf=ok`; selftest `dmabuf result=ok` (both dirs, both slots) with a `p_type` whose `MIRROR_ICD_DIAG memtype` flags are host-visible and host-cached, not device-local (RADV 5, NVIDIA 3; judged by flags since 2026-11-18); `c_type` logged; `MIRROR_DEVICE_CREATE internal_added` ends with `VK_EXT_queue_family_foreign` |
| `xfer_bench` (300 s) | vkcheck under afr with `WDB_TEST_XFER_BENCH=2560x1440,3840x2160`, then again with `WDB_TEST_XFER_MEM=wc` | `AFR_XFER_BENCH` lines for dmabuf, hostptr (only if `WDB_AFR_TRANSPORT=hostptr` run below), memcpy; summary table of total_p50_us per rung/format/extent/dir. Expected order: dmabuf ~ hostptr < memcpy by about the memcpy time (research: ~1.5 ms at 1440p 4 B); one card has both copies cross the same x16 PCIe 5.0 link into system RAM, so dmabuf 1440p RGBA8 total in the 0.5-2 ms range |
| `xfer_bench_hostptr` (300 s) | same with `WDB_AFR_TRANSPORT=hostptr` | hostptr selected (`dmabuf=skipped reason=cap`), its bench lines |
| `smoke_afr_both_<rung>` / `smoke_afr_owner_ab_<rung>` (900 s each) for rung in `hostptr`, `memcpy` (the default steps already run dmabuf) | the existing smoke steps with `WDB_AFR_TRANSPORT=<rung>` | `AFR_XFER rung=<rung>`; handovers > 0, handover_fail=0, verify_mismatch=0 (both), `xfer_fallbacks=0` |
| existing steps | default (auto = dmabuf) | `AFR_SWAPCHAIN ... xfer=dmabuf`, verify_mismatch=0, `handover_copy_us_avg` near 0, `handover_us_p50` lower than the 2a kit's run |
| `vkcube_afr` | existing | `AFR_XFER rung=memcpy basis=no_extensions` (API 1.0), still correct |

What one card proves: RADV accepts the buffer export from the cached GTT type, the fd-props import, FOREIGN release /
acquire on both devices, a userptr range imported twice, every rung is pixel-exact against A's own rendering, and the
relative cost of the rungs with real PCIe transfers into system memory.

What one card cannot show (section 11).

## 11. Risks, and what only two cards can show

1. **Same-card dma-buf is not a cross-device import.** On one card both `VkDevice`s share one amdgpu device (one render
   node, libdrm dedup), so importing the exported fd resolves to the same BO; the kernel's cross-device path (dynamic
   attach, importer SG BO, pinning to GTT, `amdgpu_dma_buf.c`) runs only with two cards. Two-card day: `xfer_select`
   must show `topology=TwoCard ... dmabuf=ok` both directions; `xfer_probe --a 0 --b 1`.
2. **Cached vs write-combined exporter type** (T3). Snooped DMA might be slower than USWC for one of the two GPUs.
   Two-card day: `xfer_bench` with `cached` and `wc`; if `wc` is faster by more than 10 % at 1440p, change the default
   (one constant) and make the CPU readers (DEBUG pixels, verify) sample instead of scanning.
3. **Hostptr on two amdgpu devices**: one anonymous range pinned by two devices (two MMU notifier registrations) is
   unproven (gap report 9.6). Two-card day: selftest `hostptr` (force with `WDB_AFR_TRANSPORT=hostptr`).
4. **Link timing.** Two cards at PCIe 5.0 x8 each: planning figure 0.55 ms per pass at 1440p 4 B, about 1.1 ms for the
   two passes of a B->A transfer (research section 5). Gate for the two-card run: dmabuf B->A 1440p RGBA8
   `total_p50_us <= 2500`; above that, check `current_link_width/speed` of both cards and the exporter type.
5. **Self-test in `vkCreateDevice`** adds a few ms and queue work before the application has its queues. A driver that
   misbehaves when a queue is used before `vkGetDeviceQueue` reaches the application would show it here (none known);
   the self-test can then move to the first `vkGetDeviceQueue` of the family (still before the application can submit).
6. **`set_loader_data` on a layer-fetched queue**: the loader sets the same value again on the application's call; if
   a loader ever rejects the second set, the self-test steps would be skipped (`no_loader_data_callback` path) and the
   rung would be memcpy, never a crash.
7. **Memory**: shared rungs pin system memory: `slots x frame bytes` per channel (1440p, 3 slots: 44 MB; 2160p RGBA16F,
   3 slots: 200 MB), plus D8 channels. Counted in `AFR_XFER_CHANNEL bytes`; a GTT allocation failure falls back (T8).
8. **Lavapipe cannot exercise DMA_BUF handles or `GetMemoryFdPropertiesKHR`**; the OPAQUE_FD override covers the rest of
   the dmabuf code. A Mesa >= 26.1 lane with `/dev/udmabuf` would (research 4), not available on Docker Desktop.
9. **Merge with P1**: both edit `afr_present.cpp`. The interface here is fixed; section 8 is mechanical and is done by
   whichever package lands second.
10. **Reviewers editing the 2a code** may move `b_release`, `make_staging`, `pick_type`; this spec names them by
    function, and their moves into `state.h` / `xfer.cpp` are part of commits 2-3.

## 12. Build order (each commit keeps unit tests, the mirror bench and the AFR bench green)

1. `xfer_logic.h` + `test_xfer_logic.cpp`; `XferRung`, `Capabilities::xfer`, `decide_xfer_rung` + topology tests. No
   behaviour change.
2. Knobs (`config.cpp`, `afr::Options`, `parse_options`), `MDev::ext_foreign` / `families`, the afr-only
   `VK_EXT_queue_family_foreign`, `b_release` / `b_release_entry` moved to `state.h`, `query_host_align` moved to
   `memory.h`. `xfer::select` stub: rung memcpy, `AFR_XFER ... basis=not_built` line. Bench 7.8 added (mirror unchanged).
3. `xfer.cpp` with the memcpy rung, `record_*`, `host_step`, slot states, `destroy`; handover ported (section 8);
   `test_xfer_record.cpp` golden test. Steps 4-6 green with identical results (memcpy = 2a).
4. hostptr rung + `xfer_select.cpp` self-test + selection + `AFR_XFER*` lines + `AFR_INIT`/`AFR_SWAPCHAIN`/`AFR_STATS`
   fields. The lavapipe default becomes hostptr; steps 4-6 green; bench 7.1, 7.2, 7.6, 7.7 added.
5. dmabuf rung + opaque override; bench 7.3, 7.4.
6. Run-time fallback + `WDB_TEST_XFER_FAIL`; bench 7.5.
7. `WDB_TEST_XFER_BENCH`; `tools/probes/xfer_probe`; bench 7.0, 7.9; kit steps in `run_stage2.sh`, packaging; docs.

## 13. Interfaces

Offered (to P1, the D8 package, the kit):
- `xfer::create`, `destroy`, `record_produce`, `record_consume`, `host_step` (+`HostHook`), `release_slot`,
  `abort_slot`, `peek`, `rung`, `slot_bytes`, `slots`, `dir`; types `xfer::Shape`, `ImageUse`, `ChannelDesc`, `Busy`,
  `Dir`, `Rung`.
- `xfer::supports(Shape, max_bytes, &why)` and `plan_layout` (D8: which resources a profile rule can transfer, and
  their byte cost for the recon report).
- `xfer::live(md)` and `md.report.caps.xfer` (read-only capability; HUD/recon may show it).
- `b_release` / `b_release_entry` in `state.h`; `query_host_align` in `memory.h`.
- Log lines `AFR_XFER*`, appended `AFR_INIT`/`AFR_SWAPCHAIN`/`AFR_STATS` fields; the kit steps.

Needed:
- From P1 (D1/D2): `std::mutex& aq_mutex(VkQueue a)` exported through `state.h` (the self-test and the bench take it
  around A submits, F10); P1 chooses the handover channel's slot count (D2 depth + 1) and calls `release_slot` once the
  copy-in fence is seen, `abort_slot` on its failure paths, and `destroy` with the right busy mask when draining.
- From the D8 package: the `Shape` of a transferred image, its current and wanted layouts for `ImageUse`, its own command
  buffers, fences and scheduling; `Dir::AtoB` and `Dir::BtoA` channels per resource.
- From the existing code: `fail_b`, `b_queue_mutex`, `b_defer`, `BSanctioned`, `dtab`, `prepare_icd_dispatchable`,
  `icd_get_queue`, `DeviceData::set_loader_data`, `sync::bounded_wait` (all exist, exported through `state.h` /
  `runtime.h` / `icd.h`).

## 14. Objections

- **O1. ARCH D3 names FOREIGN ownership transfers but the layer never enables `VK_EXT_queue_family_foreign`** (it is not
  in `device.cpp kInternal`). Recording `VK_QUEUE_FAMILY_FOREIGN_EXT` without the extension is invalid usage. Resolved
  by T5: the extension is added in afr mode only (adding it in mirror mode would change `MIRROR_DEVICE_CREATE` and break
  F14), and both shared rungs require it.
- **O2. F14 cannot hold literally for afr mode with `exec=both`.** ARCH D3 says the rung is chosen from capabilities,
  "never from a mode knob", so in `exec=both` the handover moves from Stage 2a's memcpy to dmabuf/hostptr (and D2 makes
  its present asynchronous). The pixels, routing and existing counters are the same; the copies, timing and
  `handover_copy_us_avg` are not. This spec reads F14 as "mirror mode byte-for-byte; afr `exec=both` same routing,
  execution and presented pixels", and provides `WDB_AFR_TRANSPORT=memcpy` as the byte-for-byte Stage 2a handover
  oracle (section 9). If the lead designer means F14 literally, `exec=both` must force memcpy, which would leave the
  default verify oracle unable to test the shared rungs.
- **O3. DESIGN invariant 9** ("internal B queue operations only inside the app call holding A's queue sync") does not
  cover the self-test, which submits on B (and A) inside `vkCreateDevice` before the application holds any queue. It is
  safe because no other thread can reach the new device's queues yet, but the invariant text should gain that
  exception, as it has for the idle probe.
- **O4. ARCH D3's "shared buffer in non-device-local memory" leaves the CPU-readable question open**; picking Mesa
  PRIME's write-combined type would make the layer's own CPU readers (AFR_FRAME at DEBUG, `WDB_AFR_VERIFY`, the test
  mark) cost tens of milliseconds per 1440p frame in the one-card kit, which runs at DEBUG. T3 picks the cached
  non-device-local type and leaves `wc` as a measured alternative.
- **O5. DESIGN invariant 12** ("B never writes shared host memory via transfers") reads as forbidding exactly what the
  B->A rungs do. It is about application allocations on the shared host rungs; the transport's slots are layer-owned,
  never wrapped, never visible to the application. The invariant should say so.
- **O6. API 1.0 applications get no transport.** The internal extensions are only added for instance API >= 1.1, so
  vkcube (the kit's present test) always uses memcpy (`basis=no_extensions`). Correct, and the target games are 1.3, but
  the kit's vkcube timing therefore says nothing about the shared rungs.
