# P6: dependency synchronisation and the audit (Stage 2b, ARCH D8): build spec

Package key: `P6-depsync-audit`. Dated 2026-11-17. Base: the Stage 2a snapshot (`wdb/` at the green integration), ARCH.md
D1-D10 / F10-F14, AFR.md A1-A12 / F1-F9 and the addenda, DESIGN.md invariants 1-22. Function names are given; line numbers
are not (other reviewers are editing the files).

This package builds:

1. **Per-image currency tracking**: for every candidate image, which device holds the newest content ("current on device
   d"), the application's logical layout and each device's actual layout, the last writing queue, all derived from the
   commands the layer already sees while device A's half is recorded, applied at submit in submission order.
2. **The profile** (`WDB_AFR_PROFILE=<path>`): a line-based rule file that selects images by debug name, by create
   signature (format, extent, mips, layers, samples, usage, flags), by ordinal, or by "the recon reported it persistent",
   and gives each a policy `transfer | replicate | tolerate | discard` and a write model `when=written | always`.
3. **`transfer` for images**: at the end of the writer's frame the writer copies the image into a transport buffer (D3);
   a layer thread (the *bridge*) waits for that copy on the CPU, does the host step of the rung, and host-signals a
   timeline semaphore on the reader; the reader's first submit of its next frame is preceded by a layer submit that waits
   for that value and copies the buffer into the image, leaving it in the application's layout.
4. **`replicate`** in its cheap form: a render command buffer that writes a replicate image runs on both devices.
5. **The audit** (`WDB_AFR_AUDIT=<n>`): every n-th frame runs on both devices; every candidate image is read back from
   both devices at the start of the frame (after transfers) and at its present, the backbuffer at the present; a worker
   compares, classifies each image (`ok`, `stale_harmless`, `stale_propagated`, `diverged`, `claim_broken`,
   `tolerated`) and prints at exit a per-image summary with a ready-to-paste profile line.
6. **`afr_accum`**, a `wdb_smoke` scenario with a real inter-frame dependency that fails visibly under `exec=owner`
   without a profile and passes with one; a profile tool; the lavapipe bench steps; the one-card steps.

Nothing in this package runs, allocates or logs unless `WDB_AFR_PROFILE` or `WDB_AFR_AUDIT` is set (or D6's recon asks
for image keys, section 13). F1 and F14 are kept by construction and proven by the bench (section 11).

---

## 1. Decisions taken where ARCH.md leaves a choice

| # | Decision | Reason (one sentence) |
|---|---|---|
| P6.1 | Tracking granularity is the **whole image** (all mips, layers and aspects); a write that does not provably cover the whole image is a read-modify-write. | A transfer copies the whole image, so whole-image currency can over-transfer but never under-transfer, and partial-write-on-stale (rule C2) keeps it correct. |
| P6.2 | Currency lives in a per-device **slot table** of `DepImage` records; the image wrapper's `Wrapped::reserved` holds the 15-bit slot index (bit 15 = "created while dep tracking was on"). `Wrapped::ext` of images stays `ImageExt` (memory.cpp). | `reserved` is free for images (only semaphores and fences use it, `wr_bits`), and `ext` already has an owner whose free routine assumes `ImageExt`. |
| P6.3 | Only **candidate images** get a slot: usage contains `COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` or `STORAGE`, or a non-name rule of the profile matches at creation. Swapchain images (and B's proxies) never get a slot: the backbuffer is the handover's and the audit's separate case. | Streamed textures (transfer-destination only) are uploads that run on both devices, and slotting thousands of them would exhaust 32767 slots and waste audit bandwidth. |
| P6.4 | Rules match **first match wins** in file order; a `default` line applies to candidates no rule matched. | Predictable: put specific rules first, as in most rule files. |
| P6.5 | "Persistent according to the recon" is **file data from a previous run** (`recon` lines in the profile, written by `tools/afr_profile.py` from D6's `AFR_DEP` table), never the live classifier of the current run. | A live classifier can change its mind mid-run; a profile must give the same behaviour every run so that the audit result is attributable. |
| P6.6 | Cross-device ordering of a transfer is a **host-signalled timeline semaphore on the reader** (GPU-side wait), signalled by a per-device bridge thread after a bounded CPU wait on the writer's copy-out fence. `WDB_AFR_DEP_WAIT=cpu` replaces the GPU-side wait by a bounded CPU wait inside the reader's submit. No sync_fd (D2, D10). | A CPU wait inside the application's submit blocks its submission thread until the writer's frame ends, which removes AFR's overlap even for late reads; the GPU-side wait keeps the application submitting (see Objection O2). |
| P6.7 | The copy-out is submitted **inside the application's present call** of the writer's frame, on the queue that last wrote the image (A: that queue under `aq_mutex`; B: its B twin under `bq_mutex`), each submit under one queue mutex only, never nested. | The last write's queue orders the copy after the write by submission order plus a leading barrier, also for writes on an async queue; the present call is the end of the frame (A2). |
| P6.8 | The copy-in is a **separate layer submit ("prelude") on the queue of the reader's first submit of the frame**, just before the application's batch, inside `submit_impl` under that queue's mutex. Other queues of the reader join with a barrier-only prelude that waits for the copy-in's own timeline value. | A separate submit needs no editing of the application's `pNext` chain or semaphore arrays; its final barrier orders every later submission on that queue (second synchronisation scope of a pipeline barrier extends over later submissions on the queue). |
| P6.9 | Two transport slots per transferred image (ping-pong); before a copy-out reuses slot i, the last copy-in that read slot i must have completed (its fence; bounded CPU wait in the present call, counted). | With one slot, a writer that does not wait for the reader (the reader only reads the image) can overwrite the slot before a lagging reader copied it in. |
| P6.10 | Per-device actual layouts are tracked (`layout_dev[2]`), not only the logical layout; a copy-out and an audit readback transition from the device's actual layout; a copy-in transitions from `UNDEFINED` and ends in the **logical** layout. | Without D4, or for render-pass implicit transitions that D4 does not replay (Objection O3), the skipping device's layout differs from the logical one, and naming a wrong `oldLayout` corrupts compressed images on RADV. |
| P6.11 | `replicate` is built as a record-time flag `kCbReplicate` on a command buffer that writes a replicate image inside a render scope or by a storage write; such a command buffer runs on both devices. Its precondition ("inputs current on both") is not checked; the audit checks it. | It costs ten lines on top of the existing routing table and is the right policy for cheap producers of persistent state. |
| P6.12 | Audit frames run as `Route::Mirror` (both devices execute everything) and are presented from A (no handover). | A both-executed frame is what makes the two devices' results comparable and it heals staleness; presenting A's own rendering of it changes nothing the user sees. |
| P6.13 | "Equal" = bit-exact by default. `WDB_AFR_AUDIT_DELTA` sets a per-component tolerance in format units (UNORM/SNORM/UINT/SINT 8-bit: integer steps; 16/32-bit SFLOAT: ULPs; everything else: per byte) and `WDB_AFR_AUDIT_PPM` a tolerated fraction of differing texels. Every result reports `diff_texels`, `texels`, `max_delta` so the noise floor is measured, not assumed. | Bit-exactness across two RX 9070 XT is expected but unmeasured; the knobs let the two-card day measure the floor and then set it. |
| P6.14 | The audit set is every slotted image (scope `written`, default) or only profile-matched images (`WDB_AFR_AUDIT_SCOPE=profile`), capped by `WDB_AFR_AUDIT_MAX_MB` per device; within the cap, profile-matched images first, then by ascending size. | A missing dependency is by definition an image the profile does not name, so the audit must look beyond the profile to be diagnostic (Objection O1). |
| P6.15 | Transport channels, audit buffers, command pools and timelines are created **outside** the submit and present paths (at device creation, at image creation, at name time); the present path of an A-owned frame still allocates nothing (F9). | Keeps F9 and invariant 10 true with the knobs set. |
| P6.16 | Buffers are not tracked or transferred in Stage 2b. A `buffer` rule parses, is reported as `unsupported_in_2b` and ignored. | D8 limits transfer to images; buffer ranges need sub-allocation-aware tracking (vkd3d-proton) that is a separate design. |

---

## 2. Knobs

All parsed in `afr.cpp parse_options` (only in afr mode; a malformed value logs one WARN and keeps the default, as the
existing knobs do).

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_PROFILE` | unset | Path of the rule file (section 4). Unset: no dependency tracking, nothing transferred (Stage 2a). Unreadable or `version` wrong: one ERROR `AFR_PROFILE state=error ...`, tracking off. |
| `WDB_AFR_DEP_WAIT` | `gpu` | `gpu`: the reader's prelude waits the bridge timeline on the GPU. `cpu`: the prelude waits it on the CPU (bounded by `WDB_WAIT_LIMIT_MS`) inside the application's submit. |
| `WDB_AFR_AUDIT` | `0` | `n >= 1`: frames `f` with `f >= n && f % n == 0` are audit frames. `1` means every frame (equivalent to `exec=both` plus readback; one WARN). |
| `WDB_AFR_AUDIT_SCOPE` | `written` | `written`: every candidate image (P6.3). `profile`: only images a rule matched. |
| `WDB_AFR_AUDIT_MAX_MB` | `256` | Readback memory per device, both phases together, allocated once at device creation. |
| `WDB_AFR_AUDIT_DELTA` | `0` | Per-component tolerance (P6.13). |
| `WDB_AFR_AUDIT_PPM` | `0` | Tolerated differing texels per million texels of a resource (or the backbuffer). |
| `WDB_AFR_AUDIT_ACTION` | `log` | `log`: report only. `off`: an audit mismatch (not `tolerated`) turns AFR off (`AFR_OFF reason=audit_mismatch`). |
| `WDB_TEST_DEP` | unset | Testing only, comma list: `skip_copyin` (the prelude does the barriers but not the copy, the tracker still claims the image current), `fail_bridge` (the bridge treats the first transfer job as timed out), `bridge_delay_ms=<n>` (the bridge sleeps n ms before signalling). |

`InstanceState::afr` (`afr::Options`) gains: `std::shared_ptr<const dep::Profile> profile; std::string profile_path;
dep::WaitMode dep_wait; uint32_t audit_every; bool audit_scope_profile; uint32_t audit_max_mb; uint32_t audit_delta;
uint32_t audit_ppm; bool audit_action_off; dep::TestFlags dep_test;`. The profile file is read and parsed once, at
instance creation (`parse_options`); its result is shared by every device of the instance.

`exec=both`: transfers are never needed (every device executes everything) so the transfer machinery stays off, but
tracking and the audit run (the audit then measures the noise floor). Mirror mode: none of this exists (no AFR state).

---

## 3. Data structures

### 3.1 Pure logic: `src/layer/mirror/afr_dep_logic.h` (new, no Vulkan calls, no layer state; unit-tested)

```cpp
namespace wdb::mirror::afr::dep {
enum class Policy : uint8_t { None, Transfer, Replicate, Tolerate, Discard };
enum class When : uint8_t { Written, Always };
enum class WaitMode : uint8_t { Gpu, Cpu };
inline constexpr uint8_t kDevA = 1, kDevB = 2, kDevBoth = 3;

struct ImageDesc {            // the application's VkImageCreateInfo, before the layer's usage additions
    uint32_t type, format, w, h, d, mips, layers, samples, usage, flags, tiling, sharing;
};
// "2d:R16G16B16A16_SFLOAT:1707x960x1:m1:l1:s1:u0x97:f0x0:t0". fmt_name: the VkFormat name without "VK_FORMAT_"
// (gen::enum_name_VkFormat), or the decimal value when unknown. Stable across runs and builds of the layer.
std::string image_sig(const ImageDesc&, const char* fmt_name);

struct Selector {
    std::string name_glob;      // fnmatch, case-sensitive; empty = any (and "has a name" is not required)
    std::string sig_glob;       // fnmatch over image_sig
    std::string format;         // exact format name without VK_FORMAT_, or empty
    int64_t ord = -1;           // -1 = any
    uint32_t w = 0, h = 0, d = 0, mips = 0, layers = 0, samples = 0;   // 0 = any
    uint32_t usage_has = 0;     // every bit must be present
    enum class Recon : uint8_t { Off, Persistent, Unknown, Any } recon = Recon::Off;
    bool name_only() const;     // only name_glob set: cannot decide before the image has a name
};
struct Rule { Selector sel; Policy policy = Policy::None; When when = When::Written; uint32_t line = 0; };
struct ReconEntry {           // one "recon" line: an image a previous run's recon table reported
    std::string sig, name; int64_t ord = -1; uint64_t bytes = 0;
    enum class Class : uint8_t { Persistent, Unknown, Transient } cls = Class::Persistent; uint32_t line = 0;
};
struct Profile {
    uint32_t version = 0;
    std::vector<Rule> rules;
    std::vector<ReconEntry> recon;
    std::optional<Rule> def;          // "default" line
    std::vector<std::string> errors;  // "line <n>: <reason>: <text>" (each line also skipped)
    bool fatal = false;               // missing / unsupported version, file too big: the whole profile is ignored
    bool has_name_rules = false, has_transfer = false;
};
Profile parse_profile(std::string_view text);

struct Match { int32_t rule = -1; /* -2 = default */ Policy policy = Policy::None; When when = When::Written; int32_t recon = -1; };
Match match_image(const Profile&, const ImageDesc&, std::string_view sig, uint32_t ord, std::string_view name);

// Currency (section 5.3). cur / exec are kDev* masks.
struct WriteResult { uint8_t cur; bool diverged; bool partial_on_stale; };
WriteResult apply_write(uint8_t cur, uint8_t exec, bool full);   // rule C1/C2
uint8_t apply_discard(uint8_t cur, uint8_t exec);                 // rule C3
// End-of-frame decision (section 6.1).
struct SchedIn { uint8_t cur; uint8_t owner_dev; uint8_t next_exec; Policy policy; When when; bool copyable; bool owner_rendered; };
struct SchedOut { enum Kind : uint8_t { None, Transfer, Diverged, Uncopyable } kind = None; uint8_t to = 0; uint8_t cur_after_always = 0; };
SchedOut decide(const SchedIn&);
bool is_audit_frame(uint64_t f, uint32_t every);  // every > 0 && f >= every && f % every == 0

// Copy plans and coverage.
struct CopyPlan { std::vector<VkBufferImageCopy> regions; uint64_t bytes = 0; const char* refuse = nullptr; };
CopyPlan plan_copy(const ImageDesc&);          // per aspect, per mip, all layers in one region; offsets 16-aligned
bool covers_image(const ImageDesc&, const VkImageSubresourceRange&);
bool covers_image(const ImageDesc&, const VkImageSubresourceLayers*, const VkOffset3D*, const VkExtent3D*, uint32_t n);
bool render_area_covers(const ImageDesc&, uint32_t base_mip, uint32_t mip_count, uint32_t base_layer, uint32_t layer_count, const VkRect2D&, uint32_t render_layers);

// Audit comparison (section 9.4).
struct CmpFormat { enum Kind : uint8_t { Bytes, U8, F16, F32 } kind = Bytes; uint32_t texel_bytes = 1; };
CmpFormat cmp_format(VkFormat, VkImageAspectFlagBits);
struct CmpResult { uint64_t texels = 0, diff_texels = 0, max_delta = 0, first_diff = UINT64_MAX; };
CmpResult compare(const uint8_t* a, const uint8_t* b, uint64_t bytes, CmpFormat, uint64_t delta_tol);
bool within_tolerance(const CmpResult&, uint32_t ppm);
enum class Eq : uint8_t { Skip, Equal, Within, Differ };
enum class AuditClass : uint8_t { Ok, StaleHarmless, StalePropagated, Diverged, ClaimBroken, Tolerated, Skipped };
AuditClass classify(Policy, Eq pre, Eq post, bool claimed_both);
struct AuditAgg { uint32_t audits, ok, stale_harmless, stale_propagated, diverged, claim_broken, tolerated, skipped; };
const char* suggest(Policy, When, const AuditAgg&);   // "transfer" | "transfer_always" | "discard" | "keep" | "victim" | "-"

// Containers used by afr_dep.cpp, pure so they are unit-tested.
template <class T> class SlotTable;   // 128 chunks x 256 entries, chunk pointers never move; index 1..32767; free list; per-slot generation
template <class T, size_t N> class JobRing;  // fixed ring, push fails when full
}  // namespace wdb::mirror::afr::dep
```

### 3.2 Runtime state: `src/layer/mirror/afr_dep.h` / `afr_dep.cpp` (new) and `afr_audit.cpp` (new)

```cpp
namespace wdb::mirror::afr::dep {
struct DepImage {                       // one per slot; owned by DepDev::slots; fields after "tracker" guarded by DepDev::mu
    Wrapped* img = nullptr;             // the application's VkImage wrapper
    uint16_t slot = 0, gen = 0;
    ImageDesc desc; VkImageAspectFlags aspects = 0;
    std::string sig; uint32_t ord = 0; char name[64] = {};
    int32_t rule = -1, recon = -1;
    std::atomic<uint8_t> policy{0};     // Policy; read relaxed by the record-time hooks (replicate)
    When when = When::Written;
    bool copyable = false; const char* not_copyable = "-";   // multisample | multiplane | usage | format | linear | too_big
    CopyPlan plan;                       // precomputed regions and bytes
    // tracker
    VkImageLayout layout_log = VK_IMAGE_LAYOUT_UNDEFINED;  // the application's layout after the last submitted command buffer
    VkImageLayout layout_dev[2] = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
    bool mixed_dev[2] = {false, false};  // a partial barrier moved part of it elsewhere: no copy, no audit readback
    uint8_t cur = kDevBoth;              // devices holding the newest content
    uint64_t ver = 0;                    // bumped on every applied write
    uint64_t write_frame = 0; uint8_t wrote_in_frame = 0;  // kDev* mask of devices that applied a write in the frame being built
    uint32_t last_family = UINT32_MAX; VkQueue last_q = VK_NULL_HANDLE;  // A handle of the queue of the last applied write
    // transfer
    xport::Channel* ch = nullptr;        // D3 channel, 2 slots of plan.bytes, created when policy becomes Transfer
    uint8_t next_slot = 0;
    struct SlotUse { VkFence in_fence = VK_NULL_HANDLE; uint8_t in_dev = 0; } use[2];  // last copy-in that read slot i
    struct Pending { bool valid = false; uint8_t from = 0, slot = 0; uint64_t v = 0, frame = 0, job = 0; } pending_in[2];  // per reader device
    VkFence out_fence[2] = {};           // last copy-out fence per device (destroy waits for it)
    // statistics
    uint64_t transfers = 0, bytes_moved = 0, stall_ns = 0, writes = 0, possible_writes = 0, skips = 0;
    AuditAgg audit{}; uint8_t last_class = 0;
};

struct DepLog {                         // CbEntry::dep: what A's recording did to slotted images, applied at every submit
    std::vector<DepEv> ev;              // cleared (capacity kept) at vkBeginCommandBuffer / reset
    uint8_t in_render = 0;              // inside a render scope (begin rendering / render pass) while recording
    uint8_t replicate = 0;
};
struct DepEv {                          // 12 bytes
    uint16_t slot, gen;
    uint8_t kind;                       // kEvLayout | kEvWrite | kEvDiscard | kEvPossibleWrite
    uint8_t flags;                      // kFull 1, kRender 2 (only in the full variant), kWhole 4 (layout covers the image), kHasSrc 8
    uint16_t src_slot;                  // copy / blit / resolve source when it is slotted (kHasSrc)
    uint32_t layout;                    // kEvLayout: the new layout
};

struct DepDev {                         // AfrDev::dep; null when neither a profile nor an audit is configured
    std::mutex mu;                      // "dep_mu": slot records' tracker/transfer fields, pending jobs, joins. Innermost lock.
    std::shared_ptr<const Profile> profile;
    bool tracking = false, transfers = false;   // transfers: tracking && exec=owner && timelines && channels possible
    const char* off_reason = "-";
    SlotTable<DepImage> slots;
    std::unordered_map<std::string, uint32_t> next_ord;   // signature -> next ordinal (every vkCreateImage, candidate or not)
    VkSemaphore t_bridge[2] = {}, t_in[2] = {};           // timelines per device, layer-owned, never wrapped
    uint64_t v_bridge[2] = {}, v_in[2] = {};              // last assigned values
    struct QJoin { VkQueue a; uint64_t joined[2]; uint64_t first_frame[2]; };  // per QueueEntry, index-aligned with MDev::queues
    std::vector<QJoin> joins;
    struct Pool { uint32_t family; std::mutex mu; VkCommandPool pool; VkCommandBuffer cb[8]; VkFence fence[8]; uint8_t next; VkCommandBuffer join_cb; };
    std::vector<Pool> pools[2];         // per device, per queue family of the device create info
    Bridge* bridge = nullptr;           // thread + JobRing<BridgeJob, 64>
    Audit* audit = nullptr;             // afr_audit.cpp
    DepStats st;                        // section 10
};
}
```

`afr::AfrDev` gains `dep::DepDev* dep = nullptr;` and `std::atomic<uint8_t> audit_now{0};` (the frame being built is an
audit frame). `CbEntry` (state.h) gains `dep::DepLog* dep = nullptr;` (allocated on the first event, freed with the
entry). `MDev` gains `bool app_timeline = false; std::vector<uint32_t> app_families;` (set by `prepare_device_create`
next to `app_bda`, from `VkPhysicalDeviceVulkan12Features::timelineSemaphore` or
`VkPhysicalDeviceTimelineSemaphoreFeatures::timelineSemaphore`, and the create info's queue families).

Ownership: `DepDev`, `DepImage`, the timelines, pools and channels belong to the device and are destroyed in
`dep::device_destroying` (B objects through `b_defer`, invariant 22). `DepLog` belongs to the command buffer entry.

Wrapper bits: for `VkImage` wrappers `reserved = 0x8000 | slot` (0 = no slot). For `VkImageView` wrappers made while
tracking is on: `ext` = the image wrapper (the same meaning `inherit_upload_flag` already gives it; not owned) and
`reserved` bit 0 = the view covers every mip and layer of its image. `VkRenderPass` wrappers get `ext` = a `DepRpInfo`
(attachment count, per attachment `loadOp`, `stencilLoadOp`, `initialLayout`, `finalLayout`), freed by
`wrapped_ext_free` (new case). Framebuffers keep `FbExt` (memory.cpp), which gains `std::vector<Wrapped*> all_views`
filled for every non-imageless framebuffer made while tracking is on (`fbext_get_or_make` in memory.cpp is used by both
the upload path and this one).

### 3.3 New `afr_logic.h` items

- `inline constexpr uint8_t kCbReplicate = 8;` and `cb_runs_on`: `frame_work = (f & kCbRender) && !(f & (kCbBoth | kCbReplicate))`.
  The table for every flag combination without bit 8 is unchanged (unit test).
- `OffReason` gains, appended before `kCount`: `DepTransfer` (`"dep_transfer"`), `AuditMismatch` (`"audit_mismatch"`).
- `route_for` gains a parameter `bool audit_frame` (true -> `Route::Mirror`); `route_now` passes `afr->audit_now`.

---

## 4. The profile file

### 4.1 Grammar

UTF-8 text, at most 1 MiB, lines separated by `\n` (a trailing `\r` is stripped). Tokens are separated by spaces or
tabs; a value may be double-quoted (`name="my rt"`, `\"` and `\\` escapes). `#` starts a comment outside quotes.

```
version 1                                   # required, first non-comment line; any other value is fatal
image  <selector>... <action>...            # a rule; at least one selector and a policy
buffer <anything>                           # accepted, reported unsupported_in_2b, ignored (P6.16)
default <action>...                         # at most one; applies to candidates no rule matched
recon  sig=<sig> ord=<n|*> [name="<n>"] [bytes=<n>] class=<persistent|unknown|transient>
selector := name=<glob> | sig=<glob> | ord=<n|*> | format=<NAME|*> | extent=<W>x<H>[x<D>] (each part a number or *)
          | mips=<n> | layers=<n> | samples=<n> | usage_has=<flag>[,<flag>...] | recon=<persistent|unknown|any>
flag     := transfer_src transfer_dst sampled storage color_attachment depth_stencil_attachment input_attachment
action   := policy=<transfer|replicate|tolerate|discard> | when=<written|always>
```

All selectors of a rule must hold. `recon=persistent` holds for an image that a `recon` line of class `persistent`
matches; `unknown` for class `unknown`; `any` for both. A `recon` line matches an image when the signature is equal
and either the line has a non-empty name equal to the image's name, or the line has no name and `ord` is `*` or equal.
`when` defaults to `written`. Error handling: an unknown directive, key or value, a rule without selector or policy,
a duplicate `default`, a malformed number: the line is skipped and one `AFR_PROFILE_ERROR` WARN is logged. Missing or
wrong `version`, a file over 1 MiB, more than 4096 rules or 65535 recon lines: `fatal`, the profile is ignored.

### 4.2 Matching and when it happens

- `vkCreateImage` (memory.cpp `hw_vkCreateImage`, after A's and B's creates succeeded): `dep::image_created(md, w, ci)`
  computes `ImageDesc`, `sig`, `ord = next_ord[sig]++` (counted for every image created while tracking is on, so
  ordinals do not depend on which images are candidates), and decides candidacy (P6.3, plus "a rule whose selectors
  other than `name=` all hold"). A candidate gets a slot and is matched with `name=""`.
- `vkSetDebugUtilsObjectNameEXT` / `vkDebugMarkerSetObjectNameEXT` on an image (objects.cpp, next to `mem_note_name`):
  `dep::note_name(md, w, name)` stores the name (63 bytes, truncated) and re-matches. A non-candidate that a rule now
  matches by name is **not** promoted (it has no slot and no added usage); this is counted (`name_too_late`) and logged
  once per image at INFO, so the user learns to add a signature selector.
- A changed match applies from the next submit; a policy that becomes `transfer` creates the channel there and then
  (name time is outside the submit and present paths). The image's currency is kept.
- Every match logs once (INFO, at most 512 lines per device, then one line `AFR_DEP_MATCH ... suppressed=<n>` at exit):
  `AFR_DEP_MATCH dev=D<n> img=0x<wrapper> rule=<line|default|none> policy=<p> when=<w> sig=<sig> ord=<n> name="<n>"
  bytes=<b> copyable=<0|1> why_not=<reason|-> sharing=<exclusive|concurrent> recon=<line|->`.
- At device destroy, every `recon` line and every rule that never matched an image: `AFR_PROFILE_UNMATCHED line=<n>
  text="<line>"` (INFO). An unmatched `recon` line with an `ord` is the sign that ordinals drifted between runs: use
  `ord=*` or a name.

### 4.3 How a file written from one run is matched in the next run

1. Run with `WDB_AFR_REPORT=1` (D6) and/or `WDB_AFR_AUDIT=<n>`. D6 prints its exit table as `AFR_DEP kind=image ...`
   lines carrying `sig=` and `ord=` produced by this package's `dep::image_key()` (section 13), so both runs compute keys
   the same way. The audit prints `AFR_PROFILE_SUGGEST` lines (section 9.6).
2. `tools/afr_profile.py make --log <layer.log> [--profile <old>] --out <new>` writes `version 1`, the old rules
   unchanged, then for every `AFR_PROFILE_SUGGEST` a rule (as a comment block naming the audit counts), then every
   `AFR_DEP kind=image` line as a `recon` line, then `image recon=persistent policy=transfer` if the old profile has no
   `recon=` rule (the user edits from there). `tools/afr_profile.py check --profile <p>` parses with the same grammar
   (a Python mirror of `parse_profile`, kept in sync by `tests/tools/test_afr_profile.py`, which runs both parsers over
   the same fixtures through a tiny `wdb_profile_check` test binary built from `afr_dep_logic.h`).
3. Next run: signatures are equal when the game build, resolution and settings are equal (they encode format, extent and
   usage); ordinals are equal when the game creates its candidate-signature images in the same order (true for render
   targets created at start-up or on a resolution change; not guaranteed under asynchronous creation).
   `AFR_PROFILE_UNMATCHED` and the audit show when they are not.

Example, as used by the bench:

```
version 1
# wdb_smoke afr_accum: the accumulation history, by name and by signature
image name=wdb_smoke.afr_accum.history policy=transfer
image sig=2d:B8G8R8A8_UNORM:*:m1:l1:s1:u0x13:f0x0:t0 ord=0 policy=transfer
image name=wdb_smoke.afr_accum.transient policy=discard
default policy=tolerate
```

---

## 5. Tracking

### 5.1 Image creation: usage and memory requirements

`dep::edit_image_ci(md, const VkImageCreateInfo* app, VkImageCreateInfo* out, UnwrapCtx&)` (called by
`hw_vkCreateImage` before the per-device create infos are built, and by `hw_vkGetDeviceImageMemoryRequirements{,KHR}`
on the create info inside `VkDeviceImageMemoryRequirements` before it is forwarded to A): when tracking is on and the
image is a candidate by its create info (P6.3 or a non-name rule match), add `TRANSFER_SRC | TRANSFER_DST` to `usage`
(and to `VkImageStencilUsageCreateInfo::stencilUsage` when chained) if the format has `TRANSFER_SRC_BIT` and
`TRANSFER_DST_BIT` in A's format features for the tiling and `vkGetPhysicalDeviceImageFormatProperties2` succeeds for
the edited info (result cached per (format, type, tiling, usage, flags) in `DepDev`); otherwise leave it and the image
becomes `copyable=false why_not=usage`. The same edit must be applied in both places, or an application that sizes its
memory with `vkGetDeviceImageMemoryRequirements` (vkd3d-proton places resources this way) binds a larger image into a
smaller range. `ImageDesc::usage` keeps the application's usage, so signatures do not depend on the layer.

Not copyable (`copyable=false`, never transferred, audit `skip`): samples > 1 (`multisample`), multi-planar formats
(`multiplane`), formats without a texel size in `vk_format_utils.h` (`format`), `LINEAR` tiling (`linear`; the
dma-buf rung makes linear images special), plan bytes above 1 GiB (`too_big`). `VK_IMAGE_TYPE_3D` and arrays are
copyable.

### 5.2 Record-time events (device A's pass only)

New codegen directives (codegen/mirror.py, mirror_overrides.txt):

```
#   dep <cmd> <hook>         A's pass, after the unwrap validated the handles, when dep_hooks_on():
#                            <hook>(CbState* st, <the command's parameters>). Declared in mirror_cmds.h like post_create.
#   pre_destroy <cmd> <hook> hand-written hook called with the command's parameters before the B and A destroys.
dep vkCmdPipelineBarrier dep_barrier
dep vkCmdPipelineBarrier2{,KHR} dep_barrier2
dep vkCmdWaitEvents dep_wait_events
dep vkCmdWaitEvents2{,KHR} dep_wait_events2
dep vkCmdCopyImage dep_copy_image
dep vkCmdCopyImage2{,KHR} dep_copy_image2
dep vkCmdCopyBufferToImage dep_copy_b2i
dep vkCmdCopyBufferToImage2{,KHR} dep_copy_b2i2
dep vkCmdBlitImage dep_blit
dep vkCmdBlitImage2{,KHR} dep_blit2
dep vkCmdResolveImage dep_resolve
dep vkCmdResolveImage2{,KHR} dep_resolve2
dep vkCmdClearColorImage dep_clear_color
dep vkCmdClearDepthStencilImage dep_clear_ds
dep vkCmdBeginRendering{,KHR} dep_begin_rendering
dep vkCmdEndRendering{,KHR} dep_end_rendering
dep vkCmdBeginRenderPass dep_begin_render_pass
dep vkCmdBeginRenderPass2{,KHR} dep_begin_render_pass2
dep vkCmdEndRenderPass dep_end_render_pass
dep vkCmdEndRenderPass2{,KHR} dep_end_render_pass2
dep vkCmdExecuteCommands dep_execute_commands
pre_destroy vkDestroyImage dep_pre_destroy_image
post_create vkCreateImageView dep_on_create_image_view
post_create vkCreateFramebuffer dep_on_create_framebuffer
post_create vkCreateRenderPass dep_on_create_render_pass
post_create vkCreateRenderPass2{,KHR} dep_on_create_render_pass2
```

Emitted line: `if (wd_d == 0 && dep_hooks_on()) dep_xxx(wd_st, <params>);` where `dep_hooks_on()` is
`g_dep_hooks.load(relaxed)` (runtime.h, a process-wide `std::atomic<bool>` set once by `dep::device_created` when any
device tracks, never cleared). A glob matching nothing is a codegen error, as for the other directives.

Each hook resolves an image wrapper to its slot with one atomic load of `reserved`; an image without a slot costs that
load and nothing else. Events are appended to the command buffer's `DepLog` (no lock: the command buffer is externally
synchronised). What each hook appends:

| Source | Event |
|---|---|
| Image barrier (`VkImageMemoryBarrier{,2}`, also inside `WaitEvents`) | `kEvLayout` with `newLayout`, `kWhole` when `covers_image(range)`; plus `kEvDiscard` (whole only) when `oldLayout == UNDEFINED`; plus `kEvPossibleWrite` when the image has `STORAGE` usage and (`oldLayout == GENERAL` or `srcAccessMask` has `SHADER_WRITE`, `SHADER_STORAGE_WRITE` or `MEMORY_WRITE`). A barrier that is a queue-family release only (src family != dst family, recorded on the releasing side) records the layout and nothing else. Class: barrier events carry no `kRender` (they are in D4's xfer variant); `kEvPossibleWrite` carries `kRender` (the dispatch before it is not). |
| Copy / blit / resolve into an image, buffer-to-image copy, clear colour / depth-stencil image | `kEvWrite`, `kFull` when the regions / ranges cover the image, `kHasSrc` + `src_slot` when the source is a slotted image. No `kRender` (transfer class, D4) unless `in_render` (cannot happen for these commands; asserted). |
| `vkCmdBeginRendering*` | sets `in_render`; per colour, depth and stencil attachment view (and resolve view when a resolve mode is set) whose image is slotted and `storeOp != NONE`: `kEvWrite | kRender`, `kFull` when `loadOp` is `CLEAR` or `DONT_CARE`, the view covers the image and `render_area_covers`. Resolve targets are full when the view covers the image and the area covers it. |
| `vkCmdBeginRenderPass*` | sets `in_render`; per attachment (framebuffer `all_views`, or `VkRenderPassAttachmentBeginInfo`) with a slotted image: `kEvWrite | kRender` (full as above using the attachment's `loadOp` / `stencilLoadOp`), `kEvDiscard | kRender` when `initialLayout == UNDEFINED`, then `kEvLayout | kRender | kWhole-if-view-covers` with `finalLayout`. `kRender` on the layout because the implicit transition is not in D4's xfer variant unless D4 says it replays it (`xfer::replays_render_pass_layouts()`, section 13). |
| `vkCmdEnd*` | clears `in_render`. |
| `vkCmdExecuteCommands` | appends each secondary's events (a secondary executed inside a render pass gets `kRender` on its write events). |
| Any write event on an image whose policy is `Replicate`, with `kRender` | `afr_note(st, kCbReplicate)` (P6.11). |
| Audit scope `written`, a write event on a candidate | (slot exists already, P6.3.) |

`vkBeginCommandBuffer` / `vkResetCommandBuffer` / pool reset clear the log (capacity kept: no heap once warm, invariant
10). The view and render pass hooks (`dep_on_create_*`) store the records of section 3.2 when tracking is on.

### 5.3 Submit-time application: currency rules

`submit_impl` (sync.cpp) collects, only when `md->afr && md->afr->dep && dep->tracking`, a `SubmitTrace` in the thread
arena: for every application command buffer of the submit, its `CbEntry*` and an exec mask (`kExecAFull 1, kExecAXfer 2,
kExecBFull 4, kExecBXfer 8`) filled by `b_cb_for` for each half (D4 sets the xfer bits; before D4 only the full bits
exist). After both halves were submitted (A's result not an error), `dep::on_submitted(md, qe, trace)` applies, under
`DepDev::mu`, every command buffer's events in submission order. For an event and device d, "d executed it" is
`(exec has d's full bit) || (exec has d's xfer bit && !(ev.flags & kRender))`; `E` is the mask of devices that executed
it.

- **C0 layout.** For each d in `E`: `layout_dev[d] = layout` if `kWhole`, else `mixed_dev[d] = (layout != layout_dev[d])`
  stays set until a whole-image layout event. `layout_log` follows every layout event regardless of `E` (it is the
  application's view).
- **C1 full write.** `cur = E_src` where `E_src = E` minus devices on which a slotted source was not current.
- **C2 partial write / possible write.** `cur = E_src & cur`. If that is 0 while `E` was not: `diverged++` (one INFO
  `AFR_DEP_DIVERGED img=... frame=...` per image) and `cur = 0` (no device holds the newest content; transfers stop for
  it; the next full write or audit frame heals it). If `E` covers a device that was stale: `partial_on_stale++`.
- **C3 discard.** `cur = kDevBoth` (undefined content is the newest content everywhere).
- Every applied write: `ver++`, `write_frame = afr->frame`, `wrote_in_frame |= E`, `last_q = qe.a`,
  `last_family = qe.family`, `writes++`.
- Untracked sources (images without a slot, buffers) are taken as current on every device (optimistic; documented: a
  missing image is the profile's job and the audit's finding).

Then, for each device d that received a submit in this call, `joins[q].first_frame[d]` is updated (section 7.2).

---

## 6. Transfer

### 6.1 Scheduling at the writer's present

`dep::on_present(md, qe, queue, pi, owner)` is called by `hw_vkQueuePresentKHR` right after `afr::begin_present`, with
no queue mutex held, before the handover / D2 queueing and before A's present is forwarded, for every present of a
device with `dep` state. It never changes the present's result; every failure is handled inside (section 6.5).

1. `f = afr->frame` (the frame being presented); `w = owner` as a device (A or B); `audit_next = is_audit_frame(f+1, n)`;
   `next_exec` = both when `audit_next`, when AFR is off or `exec=both`, else the device of `pattern_owner(f+1)`.
   (`afr::preview_next(md)` computes this with the same functions `end_present` uses.)
2. If frame `f` is an audit frame: run the audit's post phase (section 9.3) and skip the rest (everything is current on
   both after an audit frame, unless C2 left something diverged).
3. Under `DepDev::mu`, for every slotted image with policy `Transfer`: `decide({cur, w, next_exec, policy, when,
   copyable, owner_rendered})` where `owner_rendered` = the owner executed at least one render command buffer in frame
   `f`. `when=always` first applies a C2 write by `w` when `owner_rendered`. Result `Transfer to r`: the image is stale
   on r and current on w. `Diverged` / `Uncopyable`: counted, nothing scheduled. `decide` also schedules when `w` did not
   write in `f` but `cur == {w}` and r executes the next frame (staleness, not the write, drives transfers).
4. Skips (counted per reason, image left stale): `mixed_dev[w]` or `layout_dev[w] in {UNDEFINED, PREINITIALIZED}`
   (`skip_layout`); `sharing == EXCLUSIVE` and `last_family` unknown (`skip_family`); the image has a copy-in pending to
   `w` itself that was never issued (`skip_pending`).
5. Slot: `i = next_slot`; if `use[i].in_fence` is set and not signalled, bounded CPU wait (50 ms slices, limit
   `wait_limit_ns`; counted `slot_waits`, `slot_wait_us`); timeout -> failure (6.5). `next_slot ^= 1`.
6. Group the images by copy-out queue: `last_q` (A handle; for w == B its `QueueEntry::b`), or the present queue when
   `last_q` is unknown. Per group (at most 64 images, more groups if needed): record a command buffer from the
   device's pool for that queue's family (the pool's `mu`; reuse the ring entry after its fence is signalled, bounded
   wait), submit it under that queue's mutex (`aq_mutex(last_q)` for A, `b_queue_mutex(qe.b)` for B with
   `b_usable()` re-checked under it, `BSanctioned`), one fence per group from the ring.
7. Record per image `pending_in[r] = {valid, from=w, slot=i, v=++v_bridge[r], frame=f+1, job}` (a previous pending entry
   that was never issued is superseded: `superseded++`; its value is still signalled by its own job), `out_fence[w]`.
8. Push one `BridgeJob {kind=Transfer, from=w, to=r, fences[<=4], v=v_bridge[r], images[<=64] (slot, gen, ch slot),
   t_sched}` onto the bridge ring (`ring_mu`, taken under `DepDev::mu` is allowed). A full ring (64 jobs) is a failure
   (6.5) after a bounded wait for space.
9. DEBUG: `AFR_DEP_FRAME frame=<f> owner=<a|b> next=<a|b|both> transfers=<n> bytes=<b> stale_a=<n> stale_b=<n>
   diverged=<n> skips=<n>`.

Copy-out command buffer, per image (writer device w, actual layout `L = layout_dev[w]`), every aspect of the plan:

```
barrier  image: srcStage ALL_COMMANDS, srcAccess MEMORY_WRITE, dstStage TRANSFER, dstAccess TRANSFER_READ,
         oldLayout L, newLayout TRANSFER_SRC_OPTIMAL, families IGNORED, range = whole image
copy     vkCmdCopyImageToBuffer(image, TRANSFER_SRC_OPTIMAL, xport::endpoint(ch, i, w).buf, plan.regions)
barrier  image: srcStage TRANSFER, srcAccess 0, dstStage ALL_COMMANDS, dstAccess 0, TRANSFER_SRC_OPTIMAL -> L
xport::cmd_after_write(ch, i, w, cb)   // the rung's release: HOST_READ buffer barrier (host rungs) or a QFOT release to FOREIGN (dmabuf)
```

The leading barrier's first scope (all earlier commands on that queue, including earlier submissions) orders the copy
after the frame's writes on that queue; the trailing barrier orders the queue's later writes after the copy's read.

### 6.2 The bridge thread

One per device (`wdb-dep-bridge`), started by `dep::device_created` when `transfers` is on. Loop: pop a job (condition
variable on `ring_mu`); then:

1. Wait for every fence of the job on device `from`: `vkWaitForFences` in 50 ms slices up to `wait_limit_ns`; for
   `from == B`, re-check `b_usable()` before every slice and call inside `BSanctioned`; B unusable -> failure.
2. `xport::host_step(ch, slot, from, to, &ns)` per image (memcpy rung: invalidate, memcpy, flush; other rungs: nothing),
   `WDB_TEST_DEP=bridge_delay_ms` sleeps here.
3. Signal: `vkSignalSemaphore(dev[to], {t_bridge[to], v})` (A: `md.tab[0]`; B: `dtab(&md, 1)` under `BSanctioned`
   when `b_usable()`, else the **sanctioned release signal**, see 6.6). `t_signal` taken.
4. Under `DepDev::mu`: per image `transfers++`, `bytes_moved += plan.bytes`; job latency `t_signal - t_fence_seen`
   into `bridge_us`, host copy into `host_copy_ns`; if the reader's prelude was already submitted (`t_prelude` recorded
   on the job), `reader_stall += max(0, t_signal - t_prelude)`; release the copy-out fences to the ring.
5. On failure in 1 or 2: `AFR_DEP_FAIL dev=D<n> frame=<f> from=<a|b> to=<a|b> step=<wait|host_copy|ring> vk=<VkResult>
   images=<n>` (WARN), `turn_off(DepTransfer)`, every image of the job: `pending_in[to].valid = false` if not yet issued,
   else `cur &= ~to` (the copy-in will have copied garbage); `transfer_fail++`; and **still** step 3 (F13: no GPU waits
   for ever).

### 6.3 The reader's prelude

`dep::prelude(md, d, qe, queue_d, frame)` is called inside `submit_impl`, in the device loop, for half `d`, after that
half's queue mutex is held (A: D1's `aq_mutex`; B: `bq_mutex` with `b_usable()` re-checked), immediately before the
half's `QueueSubmit*`. It does nothing (one pointer and one flag test) unless `DepDev` has pending work for `d`.

1. Under `DepDev::mu`: collect images with `pending_in[d].valid && pending_in[d].frame <= frame`, and whose
   `sharing == CONCURRENT` or `last_family == qe.family` (an EXCLUSIVE image waits for a submit on its family:
   `deferred_family++`). Also collect the audit pre-phase work if this is the first submit of an audit frame on `d`
   (section 9.2).
2. If there are images: record one command buffer (pool of `qe.family` on device d):

```
xport::cmd_before_read(ch, slot, d, cb)    // dmabuf: QFOT acquire from FOREIGN; host rungs: HOST_WRITE -> TRANSFER_READ buffer barrier
barrier  image: srcStage TOP_OF_PIPE (sync1) / NONE (sync2), oldLayout UNDEFINED, newLayout TRANSFER_DST_OPTIMAL,
         dstStage TRANSFER, dstAccess TRANSFER_WRITE, whole image
copy     vkCmdCopyBufferToImage(endpoint(ch, slot, d).buf -> image, TRANSFER_DST_OPTIMAL, plan.regions)   (WDB_TEST_DEP=skip_copyin: omitted)
barrier  image: srcStage TRANSFER, srcAccess TRANSFER_WRITE, dstStage ALL_COMMANDS, dstAccess MEMORY_READ|MEMORY_WRITE,
         TRANSFER_DST_OPTIMAL -> layout_log
global   memory barrier ALL_COMMANDS/MEMORY_WRITE -> ALL_COMMANDS/MEMORY_READ|MEMORY_WRITE
(then the audit pre-phase readbacks, section 9.2)
```

3. Submit on `queue_d` with `pWaitSemaphores = {t_bridge[d]}` value `max v` at `TRANSFER` stage (`gpu` mode; a
   `VkTimelineSemaphoreSubmitInfo` the layer owns), signalling `t_in[d] = ++v_in[d]`, with a ring fence. In `cpu`
   mode: first `vkWaitSemaphores(t_bridge[d] >= max v)` in 50 ms slices up to `wait_limit_ns` (timeout: failure 6.5,
   images not copied, left stale), then the same submit without the wait.
4. Under `DepDev::mu`: per image `cur |= d`, `layout_dev[d] = layout_log`, `mixed_dev[d] = false`,
   `use[slot] = {fence, d}`, `pending_in[d].valid = false`; record `t_prelude` on the job (for the stall figure);
   `joins[this queue].joined[d] = v_in[d]`.
5. **Join**: when this is the first submit of frame `frame` on this queue for device d and `joined[d] < v_in[d]` (a
   copy-in happened on another queue of d for this frame or earlier), submit the family's pre-recorded `join_cb`
   (one global barrier ALL_COMMANDS/MEMORY_WRITE -> ALL_COMMANDS/MEMORY_READ|MEMORY_WRITE, recorded once with
   `SIMULTANEOUS_USE`) waiting `t_in[d] >= v_in[d]`; `joins++`. (`t_in` is GPU-signalled by an earlier submission, so
   this is not a wait-before-signal.)

The prelude runs whatever the route (also under `Route::Mirror` after AFR turned off): a pending copy-in that the bridge
completes heals the reader. Layer submits are not counted in `MIRROR_STATS` (as the handover's are not); they are
counted in `AFR_DEP_STATS` (`prelude_submits`, `join_submits`, `copyout_submits`).

### 6.4 Who submits what, where, under which lock

| Work | Thread | Device, queue | Lock held while submitting | When |
|---|---|---|---|---|
| copy-out | application, in `vkQueuePresentKHR` | writer, queue of the image's last write (B: its twin) | that queue's `aq_mutex` or `bq_mutex`, alone | after `begin_present`, before the handover / D2 record and before A's present |
| audit post readbacks | application, in `vkQueuePresentKHR` | both, same rule; backbuffer on the present queue (A) / its twin (B) | same | audit frame present |
| host step, timeline signal | bridge thread | device-level calls only, no queue | `ring_mu` to pop, `DepDev::mu` briefly | after the writer's fence |
| copy-in prelude, join, audit pre readbacks | application, in `vkQueueSubmit*` | reader / each device, the submit's queue | that queue's mutex (held by `submit_impl`) | before the application's batch |
| audit compare | audit thread | none | `audit_mu` | after the frame's readback fences |
| D2 present thread | | does nothing for P6 | | |

Lock order: `aq_mutex(A queue)` -> `bq_mutex(B queue)` -> `DepDev::mu` -> `ring_mu` / `Pool::mu`. `DepDev::mu` is never
held while waiting on a fence or a semaphore, while submitting, or while calling the transport's host step.

### 6.5 Failure handling

Any failure of a transfer step (a layer submit returning an error, a pool or fence wait that times out, a bridge wait
that times out or sees B unusable, a full job ring, a host step error, the cpu-mode wait timing out):

- `AFR_DEP_FAIL ...` (WARN, cap-exempt), `transfer_fail++`, `afr::turn_off(md, OffReason::DepTransfer)` (A renders every
  later frame, F7).
- A B-side error also goes through `fail_b` (D1 degrade): `b_failures`, `MIRROR_B_DEGRADED`.
- Every timeline value already assigned is still signalled (bridge step 3; teardown 6.6), so no GPU work waits for
  ever (F13). The application's `VkResult`s are never changed by a transfer failure.
- Images of the failed job are marked stale on the reader (`cur &= ~to`). Consequence, documented: a persistent
  accumulator that A never fully rewrites keeps the missing contribution after the fall-back (one bad frame for TAA-like
  history, a lasting offset for a pure accumulator).
- `afr::device` stays usable: tracking continues (cheap), the prelude still issues completed copy-ins, the audit keeps
  running (it then audits mirror frames, which is still meaningful).

### 6.6 Teardown, destroys, wait-idle

- `dep::device_quiescing(md)` is called first thing in `on_device_destroying`, **before** B's drain: stops accepting
  jobs, lets the bridge finish the ring (bounded by `wait_limit_ns` per job, then force), signals every assigned
  `t_bridge` value on both devices, joins the bridge and audit threads (bounded; a thread that does not finish is
  detached and its `DepDev` leaked, logged `AFR_DEP_LEAK`). Then B's drain cannot block on a layer timeline.
- `dep::device_destroying(md)` (from `afr::device_destroying`, after the drain): destroys pools, fences, timelines,
  channels (`xport::close_channel`, B parts through `b_defer`), audit buffers, the slot table.
- **Sanctioned release signal (extends invariant 22):** when B is out of use, the bridge's step-3 signal on B and the
  teardown's final signals on B read B's table directly (not `dtab`), as the idle probe does. Without it, B work queued
  behind a prelude wait never finishes, B never proves idle and every deferred B destroy leaks.
- `dep_pre_destroy_image(st-less hook, device, image, alloc)`: when the image has a slot: under `DepDev::mu` mark the
  slot dead (`gen++`, pending entries dropped), then outside the lock wait (bounded, 50 ms slices) for `out_fence[*]` and
  `use[*].in_fence` that may still read or write the image (B: only when `b_usable()`); timeout: WARN
  `AFR_DEP_DESTROY_WAIT img=... vk=VK_TIMEOUT` and proceed (A) / `fail_b` (B). Close the channel. `reserved = 0`.
- Application `vkDeviceWaitIdle` / `vkQueueWaitIdle` need nothing: the bridge always signals within `wait_limit_ns`.

### 6.7 Cost accounting

Per transfer job: bytes, `bridge_us` (writer fence seen -> reader signalled), `host_copy_us` (memcpy rung),
`reader_stall_us` (gpu mode: signal after prelude submit; cpu mode: the CPU wait itself), `slot_wait_us`. Per frame:
`transfer_bytes_per_frame`. Per image at exit (top 64 by bytes moved): `AFR_DEP_IMAGE img=... name sig ord policy
transfers=<n> bytes=<n> stall_us_avg=<n> writes=<n> possible_writes=<n> skips=<n>`. Layer CPU: `cpu_record_ns` (hooks,
sampled one call in 64 with `mono_ns`), `cpu_submit_ns` (`on_submitted` + prelude), `cpu_present_ns` (`on_present`).
These numbers feed ARCH's cost model `P = max(t/2, (w - r) t + x)`: `x` is `bridge_us` plus the copy times, the stall
shows `(w - r) t`.

---

## 7. Replicate

`dep_*` write hooks on an image whose policy is `Replicate` and whose event carries `kRender` set `kCbReplicate`
(record time). `cb_runs_on` treats it like `kCbBoth` (both devices run the full command buffer). Counted
`replicate_cbs` (in `on_submitted`, from the flags; not in `cbs_both`). The tracker needs nothing special: both devices
executed the write, so C1/C2 make the image current on both when its inputs were. Not checked: whether the inputs were
current on both (the audit shows `diverged` when they were not).

---

## 8. Statistics and log lines

All new lines are emitted only when `DepDev` exists. `common/log.cpp cap_exempt` adds `AFR_DEP_STATS `,
`AFR_AUDIT_STATS `, `AFR_DEP_FAIL `, `AFR_AUDIT_SUMMARY `, `AFR_PROFILE_SUGGEST `. Fields are only ever appended.

```
AFR_PROFILE state=<ok|error|unset> path=<p> version=<n> rules=<n> recon=<n> default=<policy|-> errors=<n> name_rules=<0|1>   (INFO, once per instance; error: ERROR)
AFR_PROFILE_ERROR line=<n> reason=<r> text="<line>"                                                                          (WARN, per bad line, cap 64)
AFR_DEP_INIT dev=D<n> tracking=<0|1> transfers=<0|1> reason=<-|no_profile|profile_error|exec_both|afr_off|no_timeline|no_transport|internal>
             wait=<gpu|cpu> transport=<dmabuf|hostptr|memcpy|-> audit=<n> audit_scope=<written|profile> audit_mb=<n>          (INFO)
AFR_DEP_MATCH ...            (section 4.2)
AFR_DEP_FRAME ...            (DEBUG, section 6.1)
AFR_DEP_XFER frame=<f> from=<a|b> to=<a|b> images=<n> bytes=<b> fence_us=<n> host_us=<n> signal_us=<n> stall_us=<n>     (DEBUG, per job, from the bridge)
AFR_DEP_DIVERGED dev=D<n> img=0x<w> name="<n>" frame=<f>                                                                 (INFO, once per image)
AFR_DEP_FAIL ...             (section 6.2)
AFR_DEP_STATS why=<periodic|forced|destroy> tracking=<0|1> transfers_on=<0|1> wait=<gpu|cpu> transport=<r> slots=<n>
  slots_peak=<n> slots_exhausted=<n> candidates=<n> policy_transfer=<n> policy_replicate=<n> policy_tolerate=<n>
  policy_discard=<n> uncopyable=<n> name_too_late=<n> frames=<n> transfers=<n> transfer_images=<n> transfer_bytes=<n>
  transfer_bytes_per_frame=<n> transfer_fail=<n> superseded=<n> deferred_family=<n> slot_waits=<n> slot_wait_us=<n>
  bridge_us_p50=<n> bridge_us_p99=<n> bridge_us_max=<n> host_copy_us_avg=<n> reader_stall_us_avg=<n>
  reader_stall_us_p99=<n> reader_stall_us_max=<n> prelude_submits=<n> join_submits=<n> copyout_submits=<n>
  skip_layout=<n> skip_family=<n> skip_pending=<n> diverged=<n> partial_on_stale=<n> replicate_cbs=<n> writes=<n>
  possible_writes=<n> cpu_record_us=<n> cpu_submit_us=<n> cpu_present_us=<n>                                             (INFO, next to AFR_STATS)
AFR_DEP_IMAGE ...            (exit, section 6.7)
AFR_PROFILE_UNMATCHED ...    (exit, section 4.2)
```

`AFR_STATS` is not changed (F14). `afr::log_stats` calls `dep::log_stats(md, why)` after its line.

---

## 9. The audit

### 9.1 Frame selection and routing

`afr::end_present` sets `audit_now = is_audit_frame(f + 1, audit_every) && afr->on()`. `route_now` returns
`Route::Mirror` while `audit_now` is set. `begin_present` returns 0 (A presents its own rendering) for an audit frame,
and `end_present` does not count it in `owner_forced_a`. If the previous audit is still being compared (audit thread
busy) or its buffers are still in use, the frame is not an audit frame (`skipped_busy++`).

### 9.2 Pre phase (start of the frame, after transfers)

In `dep::prelude` for the first submit of an audit frame on device d (each device once): after any copy-in commands in
the same command buffer, for every image of the audit set (P6.14; `mixed_dev[d]` or an `UNDEFINED`/`PREINITIALIZED`
`layout_dev[d]`: `skip=layout`; uncopyable: `skip=uncopyable`; over the cap: `skip=cap`): barrier
`layout_dev[d] -> TRANSFER_SRC_OPTIMAL`, `vkCmdCopyImageToBuffer` into the device's audit buffer at the image's
pre-phase offset, barrier back, then one buffer barrier `TRANSFER_WRITE -> HOST_READ`. The command buffer's fence is the
device's pre fence. Under `DepDev::mu` the image's `claim = cur` is recorded at this moment. The audit set and the
buffer layout (offset per image per phase, 256-byte aligned) are fixed at `on_present` of frame f-1 when frame f was
chosen.

### 9.3 Post phase (the audit frame's present)

In `dep::on_present` for the audit frame, for each device d (B only when `b_usable()`): one command buffer per queue
(the images' last-write queue, the present queue for the backbuffer) with the same readbacks into the post-phase region,
plus the backbuffer: on A the presented swapchain image (`PRESENT_SRC_KHR -> TRANSFER_SRC -> PRESENT_SRC_KHR`; needs
`TRANSFER_SRC` usage, added by `edit_swapchain_ci` when `audit_every > 0` and the surface supports it, else
`backbuffer=skipped`), on B the swapchain image's proxy (`AfrSwap` proxies always have `TRANSFER_SRC`). Submitted
under the queue mutexes as copy-outs are (6.4), each with a fence. Ordering assumption (also made by D2 for the
handover): the application's last write to the swapchain image is on the present queue; true for vkd3d-proton (its
swapchain blit and present share a queue) and for `wdb_smoke`. Then one `AuditJob {frame, fences pre[2], post[2+],
set}` is handed to the audit thread.

### 9.4 Compare (audit thread `wdb-dep-audit`)

Waits for the job's fences (bounded, `wait_limit_ns` each; B unusable -> the job ends `result=incomplete`), invalidates
the buffers if non-coherent, then per image and phase `compare(a, b, bytes, cmp_format(format, aspect), delta)` per
aspect region. A texel whose every component differs by at most `delta` counts as equal. `Eq = Equal` when no texel
differs, `Within` when `diff_texels > 0` but `within_tolerance(ppm)`, else `Differ`.
`cmp_format`: 8-bit-per-component UNORM/SNORM/UINT/SINT/SRGB non-packed formats -> `U8` (delta = integer steps per
byte); `vkuFormatIsSFLOAT && Is16bit` -> `F16`, `Is32bit` -> `F32` (delta = ULP distance per component, sign-aware); depth
aspect `D32_SFLOAT` -> `F32`, `D16`/`D24` -> `Bytes` over the 2/4-byte packed value as one integer; stencil -> `U8`;
everything else -> `Bytes` (per byte). `max_delta` is in the same units.

Classification (`classify`), with `claimed_both = (claim == kDevBoth)`:

| pre | post | claimed both | class |
|---|---|---|---|
| Equal/Within | Equal/Within | any | `ok` |
| Differ | any | yes | `claim_broken` (the tracker said both hold the newest content; a transfer or the write model is wrong: invisible writes -> `when=always`) |
| Differ | Equal/Within | no | `stale_harmless` (stale at frame start, fully rewritten before it mattered: transient, `discard` is enough) |
| Differ | Differ | no | `stale_propagated` (its old content reached the frame's output: a dependency, `transfer` candidate) |
| Equal/Within | Differ | any | `diverged` (computed from some other stale input: a victim, look upstream) |
| Skip | Equal/Within / Differ | any | `ok` / `diverged` |

Policy overlay: `tolerate` turns every non-`ok` class into `tolerated`; `discard` turns `stale_harmless` into `ok` and
keeps `stale_propagated` (a wrong `discard`). The frame's result: `mismatch` if any image is `claim_broken`,
`stale_propagated` or `diverged` (not tolerated) or the backbuffer differs beyond tolerance; `tolerated` if only
tolerated differences; else `ok`. `WDB_AFR_AUDIT_ACTION=off` and `mismatch` -> `turn_off(AuditMismatch)`.

### 9.5 Lines

```
AFR_AUDIT frame=<f> result=<ok|mismatch|tolerated|incomplete> images=<n> compared=<n> skipped=<n> mismatched=<n>
  claim_broken=<n> backbuffer=<eq|within|differ|skipped> bb_diff_texels=<n> bb_texels=<n> bb_max_delta=<n>
  readback_bytes=<n> pre_us=<n> post_us=<n> compare_us=<n>                                    (INFO; mismatch WARN; claim_broken ERROR)
AFR_AUDIT_RES frame=<f> img=0x<w> name="<n>" sig=<sig> ord=<n> policy=<p> claim=<both|a|b|none> pre=<eq|within|differ|skip>
  post=<...> class=<c> diff_texels=<n> texels=<n> max_delta=<n> first_diff=<mip>/<layer>/<x>,<y>,<z>|- skip=<reason|->
                                                                                              (ok: DEBUG; others INFO; claim_broken ERROR)
AFR_AUDIT_STATS why=<w> every=<n> audits=<n> ok=<n> mismatch=<n> tolerated=<n> incomplete=<n> skipped_busy=<n>
  claim_broken=<n> images_compared=<n> readback_bytes=<n> audit_us_avg=<n> compare_us_avg=<n> max_delta_seen=<n>
  bb_mismatch=<n>                                                                             (INFO, next to AFR_STATS)
```

### 9.6 Exit summary: making a wrong profile easy to correct

At device destroy, per audited image (sorted: `claim_broken`, `stale_propagated`, `diverged`, then the rest; cap 256):

```
AFR_AUDIT_SUMMARY img=0x<w> name="<n>" sig=<sig> ord=<n> policy=<p> when=<w> audits=<n> ok=<n> stale_harmless=<n>
  stale_propagated=<n> diverged=<n> claim_broken=<n> tolerated=<n> skipped=<n> bytes=<n> suggest=<s>
AFR_PROFILE_SUGGEST image sig=<sig> ord=<n> [name="<n>"] policy=<p> [when=always]   # from <k> audits: <class counts>
```

`suggest`: `claim_broken > 0` and policy transfer with `when=written` -> `transfer_always` (`when=always`);
`stale_propagated > 0` and policy not transfer -> `transfer`; policy transfer and only `stale_harmless`/`ok` with at
least 3 audits and `stale_harmless > 0` -> `discard` (saves the bytes); `diverged` only -> `victim` (no line); else `keep`
(no line). `AFR_PROFILE_SUGGEST` lines are exactly the rule syntax, so `tools/afr_profile.py make` (or a copy and paste)
turns them into the next profile.

### 9.7 Cost

An audit frame costs: the frame on the non-owner as well (about one frame of GPU time on the device that would have
idled), two readbacks per device of the audit set (one card: VRAM to system memory; two cards: each card's own PCIe
link), the CPU compare on the audit thread (about 1 ns per byte on one core), and `WDB_AFR_AUDIT_MAX_MB` of host memory
per device held for the device's life. The application's threads never wait for the compare. Recommended `n`: 8 in
tests, 300-600 in play.

---

## 10. Files and functions

| File | Change |
|---|---|
| `src/layer/mirror/afr_dep_logic.h` (new) | section 3.1, all pure |
| `src/layer/mirror/afr_dep.h` (new) | `DepDev`, `DepImage`, `DepLog`, `DepEv`, and: `void device_created(MDev&)` (after `afr::device_created`; creates `DepDev`, timelines when `md.app_timeline`, pools for `md.app_families` on both devices, bridge / audit threads, audit buffers; logs `AFR_DEP_INIT`; sets `g_dep_hooks`); `void device_quiescing(MDev&)`; `void device_destroying(MDev&)`; `bool edit_image_ci(MDev&, const VkImageCreateInfo*, VkImageCreateInfo* out, UnwrapCtx&)`; `void image_created(MDev&, Wrapped*, const VkImageCreateInfo* app)`; `void note_name(MDev&, Wrapped* img, const char*)`; `void on_submitted(MDev&, const QueueEntry&, const SubmitTrace&)`; `void prelude(MDev&, uint32_t d, const QueueEntry&, VkQueue q, uint64_t frame)`; `void on_present(MDev&, const QueueEntry&, VkQueue, const VkPresentInfoKHR* app, uint8_t owner)`; `void log_stats(const MDev*, const char*)`; `ImageKey image_key(const Wrapped* img)` (section 13); `struct SubmitTrace { uint32_t n; CbEntry** cb; uint8_t* exec; }` |
| `src/layer/mirror/afr_dep.cpp` (new) | tracking, hooks (`dep_*`), transfer, bridge |
| `src/layer/mirror/afr_audit.cpp` (new) | audit set, readbacks, audit thread, lines, summary |
| `src/layer/mirror/afr.h`, `afr.cpp` | options (section 2), `AfrDev::dep`, `audit_now`, `preview_next`, `end_present` audit bookkeeping, `log_stats` calls `dep::log_stats`, `device_destroying` calls `dep::device_destroying` |
| `src/layer/mirror/afr_logic.h` | `kCbReplicate`, `OffReason` additions, `route_for(..., audit_frame)` |
| `src/layer/mirror/runtime.h` | `g_dep_hooks`, `dep_hooks_on()`; nothing else (hook declarations are generated) |
| `src/layer/mirror/state.h` | `CbEntry::dep`, `MDev::app_timeline`, `MDev::app_families`, `aq_mutex` declaration comes from D1 |
| `src/layer/mirror/cmdbuf.cpp` | `reset_cb_state` clears `dep->ev`; entry release frees `dep` |
| `src/layer/mirror/sync.cpp` | `submit_impl`: build `SubmitTrace` (only with dep tracking), call `dep::prelude` per half under the queue mutex, `dep::on_submitted` after both halves; `b_cb_for` writes the exec bits; `hw_vkQueuePresentKHR`: `dep::on_present` after `begin_present`; `on_device_destroying` path: `dep::device_quiescing` first (device.cpp) |
| `src/layer/mirror/device.cpp` | `prepare_device_create`: `app_timeline`, `app_families`; `on_device_created`: `dep::device_created`; `on_device_destroying`: `dep::device_quiescing` before the B drain |
| `src/layer/mirror/memory.cpp` | `hw_vkCreateImage` and `hw_vkGetDeviceImageMemoryRequirements{,KHR}`: `dep::edit_image_ci`; `hw_vkCreateImage`: `dep::image_created`; `FbExt::all_views` + `fbext_get_or_make` |
| `src/layer/mirror/objects.cpp` | image names -> `dep::note_name`; `wrapped_ext_free` case `VkRenderPass` (delete `DepRpInfo`) |
| `src/layer/mirror/afr_present.cpp` | `edit_swapchain_ci` adds `TRANSFER_SRC` when `audit_every > 0` (as under verify); `afr::proxy_of(Wrapped* swapchain, uint32_t idx)` for the audit |
| `src/layer/common/log.cpp` | cap exemptions |
| `codegen/mirror.py`, `codegen/mirror_overrides.txt`, `src/generated/*` | `dep` and `pre_destroy` directives; regenerate |
| `tests/unit/test_afr_dep_logic.cpp` (new), `tests/unit/test_afr_logic.cpp`, `tests/unit/mirror_stubs.cpp`, `tests/unit/fixtures/profiles/*` | section 11.1 |
| `tools/wdb_smoke/sc_afr.cpp`, `smoke_logic.h`, `scenarios.{h,cpp}`, `common.cpp` | `afr_accum`, `afr_accum_rp`, `afr_accum_mq`; additive-blend rect pipeline |
| `tools/afr_profile.py` (new), `tests/tools/test_afr_profile.py` (new), `tools/wdb_profile_check` (new tiny C++ binary) | section 4.3 |
| `scripts/test-afr-lavapipe.sh` | steps 7 and 8 (section 11.3) |
| `scripts/run_stage2.sh`, `docs/AFR_RUNBOOK.md` | one-card steps (section 11.4) |
| `docs/AFR.md` | new section "Stage 2b: dependency synchronisation and the audit" (decisions P6.1-P6.16, knobs, lines, invariants F15-F19) |

---

## 11. Tests

### 11.1 Unit (`tests/unit/test_afr_dep_logic.cpp`, ctest)

- `parse_profile`: every directive and key; quoting and escapes; comments; CRLF; every error reason (one per fixture
  line, the line skipped, the rest parsed); fatal cases (no version, version 2, 1 MiB + 1, 4097 rules); `buffer` lines
  reported; duplicate `default`.
- `image_sig`: fixed strings for 2D/3D/array/cube-compatible, depth formats, unknown format number.
- `match_image`: first match wins; `default`; all selectors AND; `name=` with an empty name never matches; `ord=*`;
  `extent=*x960`; `usage_has`; `recon=persistent|unknown|any` with named and unnamed recon lines.
- Currency: table over `cur` x `exec` x `full` for `apply_write` (including diverged and partial-on-stale) and
  `apply_discard`; source gating.
- `decide`: patterns `ab`, `aab`, `b`, `a`; next frame audit; AFR off (next_exec both, heals); `when=always` with and
  without owner render work; uncopyable; diverged.
- `is_audit_frame`.
- `plan_copy`: colour, depth-only, depth-stencil (two aspects, D24S8 4+1 bytes, D32S8 4+1), mips (extent halving to 1),
  arrays, 3D, compressed BC formats (block extent), offsets 16-aligned, refusals.
- `covers_image` for ranges (REMAINING counts), region lists, `render_area_covers`.
- `cmp_format` / `compare`: U8 deltas, F16 and F32 ULP distance across the sign boundary and for NaN payloads (two NaNs
  with different payloads differ unless delta covers it), Bytes; `diff_texels`, `first_diff`; `within_tolerance`.
- `classify` (the whole table and the policy overlay) and `suggest`.
- `SlotTable` (alloc, free, generation, exhaustion at 32767, chunk stability) and `JobRing`.
- `test_afr_logic.cpp`: `cb_runs_on` with `kCbReplicate`; the table for all flags without bit 8 equals the Stage 2a
  table (F1); `route_for(..., audit_frame=true) == Mirror`; `OffReason` strings for the old values unchanged.
- `tests/tools/test_afr_profile.py`: `make` from a fixture log (AFR_DEP lines + AFR_PROFILE_SUGGEST lines) produces the
  expected file; `check` and the C++ parser agree on every fixture.

### 11.2 `wdb_smoke` scenarios (windowed, explicit only, in `sc_afr.cpp`)

`run_afr` gains a `Mode` (`Clear`, `Draw`, `Accum`, `AccumRp`, `AccumMq`); the three existing scenarios are unchanged.

**`afr_accum`** (needs dynamic rendering; UNORM swapchain only, SRGB skips):

- Images: history `H` and transient `T`, both the swapchain's format and extent, 1 mip, 1 layer, `OPTIMAL`, usage
  `COLOR_ATTACHMENT | TRANSFER_SRC | TRANSFER_DST`, device-local; named `wdb_smoke.afr_accum.history` and
  `wdb_smoke.afr_accum.transient` when `VK_EXT_debug_utils` is available (stdout `afr_accum: names=on|off`). A rect
  pipeline variant with additive blending (`ONE, ONE, ADD` on colour; alpha write masked off).
- Frame k, one command buffer:
  1. If `k % 128 == 0`: `H: UNDEFINED -> TRANSFER_DST`, `vkCmdClearColorImage(H, (0, 0x40, 0x80, 0xFF)/255)`,
     `H: TRANSFER_DST -> COLOR_ATTACHMENT`. Else `H: TRANSFER_SRC -> COLOR_ATTACHMENT`.
  2. Dynamic rendering into H, `loadOp=LOAD`, `storeOp=STORE`: one full-extent rect of colour `(1/255, 0, 0, 0)` with
     additive blending -> H.red += 1 (a partial write: read-modify-write of the history).
  3. `T: UNDEFINED -> COLOR_ATTACHMENT`; dynamic rendering into T, `loadOp=CLEAR` with `afr_clear_rgb(k)`, no draw.
  4. `H, T: -> TRANSFER_SRC`; swapchain image `UNDEFINED -> TRANSFER_DST`; `vkCmdCopyImage(H -> image)` whole extent;
     `vkCmdCopyImage(T -> image)` for x in `[W/2, W)`; image `-> PRESENT_SRC`. H ends the frame in `TRANSFER_SRC_OPTIMAL`.
- Expected: `px0` = H = `(red=(k % 128) + 1, green=0x40, blue=0x80, alpha=0xFF)` in the format's byte order; `pxc` (at
  `(W/2, H/2)`) = `afr_clear_rgb(k)`. `AFR_EXPECT scenario=afr_accum frame=<k> px0=<hex> pxc=<hex>` per frame;
  `smoke_logic.h afr_accum_rgb(k)` computes it. The self-check (outside afr mode) reads both texels back as `run_afr`
  does.
- Why it fails visibly without a profile under `exec=owner`, pattern `ab`: B never runs the A frames' blend, so at frame
  1 B's H holds red 1 (reset + its own +1) where 2 is expected; every later B frame is off by the number of A frames
  since the reset, and every A frame likewise. The AFR_FRAME `px0` of every B-owned frame k >= 1 differs from
  `AFR_EXPECT` (red byte `(k+1)/2` against `k+1`, mod the reset). The transient's `pxc` is always right (`stale_harmless`).
- With `image name=wdb_smoke.afr_accum.history policy=transfer` (or the signature rule): every frame equals `AFR_EXPECT`.

**`afr_accum_rp`**: as `afr_accum`, but step 2 uses a `VkRenderPass` (attachment `loadOp=LOAD`, `initialLayout=
COLOR_ATTACHMENT_OPTIMAL`, `finalLayout=TRANSFER_SRC_OPTIMAL`) and a framebuffer, and H's step-4 barrier is omitted (the
render pass leaves it in `TRANSFER_SRC`). Tests render-pass final-layout tracking and the per-device layout (P6.10).

**`afr_accum_mq`**: as `afr_accum`, with step 1 and step 3 recorded into a first command buffer submitted on a queue of
another family with `COMPUTE` (the reset clear and T's clear become a transfer-only command buffer: T is cleared with
`vkCmdClearColorImage` instead of `loadOp=CLEAR`), signalling a semaphore that the graphics submit (steps 2 and 4) waits
for. H and T use `CONCURRENT` sharing across the two families. Skips when the device has no second family with
`COMPUTE` (lavapipe). Tests the copy-in on the first submit's queue plus the join on the graphics queue.

### 11.3 lavapipe bench (`scripts/test-afr-lavapipe.sh`, new steps 7 and 8)

Environment as steps 4-6 (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached,noncoherent`,
`WDB_MODE=afr`, xvfb, `WDB_LOG_LEVEL=debug`, `WDB_AFR_FRAMES` default 30), profile files written by the script into
the log directory.

| Id | Run | Assertions (layer log / stdout) |
|---|---|---|
| 7.0 | (all steps 1-6 as today) | unchanged assertions, plus: no line matching `AFR_DEP|AFR_AUDIT|AFR_PROFILE` in any of their logs (F14) |
| 7.1 | `afr_accum` without the layer and under `WDB_MODE=mirror` | passes (self-check proves the expected bytes) |
| 7.2 | `afr_accum`, `exec=both`, `WDB_AFR_VERIFY=1` | every handed-over `AFR_FRAME px0/pxc` equals `AFR_EXPECT`; `verify_mismatch=0` |
| 7.3 | `afr_accum`, `exec=owner`, pattern `ab`, **no profile** | **expected failure**: at least `frames/2 - 1` B-owned `AFR_FRAME` lines whose `px0` differs from `AFR_EXPECT`, frame 1 among them with red `01` against `02`; `pxc` equal everywhere; no `AFR_DEP` line |
| 7.4 | 7.3 + name profile | every `AFR_FRAME` equals `AFR_EXPECT`; `AFR_PROFILE state=ok`; `AFR_DEP_INIT tracking=1 transfers=1 transport=<hostptr|memcpy>`; `AFR_DEP_MATCH ... name="wdb_smoke.afr_accum.history" policy=transfer copyable=1`; final `AFR_DEP_STATS transfers >= frames - 2`, `transfer_fail=0`, `diverged=0`; no `AFR_OFF`; no `MIRROR_LEAK`; `b_calls_after_degrade=0` |
| 7.5 | 7.4 with the signature profile (no name rule) | as 7.4 |
| 7.6 | 7.4 with patterns `b`, `a`, `aab` | all frames equal; `a` and `b`: `transfers=0`; `aab`: `transfers >= frames/3 - 1` |
| 7.7 | 7.4 with `WDB_AFR_TRANSPORT=memcpy`, then `=hostptr` | as 7.4, `transport=` as capped |
| 7.8 | 7.4 with `WDB_AFR_DEP_WAIT=cpu` | as 7.4 |
| 7.9 | `afr_accum_rp` with the name profile | as 7.4 |
| 7.10 | `afr_clear` with the 7.4 profile | passes as in 5.1; `slots=0` (swapchain images are never slotted), `transfers=0`; `AFR_PROFILE_UNMATCHED` for the three rules |
| 8.1 | `afr_accum`, pattern `ab`, **no profile**, `WDB_AFR_AUDIT=8` | `AFR_AUDIT ... result=mismatch` for every audit; `AFR_AUDIT_RES ... name="wdb_smoke.afr_accum.history" class=stale_propagated`; transient `class=stale_harmless` or `ok`; `backbuffer=differ`; exit `AFR_PROFILE_SUGGEST image sig=... policy=transfer` naming the history; audited frames' `AFR_FRAME` lines are `owner=a` |
| 8.2 | `tools/afr_profile.py make` on the 8.1 log, then 8.1 with that profile | every `AFR_AUDIT result=ok`; every frame equals `AFR_EXPECT`; `AFR_AUDIT_STATS mismatch=0 claim_broken=0` |
| 8.3 | 8.2 with `exec=both` (noise floor) | every `AFR_AUDIT result=ok`, `max_delta_seen=0` (lavapipe is exact) |
| 8.4 | 8.2 with `WDB_TEST_DEP=skip_copyin` | `AFR_AUDIT_RES ... class=claim_broken` (ERROR) for the history; `result=mismatch`; exit summary `suggest=transfer_always` |
| 8.5 | 7.4 with `WDB_TEST_DEP=fail_bridge`, `WDB_WAIT_LIMIT_MS=2000` | `AFR_DEP_FAIL step=wait`; `AFR_OFF reason=dep_transfer`; the scenario finishes within 30 s (no hang); later frames are A's (`frames_b` stops growing); no `MIRROR_LEAK` |
| 8.6 | 7.4 with `WDB_TEST_DEP=bridge_delay_ms=200` | all frames equal; `reader_stall_us_max >= 150000` (gpu mode: the GPU waited, the application did not: the scenario's wall time per frame stays below 200 ms + the frame) |
| 8.7 | 7.4 with `WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000` | `AFR_OFF`, `MIRROR_B_DEGRADED`, no hang, `b_calls_after_degrade=0`, scenario passes on A |
| 8.8 | 7.4 with `WDB_AFR_AUDIT=8 WDB_AFR_AUDIT_ACTION=off` and no profile | first audit mismatch -> `AFR_OFF reason=audit_mismatch` |
| 8.9 | vkcube (`shadow_cached` only, as in the mirror bench), `exec=owner`, `WDB_AFR_AUDIT=30`, no profile | `AFR_DEP_INIT ... transfers=0 reason=no_timeline` (API 1.0), audits run, every `result=ok` (vkcube has no inter-frame GPU state) |

What lavapipe proves: the tracker, the rule matching, the usage edits, the transfer mechanism through the hostptr and
memcpy rungs, wait-before-signal on a host-signalled timeline, the bridge and every failure path, the audit's
detection and classification with bit-exact results, the profile round trip. What it cannot: cost and stall on real
GPUs, the dma-buf rung for images, RADV's compressed layouts (a wrong `oldLayout` is harmless on lavapipe, so layout
bugs only show on RADV), multi-family ownership and the join (lavapipe has one family; `afr_accum_mq` skips),
cross-GPU determinism.

### 11.4 One RX 9070 XT (two devices on one card; `run_stage2.sh`, `AFR_RUNBOOK.md`)

`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full` (the smoke binary is a BDA application, so `full` is forced as in the
Stage 2a kit; the AFR scenarios use no device addresses). Must show:

1. Steps 7.3-7.9 and 8.1-8.6 on RADV with the same assertions; `transport=dmabuf` or `hostptr` as the D3 self-test
   chose; `afr_accum_mq` passes with the profile and shows `join_submits > 0`.
2. `afr_accum_rp` passes (RADV is where a wrong `oldLayout` would corrupt DCC: the per-device layout tracking is tested
   for real here).
3. Noise floor: 8.3 on RADV, `max_delta_seen=0` expected; any non-zero value is recorded as the one-card floor.
4. vkcube 8.9 on Wayland: audits `ok`.
5. Darktide: AFR is off by construction (BDA, `record_only`); run it with `WDB_AFR_REPORT=1` (D6) only, collect the
   `AFR_DEP` table, and run `tools/afr_profile.py make` to produce the first Darktide profile for the two-card day. If
   the kit forces `b_exec=full` for Darktide, audits are meaningless (BDA writes are wrong on B) and must not be read.
6. Figures to keep for the two-card day: `bridge_us_*`, `reader_stall_us_*`, `transfer_bytes_per_frame` of
   `afr_accum` at the monitor resolution, `audit_us_avg`, `compare_us_avg`.

### 11.5 Only two cards can show

The real transfer cost and reader stall over two PCIe 5.0 x8 links; dma-buf image transfer between two cards;
whether Mesa's wait-before-signal (threaded submit) adds latency when the waiting and the signalling devices are
different GPUs; the cross-card noise floor (bit-exactness of two RX 9070 XT); the effect of the added
`TRANSFER_SRC|TRANSFER_DST` usage on compression and speed per card; a real game's profile at speed (needs a BDA-capable
B: two cards give `vm_isolated` and BDA replay).

---

## 12. Invariants (new; F1 and F14 restated as proven here)

- **F14 (kept).** With `WDB_AFR_PROFILE`, `WDB_AFR_AUDIT` (and D6's report) unset: `g_dep_hooks` stays false, so every
  generated `dep_*` call is skipped after one relaxed load; `edit_image_ci`, `image_created`, `note_name`,
  `on_submitted`, `prelude`, `on_present` return after a null `afr->dep` test; `SubmitTrace` is not built; no thread,
  object, usage bit or log line is added; `cb_runs_on` never sees `kCbReplicate`; `AFR_STATS` and `MIRROR_STATS` are
  byte-for-byte Stage 2a's (no field added). Proof: unit tests (route table, hooks with the flag off are no-ops on a fake
  `CbEntry`), bench 7.0 (all Stage 2a steps pass unchanged and no new line appears).
- **F1 (kept).** `Route::Mirror` batches are unchanged: the prelude is a separate submit and happens only with pending
  work, and `b_cb_for`'s exec bits are written to a side array.
- **F15.** A device is claimed current for an image only if it executed the image's newest write, or received a
  completed copy-in of the newest version, or a discard made every copy equally undefined.
- **F16.** Every timeline value the layer gives a GPU wait is host-signalled by the bridge within
  `WDB_WAIT_LIMIT_MS` (plus the bridge's own slices) of the writer's fence, success or failure, and all assigned values are
  signalled before a timeline is destroyed (part of F13).
- **F17.** A transfer or an audit readback leaves the image on each device in the layout that device had (copy-out,
  readback), or in the application's logical layout (copy-in); it never names an `oldLayout` other than the device's
  tracked layout or `UNDEFINED`.
- **F18.** The audit never changes what the application sees: audit frames present A's own rendering, readbacks only
  read, and the compare runs off the application's threads.
- **F19.** No layer thread submits to a queue; the bridge and audit threads only wait fences, signal semaphores, copy
  host memory and compare.

---

## 13. Interfaces

### Offered (by P6)

- `afr::dep::image_key(const Wrapped* img) -> ImageKey { std::string sig; uint32_t ord; const char* name; bool valid; }`
  and `afr::dep::image_sig(...)` (pure): the cross-run key that D6's `AFR_DEP kind=image` table must print as `sig=` /
  `ord=` / `name=`. Valid whenever `g_dep_hooks` is on; D6 turns it on by calling `afr::dep::enable_keys(md)` when
  `WDB_AFR_REPORT=1` (ordinals then count without a profile; nothing else of P6 runs).
- The record-time image events (`dep_*` hooks, `DepLog`, slots) are available to D6 through
  `afr::dep::set_observer(MDev&, Observer*)` (called on the recording thread with every event of every candidate image,
  slotted or not) if D6 chooses to consume them instead of building its own per-image log; D6 and P6 must not both
  hook the same commands with separate directives.
- `afr::preview_next(const MDev&) -> { uint8_t owner; bool audit; bool afr_on; }` (afr.cpp): the next frame's routing
  as `end_present` will set it. D7's pacer may use it.
- `kCbReplicate` and the generalised `cb_runs_on`.
- `SubmitTrace` exec bits (`kExecAFull/AXfer/BFull/BXfer`) as the per-command-buffer record of where it ran, usable by
  D5 (per-query executing device) instead of a second derivation.
- The sanctioned B release signal (6.6) as a documented extension of invariant 22.

### Needed (from other packages)

- **D1:** `std::mutex& aq_mutex(VkQueue a)` for every A queue (layer and application uses), lock order `aq` -> `bq`;
  P6 adds `DepDev::mu` innermost.
- **D2 (deferred present):** `hw_vkQueuePresentKHR` keeps calling `dep::on_present` after `begin_present` and before its
  inline / deferred split, with no queue mutex held; drain-on-destroy calls `dep::device_quiescing` before B's drain;
  the audit-frame present is an A-owned frame (inline when nothing is deferred, queued behind records otherwise: the
  readbacks were already submitted in the call).
- **D3 (transport):** a bidirectional channel with slots:
  `VkResult xport::open_channel(MDev&, VkDeviceSize bytes, uint32_t nslots, xport::Channel** out, const char** why)`;
  `xport::Endpoint xport::endpoint(const Channel*, uint32_t slot, uint32_t device)` (`VkBuffer` real handle, offset,
  size); `void xport::cmd_after_write(const Channel*, uint32_t slot, uint32_t device, VkCommandBuffer)` and
  `cmd_before_read(...)` (host rungs: buffer barriers to / from `HOST`; dma-buf: queue-family release to / acquire from
  `VK_QUEUE_FAMILY_FOREIGN_EXT`); `bool xport::host_step(Channel*, uint32_t slot, uint32_t from, uint32_t to, uint64_t*
  ns)` (memcpy rung: invalidate, memcpy, flush; others: true at once; callable from a non-application thread, no queue
  use); `void xport::close_channel(MDev&, Channel*, bool teardown)` (B parts via `b_defer`); `const char*
  xport::rung_name(const MDev&)`. A rung that fails at run time falls to the next one for new channels; an open channel
  that fails reports it through `host_step` / the submit, which P6 treats as a transfer failure.
- **D4 (xfer variant):** the exec bits in `b_cb_for` (which variant each device got); a statement (function
  `xfer::replays_render_pass_layouts()`) whether the xfer variant reproduces render-pass implicit layout transitions
  with barriers (P6 marks render-pass layout events `kRender` otherwise); the xfer variant must keep transfer-class
  commands outside render scopes, which P6's write classes assume.
- **D6 (recon):** prints its exit table as `AFR_DEP kind=image sig=<sig> ord=<n|*> name="<n>" bytes=<n>
  class=<persistent|unknown|transient> ...` using `image_key`; whatever else it prints is free.
- **Present code (afr_present.cpp owner):** `edit_swapchain_ci` adds `TRANSFER_SRC` under audit; `afr::proxy_of`.
- **D9 (two-device ICD), when it exists:** rerun steps 7.4 and 8.1-8.3 on it under the `TwoCard` topology.

---

## 14. Build order (each commit keeps every bench green)

1. `afr_dep_logic.h` + `test_afr_dep_logic.cpp` + `tools/afr_profile.py` + `wdb_profile_check` + Python test. No layer
   change.
2. `afr_logic.h`: `kCbReplicate`, `OffReason` additions, `route_for(audit_frame)` (always false so far); unit tests.
   Bench steps 1-6 unchanged.
3. Knobs, profile load, `AFR_PROFILE` / `AFR_DEP_INIT`, `DepDev` creation and teardown (no hooks, no threads),
   `MDev::app_timeline/app_families`, cap exemptions, `AFR_DEP_STATS` skeleton. Bench step 7.0 added.
4. Codegen `dep` / `pre_destroy` directives with empty hooks; regenerate; `CbEntry::dep`. `gen.py --check` green.
5. Image creation: `edit_image_ci` (both call sites), `image_created`, `note_name`, slots, `AFR_DEP_MATCH`,
   `pre_destroy`, view / framebuffer / render-pass records. Bench: 7.0 still clean; a run with a profile logs matches.
6. Record-time hooks filling `DepLog`; `SubmitTrace` and `on_submitted` (currency and layouts); `AFR_DEP_FRAME` DEBUG.
   Add `afr_accum` / `afr_accum_rp` and bench steps 7.1, 7.2, 7.3 (7.3 asserts the expected failure). Nothing is
   transferred yet.
7. Transfer: pools, timelines, bridge thread, copy-out in `on_present`, prelude and join in `submit_impl`, using D3's
   channel (memcpy rung first if D3 lands rung by rung). Bench 7.4-7.10, 8.5-8.7. `afr_accum_mq`.
8. Replicate (`kCbReplicate` set by hooks). Unit tests; a bench variant of 7.4 with `policy=replicate` (passes: the
   history producer runs on both, `replicate_cbs > 0`, `transfers=0`).
9. Audit: frame selection, pre / post readbacks, audit thread, lines, summary, suggestions,
   `edit_swapchain_ci` TRANSFER_SRC. Bench 8.1-8.4, 8.8, 8.9.
10. Docs (`AFR.md` section, `AFR_RUNBOOK.md`), `run_stage2.sh` steps (11.4).

---

## 15. Objections

- **O1. D8's audit, as worded ("compares the resources the tracker claims current"), cannot find a wrong profile.** After
  a frame executed on both devices every resource it wrote is claimed current, and before it only transferred ones are,
  so a history image missing from the profile is never compared. Concrete failure: `afr_accum` without a profile: the
  claimed set is empty, the audit compares only the backbuffer, reports `mismatch` with no resource named, and in a
  static scene where the stale history happens to equal the current one it reports `ok`. Specified instead: every
  candidate image is read back before (after transfers) and after the audit frame, and classified (9.4), which names the
  history as `stale_propagated` and suggests the rule.
- **O2. D2's "cross-device ordering is the present thread's CPU wait" does not carry over to dependency transfers.**
  The natural CPU-wait placement for a transfer is the reader's first submit, which blocks the application's submission
  thread until the writer's frame and copy-out finish: with pattern `ab` and a history read late in frame N+1, the
  application cannot submit N+1 (and then N+2 to A) until A has finished N, so A idles while the CPU records N+1 and the
  overlap is lost even though the dependency is late. Specified: a host-signalled timeline semaphore on the reader
  (still no sync_fd), signalled by a bridge thread after a bounded CPU wait, with `WDB_AFR_DEP_WAIT=cpu` as the fallback
  if Mesa's wait-before-signal path misbehaves on two cards.
- **O3. D4's claim that with the xfer variant "image layouts stay in step on the device that skipped the frame" is
  false for render passes.** The xfer variant omits render scopes, so a `VkRenderPass` attachment's implicit
  `initialLayout -> finalLayout` transition does not happen on the skipping device. Concrete failure: `afr_accum_rp`
  (finalLayout `TRANSFER_SRC_OPTIMAL`) under `exec=owner`: the non-owner's history stays in `COLOR_ATTACHMENT_OPTIMAL`, the
  application's next barrier names `TRANSFER_SRC_OPTIMAL` as `oldLayout` on it; on RADV a colour image with DCC is then
  not decompressed correctly. D4 should replay render-pass layout transitions as barriers in the xfer variant. P6 does
  not depend on it (per-device layouts, P6.10, copy-in from `UNDEFINED`).
- **O4. ARCH is silent on image usage.** A transfer needs `TRANSFER_SRC` on the writer's image and `TRANSFER_DST` on the
  reader's, the audit `TRANSFER_SRC` on both and on the swapchain image; application render targets often have neither.
  The layer must add them at `vkCreateImage` **and identically** in `vkGetDeviceImageMemoryRequirements{,KHR}`;
  otherwise vkd3d-proton, which sizes placed resources with the latter, binds an image larger than the range it
  reserved. The added usage can change compression; it is only added under the P6 knobs and only for candidates.
- **O5. "End of the writer's frame, ordered before the reader's first submit" is incomplete for multi-queue
  applications.** The copy-out must follow the image's last write, which may be on an async queue (the present queue's
  submission order does not cover it), and the reader's first submit of the frame may be on a different queue (or
  family) than the one that reads the image. Specified: copy-out on the last-write queue (P6.7), copy-in on the first
  submit's queue plus a join on the reader's other queues, EXCLUSIVE images copied only on their family (6.3).
- **O6. "A failed transfer turns AFR off" does not restore correctness for pure accumulators.** After the fall-back, A
  renders every frame but its copy of a never-fully-rewritten accumulator still lacks B's contributions; TAA-like
  history recovers within a few frames, a simulation or a counter does not. Accepted and documented (6.5); the audit
  keeps running and shows it.

---

## 16. Risks

- Mesa's wait-before-signal switches the queue to threaded submission; on RADV this may add latency to every later
  submit on that queue. Mitigation: `WDB_AFR_DEP_WAIT=cpu`; the one-card run measures `reader_stall_us` and frame times
  both ways.
- Bit-exact equality across two cards is unmeasured; atomics or unordered reductions in a game's shaders make
  differences that are not dependencies. Mitigation: the exec=both audit measures the floor, `DELTA`/`PPM` absorb it,
  every result reports the size.
- Ordinal drift between runs (asynchronous creation) makes `ord=` rules miss; `AFR_PROFILE_UNMATCHED` shows it,
  `ord=*` or names are the fallback, but `ord=*` may select more images than intended.
- Invisible writes (bindless storage images written without a layout trace, BDA) leave the tracker claiming currency;
  `claim_broken` exposes them and `when=always` fixes them per image, at the cost of a transfer every frame.
- Memory aliasing (vkd3d-proton placed resources): a write into an aliasing resource changes a tracked image's bytes
  without an event; the audit shows it as `claim_broken`; not modelled in 2b.
- A copy-out on queue X races with the writer's next-frame writes to the same image on another queue Y (no cross-queue
  ordering of the layer's read); rare (the writer's next write to a transferred image is usually two frames later under
  `ab`), not handled.
- Slot exhaustion (32767 candidates per device) in very large games: counted, later images untracked.
- Memory: two transport slots per transferred image (about 2 x 57 MB for an FSR 2 history set at 1440p) plus
  `WDB_AFR_AUDIT_MAX_MB` per device.
- The added usage bits may disable compression for some formats on RDNA4, slowing the game on both devices; measured
  on the one-card run by comparing frame times with and without a profile.
- Darktide cannot exercise any of this before the second card (BDA forces `record_only` on one card), so the first
  real-game test of transfers and audits is on the two-card day; one-card coverage is `wdb_smoke` and vkcube only.
- D6 and P6 both want record-time image events; if they build separate hooks the hot recording path pays twice and the
  two may disagree on keys. Section 13 names the shared interface; the integrator must pick one owner.
