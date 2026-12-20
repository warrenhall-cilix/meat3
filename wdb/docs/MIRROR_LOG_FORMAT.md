# Mirror log format (WDB_MODE=mirror)

Same line grammar as `docs/RECON_LOG_FORMAT.md`: `<mono ns> T<tid>/<thread> <LEVEL> <TAG> key=value ...`; values contain no
spaces except inside double quotes; `-` means absent. Other mirror work packages append their sections below.

## Device B bring-up and topology (src/layer/mirror/icd.cpp, topology.cpp)

### `MIRROR_ICD` (INFO; WARN on failure; once per bring-up)

`MIRROR_ICD path=<icd .so> iface=<n> selected=<icd index>:<physical device index> b_bdf=<BDF|-> match=<ok|reason>`

- `path`: the ICD object found loaded in the process (dl_iterate_phdr) and referenced with `dlopen(RTLD_NOLOAD)`.
- `iface`: the loader/ICD interface version negotiated (>= 5 required; 7 is requested).
- `selected`: index of the chosen ICD among the loaded ICD objects, and of B among that ICD's physical devices.
- `b_bdf`: B's PCI address from VK_EXT_pci_bus_info (`-` without it, e.g. lavapipe).
- `match`: `ok`, or a comma separated list (no spaces) of what differs between A and B: `deviceID(..!=..)`, `vendorID(..)`,
  `driverVersion(..)`, `driverUUID`, `memory(types=a/b,heaps=a/b)`, `memtype<i>`, `memheap<i>`, `limit:<name>(a!=b)`. A mismatch
  returns `identity_mismatch` to the caller (WP4 decides on pass-through).
- On failure: `MIRROR_ICD path=- iface=- selected=- b_bdf=- match=error:<code> detail="..."`. Codes: `not_implemented` (dlmopen
  isolation), `no_icd`, `no_matching_icd`, `bad_gpu_b_spec`, `gpu_b_not_found`, `no_second_device`, `identity_mismatch`,
  `instance_failed`, `device_failed`, `bad_input`, and under `WDB_TEST_CHAOS=1` `chaos_no_b`, `chaos_ambiguous_b`,
  `chaos_a_integrated`, `chaos_conflict` (see "Chaos mode"). Under chaos an identity mismatch is not an error (`MIRROR_CHAOS`).
  `no_second_device` also when `WDB_GPU_B` names A itself without `WDB_TEST_SAME_DEVICE=1` (detail `WDB_GPU_B=<bdf> names device A
  itself ...`; 2026-11-18: two cards never become one card twice through a stale `WDB_GPU_B`). Without `WDB_GPU_B`, B is the first
  device of A's ICD that is not A (by PCI address, else deviceUUID) with A's deviceID and driverVersion: on two identical cards the other
  card, never A and never an iGPU (another deviceID), whatever the order or the application's instance shows (it may hide B).

### `MIRROR_ICD_DIAG` (INFO; a block, one line per item)

| Line | Keys |
|---|---|
| `MIRROR_ICD_DIAG candidate` | `path`, `build_id`, `skipped="reason"`: an ICD object that could not be brought up |
| `MIRROR_ICD_DIAG icd` | `path`, `build_id` (GNU build-id from the ELF note; `-` if none), `iface`, `icds_loaded`, `icd_index`, `b_phys_index`, `select_how` (`bdf`/`deviceUUID`/`ids`/`driver`), `b_how` (`bdf`/`same-device-bdf`/`same-device-uuid`/`rule`), `gpdpa` (vk_icdGetPhysicalDeviceProcAddr offered), `enabled_exts` (count of non-WSI instance extensions enabled on the private instance) |
| `MIRROR_ICD_DIAG device side=A\|B` | `name`, `vendor`, `device`, `type`, `api`, `driverVersion`, `driverID`, `driverName`, `driverInfo`, `mesa` (driverInfo when it names Mesa), `driver_ver` (appended 2026-11-18: `driverVersion` decoded with the driver's own packing, NVIDIA's proprietary driver 10.8.8.6 bits as `615.78.8.0`, everything else VK_MAKE_VERSION's 10.10.12 as `26.2.4`; NVIDIA is recognised by driverID 4, else by vendor `0x10de`). This pair of lines is the stable record of each side's driver: name, driverID, version, vendor and device ID. When the bring-up fails after A was queried, the `side=A` pair is logged after the failing `MIRROR_ICD ... match=error:` line, so A's driver is in the log even when no B was found |
| `MIRROR_ICD_DIAG ids side=A\|B` | `driverUUID`, `deviceUUID` (hex), `bdf`, `drm_primary`, `drm_render` (`major:minor` from VK_EXT_physical_device_drm, `-` if unavailable) |
| `MIRROR_ICD_DIAG memtype idx=<i>` | `A=<flags>/h<heap>/<hex>`, `B=...` side by side (flags: DL device-local, HV host-visible, HC coherent, HCH cached, LAZY, PROT) |
| `MIRROR_ICD_DIAG memheap idx=<i>` | `A=<bytes>/<flags hex>`, `B=...` |
| `MIRROR_ICD_DIAG probe name=<p>` | `result=<yes\|no\|unknown\|skipped>/<VkResult name>`, `vk=<int>`, `note="..."`. Probes: `bda_replay`, `va_overlap`, `hostptr`, `dmabuf`. The `bda_replay` note is `opaque=.. a_addr=.. b_addr=.. b_plain_addr=.. buf_opaque=..` (both appended 2026-11-18). `b_addr` is B's capture-replay buffer and `b_plain_addr` a plain buffer (no capture flag, as the pairing creates the app's buffers), each bound at offset 0 of B's memory replayed at A's capture address; `yes` needs both equal to `a_addr`, else `no` with `(B's address differs from A's)` or `(a plain buffer on B's replayed memory lands elsewhere)`. `buf_opaque` is A's buffer-level capture value, for the record only (RADV returns the buffer's device address, so it is non-zero on a healthy run). `bda_replay` answered `VK_ERROR_OUT_OF_DEVICE_MEMORY` (NVIDIA: the range is taken) is confirmed once A's block is freed: the note (after `buf_opaque=..`) gains ` confirm: A's block freed, B replay=<VkResult> b_addr=0x..` and the result is `no` when B then got exactly A's address (one shared VA space; `vk=` stays the first answer). Such a verdict is reused by later devices of the process with the same A and B device UUIDs (note prefix `cached from this process's first probe: `); a `yes` still needs both buffers on `a_addr` as above. Ruling 32: on NVIDIA proprietary with one physical device the probe is not run and the result is `no/not_probed` (`vm_basis=driver_rule`); `WDB_TEST_REPLAY_PROBE=skip` gives `skipped/...`, `force` runs it with the note prefix `WDB_TEST_REPLAY_PROBE=force: ` |

### `MIRROR_TOPOLOGY` (INFO; once per app device, after both devices exist)

`MIRROR_TOPOLOGY topology=<TwoCard|SameIso|SameShared> same_physical=<0|1> bda_replay_b=<yes|no|unknown> vm_isolated=<yes|no|unknown>
vm_basis=<replay|va_overlap|drm_fd|two_devices|none|got_isolate|driver_rule> conflict=<0|1> replay=<result/VkResult> va_overlap=<result/VkResult>
drm_heur=<yes|no|unknown> new_render_fds=<n> a_render=<major:minor|-> b_render=<major:minor|-> same_render_node=<0|1>
libdrm_dedup=<assumed|bypassed> libdrm=<path|-> symver=<version@file|unversioned|-> app_bda=<0|1> b_exec=<full|record_only>
b_exec_forced=<auto|full|record_only> host_rung=<dmabuf|hostptr|shadow|direct_a> hostptr=<result/VkResult> dmabuf=<result/VkResult>
lavapipe=<0|1> isolate=<off|noop|ran> hetero=<0|1>[ b_exec_reason=chaos_bda_unreplayed] pair_driver=<same|cross|-> b_icd=<same|other|->`
(one line; `b_exec_forced=ignored` when a forced full execution did not override `chaos_bda_unreplayed`).

- `vm_isolated` comes from the first available of: BDA capture/replay (`replay`), a VA overlap (`va_overlap`; overlap proves
  separate VMs, no overlap proves nothing), the DRM fd heuristic (`drm_fd`: same render node and a new DRM fd opened by B's
  bring-up => separate; no new fd => shared). The DRM fd heuristic rests on libdrm_amdgpu's per-node dedup and is applied only when
  A is an AMD device (vendor `0x1002`); on any other driver (NVIDIA's reaches the GPU through `/dev/nvidia*`) `drm_heur=unknown`
  (2026-11-18). `conflict=1`: a known replay result disagrees with a heuristic; replay wins.
  `unknown` is treated as shared. `libdrm_dedup=assumed`: libdrm_amdgpu is assumed to dedup devices per node within a process,
  so a second VkInstance on the same card is expected to share the first one's kernel VM (`SameShared`); `new_render_fds=0` is the
  corroborating evidence. With a successful WP12 GOT patch (`isolate=ran` and the window succeeded) the dedup is bypassed for B,
  so `libdrm_dedup=bypassed`, `vm_basis=got_isolate`, `vm_isolated=yes` and `topology=SameIso`. `libdrm` is the driver's libdrm
  file (dladdr of `amdgpu_device_initialize`), `symver` its `.gnu.version` on RADV's import; `isolate` is the isolation window's
  state (`off` not requested, `noop` two distinct cards, `ran` attempted - see `MIRROR_ISOLATE` for its verdict).
- `host_rung` is the device-level ceiling (`dmabuf`, then `hostptr`, only when its probe says `yes`; else `shadow`; lavapipe is
  always `shadow`). The rung actually used is per allocation: an allocation with DEVICE_ADDRESS is always shadowed, because RADV
  ignores opaqueCaptureAddress on fd/host-pointer import.
- `hostptr=skipped/... dmabuf=skipped/...` with `note="skipped: WDB_TEST_MEM=no_probe"` on the `MIRROR_ICD_DIAG probe` lines: the
  testing token skipped those two probes, so `host_rung` follows the rule for a probe that did not say `yes`.
- `host_rung=direct_a` when `b_exec=record_only` (unless `WDB_TEST_MEM=shadow`): B never executes, so its memory contents do not
  matter; every host-visible allocation is mapped from A's real memory with no shadow, no dirty tracking and no copies (a full-copy
  pass could otherwise overwrite GPU-written bytes in persistently mapped memory). This is the owner's single-card case.
- `b_exec`: `record_only` for SameShared when the app enables bufferDeviceAddress (unless `WDB_TEST_B_EXEC` forces it).
- `hetero` (`caps.hetero`): `1` when B is a different kind of physical device than A (chaos mode only, `IcdBringup::hetero`); always
  `0` outside `WDB_TEST_CHAOS=1`. Chaos exec (`docs/CHAOS_EXEC.md`): a hetero B executes. `b_exec=record_only` with
  `b_exec_reason=chaos_bda_unreplayed` when the application enables bufferDeviceAddress and the replay probe did not say `yes` (H11);
  `WDB_TEST_B_EXEC=full` does not override it and the line then says `b_exec_forced=ignored`. The probe lines under hetero:
  `va_overlap` `skipped: two cards`; `bda_replay` runs only for a pair that may replay addresses (same driver, both report
  capture/replay; B allocates its mapped memory type, `no_b_type` when there is none), else `skipped: hetero B, replay not allowed
  (H11)`; `hostptr` runs as on any pair (H7: each side imports with its own table); `dmabuf` runs only on a same-driver pair, else
  `skipped: cross-driver dma-buf CPU map (SIGBUS)` (the probe would CPU-map B's import of A's dma-buf: on the owner's pair, NVIDIA
  exporting and RADV importing, that read raises SIGBUS at every size measured; `docs/CHAOS_EXEC.md` 3.7 item 6). A probe whose B
  allocation does not fit `WDB_TEST_CHAOS_B_MAX_MB` notes `skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)` (`bda_replay` keeps
  `ran`, so it reads `unknown`). The stage 1 text `skipped: hetero B (stage 1)` is retired. With `WDB_TEST_XREPLAY=probe` (ruling 42)
  a cross-driver pair that qualifies runs the cross-driver probe instead, and `bda_replay` carries its result and note (below); a
  later device of the same pair in the process reuses it (`(cached)` at the end of the note). On `yes` the application's
  `b_exec=full`; on anything else `chaos_bda_unreplayed` as before.
- Appended (always): ` pair_driver=<same|cross|-> b_icd=<same|other|->`: under hetero whether A and B are the same driver (driverID,
  and driverUUID when both report one) and whether B came from another ICD; `-` outside hetero.

### `MIRROR_ICD_DIAG probe name=bda_replay_x` (INFO; chaos exec with `WDB_TEST_XREPLAY=probe` only, ruling 42; `topology.cpp`)

`MIRROR_ICD_DIAG probe name=bda_replay_x result=<yes|no|unknown|skipped> vk=<VkResult name|-> a_addr=0x<hex> b_addr=0x<hex>
b_plain_addr=0x<hex> a_driver=<driverID>:<driverName> b_driver=<driverID>:<driverName> note="..."`

Once per process per pair (both devices' UUIDs), at the first device creation that runs it; never with the knob unset. B is given
A's **device address** of a 64 KiB device-local block (a buffer bound at offset 0), not A's opaque value, as its opaque capture
address; `b_addr` is a capture-replay buffer bound at offset 0 of B's block, `b_plain_addr` a plain one. `yes` only when B's
allocation succeeded and both equal `a_addr` exactly; `no` on `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` (note ends `(B refused the
address)`) or any other address; `unknown` on another error. `result=skipped vk=-` (addresses 0) when the knob is set but a
condition failed; the note is the reason: `same_driver` (not logged when H11's own replay runs), `not_two_card`, `b_driver_unknown`,
`b_nvidia` (ruling 32: never with NVIDIA's driver as B), `b_not_radv`, `no_capture_replay`, `app_no_bda`, `not_created`. On the owner's
pair (RTX 5080 + RADV iGPU) it reads `result=no vk=VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS a_addr=0xe000000000` (`docs/CHAOS_EXEC.md`
section 14). After a `yes`, an allocation whose A block yields no device address is refused like a replay refusal: `MIRROR_ASSERT
BDA replay refused on B (no device address of A's block, cross-driver); ... (b_exec=record_only)` (ERROR, once per device).

### `MIRROR_ISOLATE` (INFO on ok / noop; ERROR on fallback; once per app device when `WDB_TEST_ISOLATE=got`; `src/layer/mirror/isolate.cpp`)

`MIRROR_ISOLATE mode=got result=<ok|fallback|noop> reason=<...> slots=<n> relocs=<sym:JUMP_SLOT|GLOB_DAT[:lazy][:relro],...>
calls=<n> init2_fail=<n> restored=<0|1> client=<unique|shared|unknown> client_how=<fdinfo|kcmp|-> b_client_id=<id|->
b_fd=<n> others=<n> va=<yes|no|unknown|skipped|-> libdrm=<path|-> symver=<...>` (one line; the `fallback`/`noop` form adds
`detail="..."` and omits the `b_client_id`/`b_fd`/`others` fields).

- `result=ok`: B's `vkCreateDevice` was routed through `amdgpu_device_initialize2(fd, false, ...)`, the slot was restored, and
  the run-time checks passed (`calls=1`, `init2_fail=0`, `client=unique`, and - added by `decide_report` - B replayed A's
  capture address at A's exact address). `topology=SameIso`, `vm_isolated=yes`, `b_exec=full` (or `record_only` when
  `WDB_TEST_B_EXEC=record_only` asks for it). `va` is the VA-overlap probe: supporting evidence, logged, never decisive.
- `result=fallback` (ERROR): `reason` is the first failing check and `b_exec` is forced to `record_only` (the `direct_a` rung).
  `reason` values: `no_slot` (no `amdgpu_device_initialize` GOT slot - static libdrm, or a non-RADV driver such as lavapipe),
  `no_init2` (libdrm too old to have `amdgpu_device_initialize2`, e.g. in an older pressure-vessel runtime), `interposed`
  (the slot held neither the driver symbol nor a `.plt` lazy stub), `mprotect` (could not make the RELRO page writable),
  `no_call` (the driver did not call `amdgpu_device_initialize` during B's `vkCreateDevice`, e.g. virtio), `init2_failed`
  (a routed `amdgpu_device_initialize2(fd, false)` failed and the original ran), `multi_call` (more than one routed call in
  the window: the verified handle may not be the winsys's), `restore` (a slot could not be written back; an extra ERROR names
  it - it keeps pointing at the hook, which calls the original on every thread: the designed safe state), `client_id_shared`
  (B's DRM file was not proven distinct - shared, or unknown: B's fd not in the `/dev/dri` snapshot, or no other amdgpu fd),
  `replay` (B did not replay A's capture address at A's exact address, or A gave no opaque address).
- `result=noop`: `WDB_TEST_ISOLATE=got` but A and B are two distinct cards, which already have separate VMs; nothing is patched.
- `relocs`: the patched slots and their relocation kind (`JUMP_SLOT`/`GLOB_DAT`), `:lazy` if the slot held a lazy-binding stub,
  `:relro` if in the read-only part of `PT_GNU_RELRO`. `client_how`: how distinctness was shown - `fdinfo` (drm-client-id) or
  `kcmp` (`KCMP_FILE`); node names are never compared (the libdrm "lookup failure = equal" quirk).

### `MIRROR_ISOLATE_SCAN` (INFO; once per window that found a slot, before the patch; `src/layer/mirror/isolate.cpp`)

`MIRROR_ISOLATE_SCAN path=<driver file> slots=<n> relocs=<as MIRROR_ISOLATE> at=<slot>=<value>,... plt=<lo>-<hi>
how="<plt source>" symver=<version@file|unversioned>`

- `at`: each slot's address and the value it held before the window (what restore writes back).
- `plt` / `how`: the `.plt`/`.plt.sec` range used to recognise an unbound lazy-binding stub, and where it came from:
  `plt=shdr` (the file's section headers), `plt=none (shdr)` (the file has no PLT), `plt=exec_segment (no section headers)` (the
  weaker fallback: any value inside the driver's own code counts as a stub), or `plt=unknown`.

## Chaos mode (WDB_TEST_CHAOS=1; src/layer/mirror/icd.cpp, chaos.cpp, instance.cpp)

Test-only. A physical device that is not identical to A (the CPU's iGPU; with `WDB_GPU_B` on any ICD) becomes B and the layer reports
how it differs from A. Chaos exec (`docs/CHAOS_EXEC.md`, stage 1): a hetero B is created and executes through the memory-type and
queue maps, the application sees the intersection, and every B failure degrades B. Design:
`docs/DESIGN.md` "Chaos mode". The report is emitted **once per process**, by the first instance whose bring-up reaches it, at `vkCreateInstance`, after B's private
instance exists; a game creates several instances and each later one logs only its `MIRROR_CHAOS` line with `report=already_logged`.

### `MIRROR_CHAOS` (INFO; once per bring-up under chaos; the first one of the process owns the report)

`MIRROR_CHAOS a=<name,bdf,devid,type> b=<name,bdf,devid,type> diff=<ok|compare_identity summary> policy=<exec|mirror>[ report=already_logged] b_icd=<same|other>`

- `a` / `b`: comma separated fields of the two physical devices: device name (spaces, commas and quotes replaced by `_`), PCI
  address from VK_EXT_pci_bus_info (`-` without it), `0x` device ID, and the Vulkan device type (`discrete`, `integrated`,
  `virtual`, `cpu`, `other`).
- `diff`: `compare_identity(A, B)`, the same comma separated list as `MIRROR_ICD match=` (`ok` when identical). Under chaos a
  mismatch is evidence, not refusal: the pair is kept (`IcdBringup::hetero`).
- ` report=already_logged` is appended on every bring-up after the first in the process: its `CHAOS_DIFF` block was written by the first.
- `policy=exec` when the pair differs (hetero: chaos exec, B executes through the pair; was `report` before chaos exec);
  `policy=mirror` when B is identical to A (the normal mirror path continues).
- `b_icd`: `other` when B is enumerated by another ICD than A (H2: `WDB_GPU_B` names a device no loaded A-side ICD has; such a B is
  always hetero), else `same`. Appended field.

### Chaos exec lines (`docs/CHAOS_EXEC.md` 5.5; src/layer/mirror/hetero.cpp, memory.cpp, device.cpp, sync.cpp)

| Line | Level, frequency | Format |
|---|---|---|
| `MIRROR_ICD_DIAG manifest` | INFO, per manifest considered (only when no loaded ICD enumerates `WDB_GPU_B`) | `MIRROR_ICD_DIAG manifest path=<json> library=<so> loaded=<0\|1> devices=<n>[ skipped=<cpu_icd\|other_vendor\|already_candidate\|dlopen_failed\|"bring-up text">]` |
| `MIRROR_CHAOS_MAP memtype` | INFO, once per process, one per A type | `MIRROR_CHAOS_MAP memtype a=<i> a_flags=<flags>/h<heap> b=<j\|none> b_flags=<flags>/h<heap>\|- how=<equal\|class\|none> class=<device\|upload\|readback\|refused>` (flag names as in `MIRROR_ICD_DIAG memtype`; `class` from A's flags) |
| `MIRROR_CHAOS_MAP queue` | INFO, once per process, one per A family | `MIRROR_CHAOS_MAP queue a_family=<i> a_flags=<G\|C\|T\|SB\|VD\|VE\|OF> a_count=<n> b_family=<j\|none> b_flags=<..>\|- b_count=<n>\|-` |
| `MIRROR_CHAOS_MAP queue_slot` | INFO, per A queue the application fetches | `MIRROR_CHAOS_MAP queue_slot a=<family>:<index> b=<family>:<index>\|none shared=<0\|1>` (`shared=1`: another A queue maps to the same B queue) |
| `MIRROR_CHAOS_INTERSECT` | INFO, per instance | `MIRROR_CHAOS_INTERSECT api=<x.y.z> exts_a=<n> exts_b=<n> exts_shown=<n> hidden_b_missing=<n> hidden_unmergeable=<n> limits_changed=<n> unmerged=<Struct.member,...\|-> nonpow2=<Struct.member,...\|->` |
| `MIRROR_CHAOS_UNMERGED` | WARN, once per sType per process | `MIRROR_CHAOS_UNMERGED stype=<name> in=<command>`: an output struct the layer has no merge table for; A's value stands |
| `MIRROR_CHAOS_CHAIN_DROPPED` | WARN, once per sType per process | `MIRROR_CHAOS_CHAIN_DROPPED stype=<name> reason=not_on_b`: a feature struct B cannot be asked about, dropped from B's device create info |
| `MIRROR_CHAOS_DEVICE_B` | INFO, per device | `MIRROR_CHAOS_DEVICE_B created=<0\|1> queues=<family:count,...> exts=<n> subgroup_force=<0\|1> replay=<0\|1> vk=<VkResult>` |
| `MIRROR_CHAOS_REQS` | INFO for the first 8 per device whose answers differ, DEBUG after | `MIRROR_CHAOS_REQS kind=<buffer\|image\|device_buffer\|device_image> a_size=<n> b_size=<n> size=<n> a_align=<n> b_align=<n> align=<n> a_bits=0x<x> b_bits=0x<x> bits=0x<x> dedicated=<0\|1>` |
| `MIRROR_CHAOS_LINEAR` | INFO for the first 8 per process, DEBUG after | `MIRROR_CHAOS_LINEAR image=0x<wrapper> format=<VkFormat> aspect=0x<x> mip=<n> layer=<n> a_offset=<n> b_offset=<n> a_row=<n> b_row=<n> a_array=<n> b_array=<n> a_depth=<n> b_depth=<n>`: the first subresource of a LINEAR image whose layouts differ on A and B (undefined pitches zeroed: arrayPitch of a non-array image, depthPitch of a non-3D one). Bound to host-visible memory it degrades B (`chaos_linear_layout`) |
| `MIRROR_CHAOS_FAIL_POLICY` | WARN, once per process | `MIRROR_CHAOS_FAIL_POLICY requested=lost used=degrade` (under hetero every B failure degrades) |
| `MIRROR_CHAOS_BUDGET` | INFO, at device destroy and at a budget degrade | `MIRROR_CHAOS_BUDGET cap_mb=<n> used=<bytes> peak=<bytes> allocs=<n> why=<destroy\|degrade>` (what the layer allocated on B) |
| `MIRROR_EXT_DROPPED` | WARN | existing; new `reason=chaos_not_on_b device=B` (an extension the application enabled that B lacks: dropped for B only; A keeps it, B degrades where it cannot follow) |
| `MIRROR_CHAOS_STRICT` | WARN, once per process | `MIRROR_CHAOS_STRICT requested=1 used=0 reason=<fallback reason>`: `WDB_MIRROR_STRICT=1` is ignored for a failure of the chaos B (a `chaos_*` reason, or any once B is a mismatched device); the `MIRROR_FALLBACK` line that follows says `action=pass_through strict=0` |
| `MIRROR_B_DEGRADED` | ERROR | existing; under hetero every reason reads `chaos_<reason>` (`b_error` -> `chaos_b_error`, ...), and the new reasons `chaos_memtype_unmapped`, `chaos_reqs_unmapped`, `chaos_queue_unmapped`, `chaos_shared_queue_wait`, `chaos_b_budget`, `chaos_create`, `chaos_action`, `chaos_app_external`, `chaos_dedicated_size`, `chaos_linear_layout` (a LINEAR image with differing layouts bound to host-visible memory, `object=image:0x..`) |
| `MIRROR_FALLBACK` | ERROR | existing; new `reason=chaos_unmappable` with `detail=` (the pair gate); `chaos_report_only` retired |
| `MIRROR_STATS` | INFO | appended under hetero only: ` chaos_b_bytes=<n> chaos_b_peak=<n> chaos_reqs_differ=<n> chaos_sg_forced=<n> chaos_sg_unforced=<n> chaos_family_rewrites=<n>`; absent otherwise |
| `AFR_VERIFY` | INFO / ERROR (stage 3) | appended always: ` tol=<n> px=<n> diff_px=<n\|-> max_delta=<n\|-> flat=<0\|1> exact=<0\|1>` (`docs/AFR.md` 6.3; `WDB_AFR_VERIFY_TOL`, auto = 2 under hetero, 0 otherwise; at `tol=0` `diff_px` / `max_delta` are `-` on a mismatch) |
| `AFR_STATS` | INFO (stage 3) | appended always: ` verify_ok_tol=<n>` (frames that passed only by the tolerance) |
| `AFR_SWAPCHAIN` | WARN (stage 3) | existing; new `proxy=fail step=b_format vk=VK_ERROR_FORMAT_NOT_SUPPORTED` (B cannot make the proxy: AFR off, `reason=format`) and `step=b_budget` (B's budget refused the proxy memory: B degraded) |
| `AFR_RESULTS_INIT` | INFO (stage 3) | existing format; under hetero `ts=both` whatever `WDB_AFR_TS` says (B's timestamps are another clock) |
| `MIRROR_B_DEGRADED` (AFR sites) | ERROR (stage 3) | `reason=chaos_b_budget what=<afr_proxy\|afr_xfer\|afr_xfer_test> object=bytes:<n>`: the proxies, the transport's slots, the transport self-test's rig; `reason=chaos_b_error what=vkGetEventStatus` |

`MIRROR_CHAOS_MAP`, `MIRROR_CHAOS_INTERSECT` and `MIRROR_CHAOS_BUDGET` are exempt from `WDB_LOG_MAX_MB` (bounded, like the `CHAOS_DIFF` block).

### `CHAOS_DIFF` (INFO; one record per differing item; right after `MIRROR_CHAOS`)

`CHAOS_DIFF kind=<k> name=<item> a=<value on A> b=<value on B>` (values contain no spaces; `-` / `absent` = the item does not exist
on that side; `n/a` = the side's API version / extensions do not include the item, so it was not asked about). Each item is logged once per process. `kind`:

| kind | `name` | `a` / `b` |
|---|---|---|
| `ext` | device extension name | `1` / `0`: on A, missing on B (B-only extensions are not listed) |
| `feature` | `<VkPhysicalDevice...Features struct>.<member>`, every struct of the generated table (`gen::kFeatureStructs`), each chained alone through `vkGetPhysicalDeviceFeatures2` (`VkPhysicalDeviceFeatures` through `vkGetPhysicalDeviceFeatures`) | `1` / `0`: A has it, B lacks it. A struct appears again under an aliasing core struct (e.g. `...Vulkan12Features`) |
| `queue` | `family<i>.flags` \| `.count` \| `.timestampValidBits` \| `.minImageTransferGranularity`, or `family<i>` when the family exists on one side only (`present` / `absent`) | flags in hex, counts in decimal, granularity `WxHxD`; compared by family index |
| `mem_type` | `type<i>` | `<flags>/h<heap>` (flag names as in `MIRROR_ICD_DIAG memtype`: DL, HV, HC, HCH, LAZY, PROT), `-` if absent |
| `heap` | `heap<i>` | `<bytes>/0x<flags>` |
| `limit` | the limit compared by `compare_identity` (`maxImageDimension2D`, ...) | decimal |
| `subgroup` | `subgroupSize` \| `supportedStages` \| `supportedOperations` (VkPhysicalDeviceSubgroupProperties) \| `minSubgroupSize` \| `maxSubgroupSize` (VkPhysicalDeviceSubgroupSizeControlProperties; `-` on a side without it) | decimal; stages / operations in hex |
| `format` | `VK_FORMAT_...<.linear\|.optimal\|.buffer>` | the feature bits in hex; logged when A has bits B lacks. Formats: the core range 1-184 and the common extension formats (YCbCr 1.1, ASTC HDR, PVRTC, 4444, A1B5G5R5, A8, G8_B8R8_2PLANE_444 family) |
| `bda_replay` | `bufferDeviceAddressCaptureReplay` | `1` / `0` on each side, always logged (even when equal; not counted in the summary) |

### `CHAOS_DIFF_SUMMARY` (INFO; once, after the records)

`CHAOS_DIFF_SUMMARY exts=<n> features=<n> queues=<n> mem_types=<n> heaps=<n> limits=<n> formats=<n>`: the number of records per
kind (`limits` counts `limit` and `subgroup` records; `bda_replay` is not counted).

### `CHAOS_DIFF_SKIPPED` (WARN; per section that could not be queried)

`CHAOS_DIFF_SKIPPED side=<A|B> section=<name:reason>` (e.g. `features2:no_features2_command` on a 1.0 application without
VK_KHR_get_physical_device_properties2, `subgroup:api_below_1_1`). The records of that section are then incomplete.

### `MIRROR_CHAOS_ISOLATE_IGNORED` (WARN; once per process)

`WDB_TEST_ISOLATE=got` together with chaos: A and B are different physical devices, so isolation is a no-op (`TwoCardNoop`) and is
ignored.

Gating (what is asked of each device): a feature struct is chained only when the device can answer for it. The `VkPhysicalDeviceVulkanNNFeatures`
structs need min(instance API, device API) >= NN; every other struct needs its extension in the device's extension list or its promotion version
<= the device API (`FeatureStructInfo::requires_`, generated). Extension formats: YCbCr needs 1.1 or `VK_KHR_sampler_ycbcr_conversion`; ASTC HDR 1.3 or
`VK_EXT_texture_compression_astc_hdr`; 4444 / 444 2-plane 1.3 or `VK_EXT_4444_formats` / `VK_EXT_ycbcr_2plane_444_formats`; A1B5G5R5 / A8 1.4 or
`VK_KHR_maintenance5`; PVRTC `VK_IMG_format_pvrtc`. The subgroup size-control properties need 1.3 or `VK_EXT_subgroup_size_control` (`-` otherwise). A struct or
format only one side can be asked about is one record with `n/a` on that side (`name=<struct>`, the other side's value is the number of features set
in it, or the format's feature bits OR-ed; nothing is logged when it has none); neither side: nothing. Promoted features appear in a VulkanNN struct and in their
extension struct: every record is logged, the summary counts each once (the extension-struct duplicate of a member already reported by a VulkanNN struct is not
counted).

### Log cap

`MIRROR_CHAOS ` and every `CHAOS_DIFF ` / `CHAOS_DIFF_SUMMARY ` / `CHAOS_DIFF_SKIPPED ` line are exempt from the size cap (`WDB_LOG_MAX_MB`; prefix with its
delimiter, so `CHAOS_DIFFX` is not). The `CHAOS_DIFF` block is written once per process, by the first instance, at start-up. Worst case about 2300 lines
(roughly 450 KiB): up to 480 extension records, 645 feature members plus 275 n/a structs, about 40 queue, 48 memory (32 types + 16 heaps), 22 limit / subgroup
and 744 format records (248 formats x 3 tilings), plus the `bda_replay`, summary and skip lines. A real first run on the owner's pair is several hundred lines. The
only chaos line that repeats is one `MIRROR_CHAOS` line per later instance. Nothing grows after start-up, so the exemption cannot fill the disk.

### Chaos fallbacks (`MIRROR_FALLBACK`)

`reason=` is one of the following (the `detail="..."` field carries the text). The checks run in this order and the first to fail wins:
1. `WDB_TEST_ISOLATE=dlmopen` -> the ordinary `bring_up:not_implemented`, and a `WDB_TEST_ISOLATE` that is not none|got|dlmopen -> `bring_up:bad_input`
   (both before any chaos check, with or without chaos);
2. `chaos_conflict` (with `WDB_TEST_SAME_DEVICE=1`; `WDB_TEST_ISOLATE=got` is then not warned about);
3. A's ICD discovery: `bring_up:no_icd` / `bring_up:no_matching_icd`;
4. B selection: `bring_up:bad_gpu_b_spec` / `bring_up:gpu_b_not_found` (`WDB_GPU_B` malformed or matching no device of any ICD, loaded or
   from a manifest: the detail lists every ICD with its PCI addresses), `chaos_no_b` (A's ICD enumerates no other device and `WDB_GPU_B` is
   unset, or `WDB_GPU_B` names A), `chaos_ambiguous_b` (two or more candidates and no `WDB_GPU_B`; the detail lists their PCI addresses);
5. `chaos_a_integrated` (A is not `discrete` and `WDB_GPU_A` is unset);
6. `chaos_unmappable` (chaos exec: B differs from A and the pair gate refused it: A's graphics family maps to no B family, or no
   DEVICE_LOCAL / HOST_VISIBLE type of A maps; the detail says which). `chaos_report_only` is retired: a hetero pair executes.
An identical pair under chaos is not a fallback: it logs `policy=mirror` and the normal mirror path continues.

## Instance, device and object lifecycle (src/layer/mirror/instance.cpp, device.cpp, memory.cpp, objects.cpp, runtime.h)

### `MIRROR_INSTANCE` (INFO; once per instance)

`MIRROR_INSTANCE gpu_a=<index>/<count> name="<device name>" bdf=<BDF|-> api=<major.minor.patch> strict=<0|1> b_fail=<degrade|lost> wait_limit_ms=<n> b_lag_ms=<n>`

GPU A: the one physical device the application sees (`WDB_GPU_A`, else as `MIRROR_GPU_SELECT` below says). `api` is the
application's requested version. A 1.0 application without VK_KHR_get_physical_device_properties2 gives the layer no
vkGetPhysicalDeviceProperties2 to call on A (a validation layer below would flag it): A's identity then has no UUID / PCI bus.

### `MIRROR_GPU_SELECT` (INFO; WARN when several discrete GPUs competed; once per instance, just before `MIRROR_INSTANCE`)

`MIRROR_GPU_SELECT how=<knob|only_discrete|connected_display|boot_vga_discrete|first_discrete|boot_vga|first> a=<index> bdf=<BDF|-> name="<device name>" type=<discrete|integrated|virtual|cpu|other> candidates=<BDF,...|-> connectors=<BDF:n,...|-> [(several discrete GPUs: set WDB_GPU_A to choose)]`

Why GPU A is the card it is, chosen among the physical devices the application's own instance enumerates
(src/layer/mirror/policy.cpp `choose_gpu_a`): `knob` = `WDB_GPU_A` names it; otherwise `only_discrete` = the one
discrete GPU; with several discrete GPUs (ruling 53, the order meat3 and the kit scripts use too) `connected_display` =
the one with the most connected display connectors (`/sys/bus/pci/devices/<bdf>/drm/cardN/cardN-*/status` reading
`connected`; INFO, no hint), among equals (both with displays, or neither) `boot_vga_discrete` = the boot_vga one, else
`first_discrete` = the lowest PCI address (WARN level, with the hint); `connectors` (appended field) lists each
discrete candidate's connected-connector count as `<BDF>:<n>` when several competed, else `-`; with none `boot_vga` = the boot display device, else `first`. A card
enumerated twice (two ICDs) is one candidate. `candidates` lists the distinct discrete GPUs (`#<index>` for one
without PCI bus information), `-` when there are none. The boot display device is often the CPU's integrated GPU
while games run on the discrete card, which is why a discrete GPU wins over boot_vga.

### `MIRROR_FALLBACK` (ERROR)

`MIRROR_FALLBACK action=<pass_through|fail> reason=<text> strict=<0|1>[ detail="<text>"] (...)`. Device B could not be brought up
(instance or device level; `reason` is `bring_up:<code>`, `device_b:<code> vk=<VkResult>`, `gpu_a:<why>`, or under
`WDB_TEST_CHAOS=1` exactly `chaos_no_b` / `chaos_ambiguous_b` / `chaos_a_integrated` / `chaos_conflict` / `chaos_unmappable` (`chaos_report_only` is retired),
with the text in `detail`). `pass_through`: this instance / device runs without B (D3). `fail` (`WDB_MIRROR_STRICT=1`): the
create call fails.

### `MIRROR_DEVICE_CREATE` (INFO; once per device)

`MIRROR_DEVICE_CREATE exts_app=<n> exts_requested=<n> internal_added=<ext,...|-> bda_app=<0|1> bda_a=<0|1> bda_replay=<0|1> ext_host=<0|1> ext_dmabuf=<0|1> chain_dropped_b=<n>`

`exts_requested` counts what the application asked for, `exts_app` what it may keep; `internal_added` lists the extensions the
layer enabled on both devices (external memory / semaphore fd, dma_buf, host pointer) where both support them. `bda_*`:
bufferDeviceAddress enabled by the application / on A / with capture-replay on both. `chain_dropped_b`: pNext nodes of
unknown size not copied to B's create info.
In afr mode only, `internal_added` also ends with `VK_EXT_queue_family_foreign` when both devices support it (the Stage 2b
transport's FOREIGN queue-family ownership, `docs/stage2b/P2-transport.md` T5); mirror mode's list is unchanged.

### `MIRROR_SPARSE` (INFO once per process, DEBUG for later instances) and `MIRROR_SPARSE_DEVICE` (INFO; once per device)

Ruling 61 (`src/layer/mirror/sparse.{h,cpp}`, docs/DESIGN.md "D8 reversed: the sparse mirror"). At instance creation, after B's
bring-up:

`MIRROR_SPARSE knob=<mirror|hide> shown=<0|1> reason=<knob_hide|no_sparse|same_device|agree|mismatch|b_unknown> same_physical=<0|1> detail=<first difference|->`

`shown=1`: the application sees the sparse features, properties and per-format sparse properties, and every `vkQueueBindSparse` is
carried out on both devices. `reason`: `knob_hide` (`WDB_SPARSE=hide`), `no_sparse` (A has no `sparseBinding`), `same_device` (A
and B are one physical device: they agree by construction), `agree` (two devices compared equal), `mismatch` (two devices that
differ: `detail` names the first difference, `feature:<member>`, `property:<member>`, `limit:sparseAddressSpaceSize`,
`queue:sparse_binding_family`, `formats:count` or `format:<VkFormat>/type<n>/samples<n>`), `b_unknown` (B's queries could not be
made). Per device, at its creation:

`MIRROR_SPARSE_DEVICE shown=<0|1> reason=<as above> knob=<mirror|hide> app_enabled=<sparse features the application enabled, comma separated|->`

### `SIG_DEFER` (INFO; every active mode, recon included; `src/common/sigdefer.cpp`, ruling 47)

`SIG_DEFER result=<installed|rewrapped|already|no_handler|off|refused_resethand|refused_pin|install_failed> where=<init|device|swapchain> signo=3 prev_flags=0x<hex> siginfo=<0|1> onstack=<0|1> wraps=<n>`

The layer's wrapper around the application's SIGQUIT handler (Wine's thread-ending signal; DESIGN.md "Deferred thread exit").
Written once at layer initialisation whatever happened (`where=init`), then only when a later check at `vkCreateDevice` /
`vkCreateSwapchainKHR` (re)installs the wrapper (`rewrapped`: the application installed a new handler after the layer) or
refuses. `installed` / `rewrapped`: from now on a SIGQUIT that arrives while a thread is inside a layer call is deferred and
re-raised for that thread when it leaves the layer. `no_handler`: SIGQUIT was `SIG_DFL` / `SIG_IGN` (nothing installed; a
plain Linux program, or a process before Wine's set-up); `off`: `WDB_TEST_DEFER_SIGNAL=off`; `refused_resethand`: the
handler uses `SA_RESETHAND`; `refused_pin`: the layer could not keep itself mapped (RTLD_NODELETE) or create its pthread key.
`prev_flags`, `siginfo`, `onstack`: the application's handler as found (Wine: `0x1c000004`, `siginfo=1 onstack=1`). `wraps`:
installs so far in the process. Fields are only appended.

### Other lifecycle lines

| Line | Level | Meaning |
|---|---|---|
| `MIRROR_EXT_DROPPED ext=<name> reason=hidden_in_mirror_mode` | WARN | the application enabled a device extension the layer does not offer (D5 hides, internal-only extensions); it is removed from the create info |
| `MIRROR_DEVICE_CHAIN ...` | WARN | a pNext node could not be edited / copied (unknown structure): the BDA internal requirement is skipped, or the node is not given to B |
| `MIRROR_PNEXT_STRIPPED stype=<name> in=<cmd>` | WARN | first occurrence per sType of a not-allowed / unknown pNext structure stripped from a command (counted in `MIRROR_STATS`; under `WDB_MIRROR_STRICT=1` the call fails with VK_ERROR_FEATURE_NOT_PRESENT) |
| `MIRROR_PROC_NULL name=<command> why=<unmirrored\|gated>` | DEBUG | `vkGetDeviceProcAddr` returned null for a device command: `unmirrored` = the layer has no entry point for it (a gap if the application enabled the providing extension or core version), `gated` = it exists but its extension / core version is not enabled on the device. The loader asks for every device command it knows, so most lines are noise; filter by the application's own list (scripts/test-vkd3d-lavapipe.sh does this for vkd3d-proton) |
| `MIRROR_BAD_MAGIC in=<cmd>` | ERROR | once per process: a handle that is not a mirror wrapper of the expected type reached a command; it is dropped |
| `MIRROR_ASSERT <what> ...` | ERROR | at most 8 lines per process: buffer / image memory requirements differ between A and B, or B refused A's BDA replay address (the allocation is then not address-paired) |
| `MIRROR_B_DEGRADED reason=<b_lag_timeout\|b_error\|consume_timeout\|idle_timeout> what=<call> object=<kind:0xhandle\|-> vk=<VkResult> b_lag_ms=<n>` | ERROR | the one canonical line when device B fails under `WDB_B_FAIL=degrade` (D1): B receives no new work, A keeps running. Once. `object` names the fence / semaphore / queue / event the failing call was on (`-` when the caller has none, e.g. a bind). There is no separate `MIRROR_B_FAILED` line |
| `MIRROR_B_DEGRADED reason=live_off what=live_switch object=- vk=VK_SUCCESS b_lag_ms=<n> since_write_ms=<n\|-1> waited_presents=<n>` | INFO | the owner's switch (`WDB_LIVE=off` in the `WDB_CONFIG` file, docs/MEAT3.md section 9): B degraded at the application's present whatever `WDB_B_FAIL` says; not a failure (`b_failures` unchanged, `degrade_events` counted). `since_write_ms`: from the file's mtime to the switch. `waited_presents` (appended): under afr, the application's presents between `AFR_OFF reason=live_off` and this line (B is put to rest once nothing it owes is outstanding: `live_logic.h b_rest_after_live_off`); 0 in mirror, where B is degraded at the first present |
| `MIRROR_B_LOST reason=<as above> what=<call> object=<...> vk=<VkResult> policy=lost b_lag_ms=<n>` | ERROR | the same event under `WDB_B_FAIL=lost`: the failing call and every later one returns VK_ERROR_DEVICE_LOST. Once |
| `MIRROR_B_ABANDONED reason=<teardown_idle_timeout\|no_helper_thread\|test> budget_ms=<n> deferred_abandoned=<n> (...) pinned=<n> pin_failed=<n>` | WARN | vkDestroyDevice with a B that is not in use and did not go idle within the (bounded) teardown wait: its internal fences / stall objects, the `deferred_abandoned` destroys held back since B went out of use (invariant 22) and the device are not destroyed (the layer-side records are dropped). B's driver may keep running on its own threads for the life of the process, so `pinned` shared objects (the ICD, whatever B's entry points live in, the layer) are made `RTLD_NODELETE`, and B's private instance is kept (`MIRROR_B_INSTANCE_KEPT`). `pin_failed` > 0: an object could not be pinned (`MIRROR_B_PIN_FAILED`). `reason=test`: `WDB_TEST_B_ABANDON=1` skipped the wait. Absent in a healthy run |
| `MIRROR_B_INSTANCE_KEPT reason=abandoned_device (...)` | INFO | at vkDestroyInstance after a `MIRROR_B_ABANDONED`: B's private instance is not destroyed and its ICD reference is not dropped (a lavapipe or radv instance owns the physical-device state the abandoned device's threads use) |
| `MIRROR_B_PIN_FAILED object=<path> error=<dlerror>` | WARN | the abandon could not pin that shared object: a later dlclose by the loader may unmap code an abandoned B still runs |
| `MIRROR_B_DEFERRED_RELEASED reason=<b_idle\|teardown> released=<n> deferred_destroys=<n> (...)` | INFO | B is out of use and was found idle: the destroys, frees and resets held back since then (invariant 22) ran on B, oldest first (the application's order). `b_idle`: the non-blocking idle probe saw every B queue finish (once; later destroys go straight to B); `teardown`: the bounded drain at vkDestroyDevice (only when something was still queued). `deferred_destroys`: queued in total so far |
| `MIRROR_B_CALL_AFTER_DEGRADE (...)` | WARN | A call reached device B after it went out of use, other than a deferred destroy, the idle probe or the teardown drain: a gap in invariant 22. Logged once per process; every such call is counted in `MIRROR_STATS b_calls_after_degrade`. Absent in every run |
| `MIRROR_B_TEARDOWN vkDeviceWaitIdle on B returned <VkResult>; B objects destroyed anyway` | INFO | the same teardown when B answered with an error (device lost): destroyed regardless |
| `MIRROR_LEAK type=<VkObjectType name> live=<n>` and `MIRROR_LEAK total=<n>` | ERROR | at vkDestroyDevice of the last mirror device: wrapped objects of that type are still alive (the application leaked them). Absent when nothing leaked |

## Memory (src/layer/mirror/memory.cpp, dirty.cpp, instance.cpp)

Host-visible memory is paired per allocation (owner note 1). Each memory type is classified first (`memory.h classify_mem`, invariant
18): `upload` (host visible, not cached) is the only class that is shadowed or shared; `readback` (HOST_CACHED) and `refused` (host
visible plus DEVICE_COHERENT_AMD, DEVICE_UNCACHED_AMD, PROTECTED or RDMA_CAPABLE_NV) map A directly and leave B's copy private and stale.
Upload memory is a shadow with dirty tracking, written back to A and B before every submit by twin-diff (invariant 19: only the bytes that
differ from a private twin of what A and B were last given; GPU writes into the same pages survive); host-shared dma-buf / host-pointer
memory is an optimisation used only where the topology probe proved it.

### `MIRROR_DIRTY` (INFO; once per process, at the first device that needs a tracker)

`MIRROR_DIRTY backend=<uffd_async|uffd_sync|soft_dirty|fullcopy|diff> requested=<auto|name> as_requested=<0|1> flavour=<usermode|full|devnode|-> page_size=<n> kernel=<release> tried=<list>`

`MIRROR_DIRTY backend=none reason=direct_a` (once per device with a `direct_a` ceiling): no tracker is created, so no backend is
selected (no userfaultfd, no uffd handler thread). What the environment offers is then not reported by the layer; `uffd_probe`
(`run_stage0.sh`, host and pressure-vessel) reports it.

The dirty-page backend, decided once per process by a functional self-test of each candidate (auto order: uffd_async, uffd_sync,
fullcopy; `WDB_DIRTY` overrides). `soft_dirty` is never part of auto and never a fall-back: it has an unfixable scan-to-clear race (a
write between the pagemap scan and `clear_refs` is lost, and vkd3d-proton writes upload heaps concurrently with submits), so it is used
only with `WDB_DIRTY=soft_dirty`, which logs a one-time WARN `MIRROR_DIRTY soft_dirty was requested explicitly and is racy: ...`.
An explicit request falls to the backends below it (skipping soft_dirty unless it was the request). `diff` is a testing backend never
picked by auto. `tried` lists what failed and why
(no spaces; e.g. `uffd_async:open(usermode):Operation_not_permitted`). `as_requested=0` adds a WARN line
`MIRROR_DIRTY requested backend <name> is unavailable here (...); using <name>`. Other WARN / ERROR forms:
`MIRROR_DIRTY scan_failed backend=... reason=...` (a pass failed; every page of every mapped shadow is a write-back candidate from then
on), `MIRROR_DIRTY a shadow could not be tracked (...)` (all its pages are candidates on every pass), `MIRROR_DIRTY backend=none reason=acquire_failed (...)` (ERROR, once per device: not even fullcopy could be created; upload memory is
mapped from A directly and B's copy is stale, counted in `no_tracker_allocs`), `MIRROR_MEM a shadow could not be set up at allocation (vk=<n>)`
(once; that shadow is set up at the first map instead), then per such shadow `MIRROR_MEM alloc=<id> size=<n> init=snapshot_fallback (...)`:
A's contents (with what the GPU wrote since the allocation) are copied to the shadow, the twin and B instead of zeroing. A tracker refuses a
range that overlaps a registered one (`could not be tracked (overlaps a tracked range)`; should never appear).
Candidates are diffed against the twin (see `MIRROR_WB`), so a full-candidate pass is slow but still byte-exact.

### `MIRROR_MEM_INIT` (INFO; once per device)

`MIRROR_MEM_INIT host_rung_ceiling=<shadow|hostptr|dmabuf|direct_a> host_rung_basis=<why> b_exec=<full|record_only> test_mem_shadow=<0|1> no_shared=<0|1> dirty_tracking=<on|off> backend=<name|-> atom=<n> host_align=<n> budget_pct=<n> hide_rebar=<0|1> verify=<0|1> verify_sample=<n> test_b_corrupt=<0|1> cached_src=<0|1> hostptr_types=<0x mask|->`

The device-level ceiling from the topology probe (an allocation with DEVICE_ADDRESS is always shadowed, except under `direct_a`), the
non-coherent atom size used for flush / invalidate, and the memory-property settings in force. `host_rung_basis`: `b_record_only`
(B only records: `direct_a`), `lavapipe`, `dmabuf_probe`, `hostptr_probe`, `baseline` (nothing proven: shadow), `dmabuf_serialises` (two physical devices whose dmabuf probe passed and
hostptr probe did not: shadow, because the dma-buf rung is never used across two devices, topology.h `decide_host_rung`), `test_mem_hostptr` /
`test_mem_dmabuf` (forced by `WDB_TEST_MEM`), `hostptr_unusable` / `dmabuf_unusable` (the forced or probed rung lacks what it needs:
shadow). `test_mem_shadow=1`: `WDB_TEST_MEM=shadow` keeps the shadow path under record_only. `no_shared=1`: `WDB_TEST_MEM=no_shared`
or `shadow` caps every upload allocation at shadow; the ceiling printed here is the device-level one, before that cap, so
`host_rung_ceiling=dmabuf no_shared=1` (RADV) still shadows everything (`MIRROR_MEM shadow_allocs`). `dirty_tracking=off` under `direct_a`:
no tracker is created (`backend=-`, and `MIRROR_DIRTY backend=none reason=direct_a`). `hostptr_types` (appended 2026-11-18, kit-f):
under the hostptr ceiling, A's memory types a host-pointer import can hold, probed once per device on one page
(`vkGetMemoryHostPointerPropertiesEXT`, `host_import_logic.h` `hostptr_importable_types`); an upload allocation of any other type
goes straight to the shadow rung (`hostptr_rung_for_type`: counted `rebar_shadowed` / `host_shadowed`, no attempt, no fall-back
WARN). On RADV the ReBAR types (DEVICE_LOCAL|HOST_VISIBLE) are never in it: before, DXVK 2.5.1 paid an mmap and a failed import
per ReBAR allocation and logged `host rung hostptr fell back to shadow ... (hostptr_import_failed) ... class=rebar`. `-`: another
ceiling, or the probe failed (every type is attempted, as before).

### `MIRROR_MEM` (INFO; about once a second while shadows are mapped, and at device destroy with `why=destroy`)

`MIRROR_MEM why=<periodic|destroy> backend=<name|-> dt_ms=<n> passes=<n> dirty_pages=<n> dirty_bytes=<n> pages_per_pass_avg=<n> pages_per_pass_max=<n> scan_us_avg=<n> scan_us_max=<n> copy_us_avg=<n> mapped_regions=<n> shadow_allocs=<n> shadow_mib=<n> readback_allocs=<n> shared_allocs=<n> direct_allocs=<n> other_allocs=<n> rung_fallbacks=<n> flush_calls=<n> inv_calls=<n> inv_bytes=<n> inv_per_s=<rate> b_map_failures=<n> scan_failures=<n> wb=twin_diff cand_pages=<n> diff_bytes=<n> runs=<n> diff_us_avg=<n> diff_us_max=<n> diff_bytes_max=<n> wb_full_passes=<n> refused_allocs=<n> init_zero_us=<n> init_zero_us_max=<n> no_tracker_allocs=<n> cached_src=<on|off> cached_cbs=<n> cached_ranges=<n> cached_bytes=<n> cached_bytes_per_s=<rate> cached_overflows=<n> cached_lost=<n> cached_gpu_skipped=<n> cached_unpaired_allocs=<n> rebar_shared=<n> rebar_shadowed=<n> rebar_fallbacks=<n> rebar_other=<n> host_shared=<n> host_shadowed=<n> host_fallbacks=<n> host_other=<n> shadows_created=<n> shadow_created_mib=<n> shadow_mib_hwm=<n> init_zero_b_us=<n> init_zero_b_us_max=<n> dmabuf_allocs=<n> hostptr_allocs=<n> host_rung_used=<rung|none>`

Appended (pre-mortem 1 and 2; cumulative): what each host-visible allocation REALLY got, by memory class. `rebar_*` =
DEVICE_LOCAL|HOST_VISIBLE types (resizable BAR), `host_*` = HOST_VISIBLE without DEVICE_LOCAL (GTT). `_shared`: dmabuf / hostptr
rung; `_shadowed`: the shadow rung chosen up front (DEVICE_ADDRESS, ceiling shadow); `_fallbacks`: a shared rung was tried and failed,
so shadowed (on two cards a cross-device dma-buf import of a VRAM BO is seen by the importer as GTT only: expect `rebar_fallbacks`
there); `_other`: readback, refused, direct_a or no tracker. `host_rung=` in MIRROR_TOPOLOGY / MIRROR_MEM_INIT is the ceiling; these say
what the allocations got. The fallback WARN is logged once per (memory type, reason), with the type, flags and class; later ones
are DEBUG. `shadows_created` / `shadow_created_mib`: shadows made over the device's life (shadow + twin bytes); `shadow_mib_hwm`: the
largest live shadow + twin total (anonymous RAM); `init_zero_b_us` / `init_zero_b_us_max`: B's part of the zeroing (its memset
through B's mapping, a BAR on a second card), total and the slowest single shadow (`init_zero_us*` is A's and B's together).

Appended after those (w3-kitrun-fixes, the one dma-buf import rule): `dmabuf_allocs` / `hostptr_allocs`, the shared upload
allocations by rung, and `host_rung_used`, the rung the process's upload allocations really got (`dmabuf`, `hostptr`, `shadow`,
`hostptr+shadow` / `dmabuf+shadow` after fallbacks, `dmabuf+hostptr[+shadow]`, `none` without one). The kit's stage 1 summary, `tools/log2summary.py` and `tools/kit_report.py`
(the mirror table's host rung cell) read it.

Counters are for the interval since the previous line (a pass is one `mem_pre_submit`, host-side signal or unmap). `dirty_pages` /
`dirty_bytes` (= `cand_pages`) are the write-back candidates the dirty backend reported (page granular); `scan_us_*` the backend scan,
`copy_us_avg` the whole write-back (diff and copies). `wb=twin_diff`: the write-back method. `diff_bytes` / `runs`: the bytes that
differed from the twin and were written to A and B, and the runs they formed (a flush's write-back counts here too); `diff_us_avg` /
`diff_us_max`: time spent comparing (per pass / the slowest pass); `diff_bytes_max`: the largest pass. `wb_full_passes` (cumulative): passes
in which every page was a candidate (fullcopy backend, scan failure, untracked shadow; see `MIRROR_WB fallback`). `refused_allocs`
(cumulative, like the other `*_allocs`): allocations of a refused type (`MIRROR_MEM_REFUSE`). `shadow_mib` counts the shadows and their twins. `no_tracker_allocs` (cumulative): upload allocations mapped from A directly because no dirty tracker exists. `init_zero_us` / `init_zero_us_max`
(interval): time spent zeroing A and B when shadowed allocations were made (at `vkAllocateMemory`, invariant 19), total and the slowest single shadow.
`readback_allocs`: HOST_CACHED allocations mapped straight from A (B's copy is stale). `shared_allocs`: dma-buf / host-pointer
allocations. `direct_allocs`: host-visible allocations mapped straight from A under `direct_a` (record_only B). `rung_fallbacks`: a shared allocation that fell back to shadow (WARN `MIRROR_MEM host rung <rung> fell back to shadow ...`).
`cached_*` (Stage 2b P10, DECISIONS ruling 27; interval, like the pass figures): CPU-written cached memory copied to B at submit
(`mem_cached_src_submit`). `cached_src`: whether the device does it (`WDB_CACHED_SRC=auto` and B executing work at creation; the same
as `MIRROR_MEM_INIT cached_src=`). `cached_cbs`: submitted command buffers that listed source ranges; `cached_ranges` / `cached_bytes`:
ranges and bytes copied from A's mapping to B's, with the byte rate; `cached_overflows`: submitted command buffers whose list
overflowed (a command with more than 16 regions or with bytes that cannot be computed listed its buffer's whole bound range, or a
full list of 64 took the hull of an allocation's ranges); `cached_lost`: ranges that found no room in a full list (B's copy of them
stays stale; WARN `MIRROR_CACHED_SRC lost ...` once per process; also a command buffer whose GPU writes into such memory overflowed
its list of 16). `cached_gpu_skipped`: listed ranges cut short or left out because GPU work wrote those bytes (an earlier command of
the same command buffer, or a submit not yet known finished on A: no host wait that began after it has returned); B has its own
bytes there. `cached_unpaired_allocs` (total): readback-class allocations that could not be mapped whole on A and B while the
device copies cached sources (B's copy of every source in them stays stale; WARN `AFR_RB_PAIR_FAIL` once). Without a mapped shadow (no dirty pass) the periodic line is
written from the submit that copied ranges, at most once a second.
`inv_*`: `vkInvalidateMappedMemoryRanges` on shadows (a three-way merge under the region's write-back lock: A copied to the twin and the shadow except where the shadow holds CPU writes not yet written back), with the rate. `b_map_failures` / `scan_failures`
should be 0.

### `MIRROR_MEM_TOTAL` (INFO; at device destroy)

`MIRROR_MEM_TOTAL passes=<n> dirty_pages=<n> dirty_bytes=<n> scan_ms=<n> copy_ms=<n> flush_calls=<n> flush_pages=<n> inv_calls=<n> inv_bytes=<n> verify_pages=<n> verify_mismatch_a=<n> verify_mismatch_b=<n> host_signal_passes=<n> cand_bytes=<n> diff_bytes=<n> runs=<n> diff_ms=<n> wb_full_passes=<n> refused_allocs=<n> scan_us=<n> diff_us=<n> verify_skipped_gpu_pages=<n> cached_cbs=<n> cached_ranges=<n> cached_bytes=<n> cached_overflows=<n> cached_lost=<n> cached_copy_us=<n> cached_gpu_skipped=<n> cached_unpaired_allocs=<n>`

Whole-run totals. `cand_bytes`: bytes of the candidate pages handed to the write-back (passes and flushes); `diff_bytes` / `runs`: what was
actually written to A and B; `diff_ms`: time spent comparing; `scan_us` / `diff_us`: the backend scan and the comparison in microseconds (for short runs). `host_signal_passes`: dirty passes run for `vkSetEvent` / `vkSignalSemaphore(KHR)` (a host-side signal can release GPU work that
reads upload memory written after the last submit; vkd3d-proton signals `ID3D12Fence` from the CPU this way). `verify_*` are 0 unless `WDB_TEST_MEM=verify`: after every pass each shadow page holding data is compared with the
real memory on A and B; a mismatch is a page the tracker missed (also logged as `MIRROR_ASSERT shadow page differs ...`).
`verify_skipped_gpu_pages`: pages not compared because the GPU-write detector marked them (a detected GPU write, or a storage
descriptor some shader may write, covered the page; the GPU's bytes are not the shadow's). `cached_*`: the whole-run totals of
`MIRROR_MEM`'s Stage 2b P10 fields; `cached_copy_us`: time spent in the copies (and B's flushes).

### `MIRROR_WB` (DEBUG per write-back; INFO when the diff took over 2 ms; ERROR once for the fall-back)

`MIRROR_WB why=<submit|host_signal|flush|unmap> cand_pages=<n> diff_bytes=<n> runs=<n> regions=<n> scan_us=<n> diff_us=<n> copy_us=<n>`

One twin-diff write-back that had candidates (`src/layer/mirror/writeback.h`): the candidate pages the backend reported, the bytes that
differed from the twin and were copied (shadow -> twin -> A, B; flushed for non-coherent types), the maximal runs they formed (an equal byte
always ends a run), the regions written, and the times (scan 0 for a flush). Logged at DEBUG; promoted to INFO when `diff_us` > 2000.

`MIRROR_WB fallback=all_pages cand_mib=<n>` (ERROR, once per device): the first pass in which every page of a mapped shadow was a candidate
(`WDB_DIRTY=fullcopy`, a failed scan, an untracked shadow). Still byte-exact, but every candidate page is read and compared on every pass;
counted in `wb_full_passes`.

Twin-diff only sees bytes the CPU changed: a CPU write that restores a byte's previous value after the GPU modified it is never sent (the
shadow still equals the twin). That is safe only for memory the GPU never writes (the D3D12 UPLOAD contract), which is why readback memory
is never shadowed (docs/DESIGN.md invariant 18).

### `MIRROR_MEM_REFUSE` (WARN; once per memory type; DEBUG under `direct_a`)

`MIRROR_MEM_REFUSE type=<index> flags=0x<property flags> reason=<device_coherent_amd|device_uncached_amd|protected|rdma_capable_nv|test_refuse> (...)`

A host-visible type that is never shadowed or shared: A maps its real memory directly, B's copy is private and stale (the readback
mechanics). `reason` is the (lowest) refusing property bit, or `test_refuse` for `WDB_TEST_MEM=refuse`. Counted in `refused_allocs`; under
`WDB_VERIFY` such allocations are never compared. Under a `direct_a` ceiling (one card, B records only) every type is mapped from A anyway:
the line is DEBUG (`direct_a: ... not counted`), and the allocation counts in `direct_allocs`, not `refused_allocs`.

### `MIRROR_BUDGET` (INFO; rate limited)

`MIRROR_BUDGET src=<props|budget> pct=<n> same_device=<0|1> hide_rebar=<0|1> rebar_types_hidden=<n> heaps=<n> h<i>_real_size=<n> h<i>_size=<n> [h<i>_real_budget=<n> h<i>_budget=<n> h<i>_usage=<n>]`

D7: what the application is shown against what A's driver reports, for `vkGetPhysicalDeviceMemoryProperties*` (first four calls,
then every 30 s) and the VK_EXT_memory_budget query (at most every 2 s). Heap sizes and budgets are scaled by `pct`
(`WDB_BUDGET_PCT`; default 50 when A and B share one GPU, else 100; the owner's fallback is 75). `WDB_HIDE_REBAR=1` removes the
host-visible / coherent / cached bits of device-local types (default 0: ReBAR stays visible).

Appended (pre-mortem 3): ` pct_host=<n>`, the percentage applied to heaps that are not DEVICE_LOCAL (RADV's GTT heap). On two
physical devices both cards draw on one system RAM (B's mirrors of readback / GTT memory, B's AFR proxies and transport slots,
the shadows and twins), none of which A's driver counts, so the conservative rule shows those heaps at the lower of `pct` and
50; DEVICE_LOCAL heaps keep `pct`. `WDB_BUDGET_PCT_HOST` (1-100) overrides. On one card `pct_host` equals `pct` (unchanged).
The rule is decided at instance creation from the identity (two physical devices), before b_exec is known: a two-card run
whose B only records (refused BDA replay) is budgeted conservatively too.

### `MIRROR_INSTANCE_EXT` (INFO; once per instance)

`MIRROR_INSTANCE_EXT added=VK_KHR_get_physical_device_properties2 reason=app_api_below_1_1 api=<major.minor.patch> (...)`

The application asked for an API below 1.1 and A's instance supports the extension: the layer enabled it internally so A's identity
can be queried. The application does not see it.

### `MIRROR_ASSERT` (memory forms)

`MIRROR_ASSERT` also covers: buffer / image memory requirements that differ between A and B for a shared-host binding; B refusing A's
BDA replay address (the allocation is then a non-replayed B allocation and the device runs with `b_exec=record_only`, logged with
the address); a shadow page that differs from the real memory under `WDB_TEST_MEM=verify` (pages the GPU-write detector marked are
skipped); `MIRROR_ASSERT shadow_gpu_write` (see "GPU-write detector" below); and `MIRROR_ASSERT readback/refused memory classified as <shared|shadowed>` (invariant 18; must never appear).

### `WDB_TEST_MEM` (testing; comma separated)

`shadow_cached` classifies HOST_CACHED types as upload, so they are shadowed too (lavapipe has no other host-visible type), and the layer
copies the types it reclassifies as non-coherent (flush / invalidate of the real ranges); `refuse` makes every upload type refused (A direct,
B stale; with `shadow_cached` nothing is shadowed); `no_shared` caps the ceiling at shadow per allocation (never dmabuf / hostptr); `noncoherent` treats shadowed types as
non-coherent (exercises the flush path) and shows them to the application without HOST_COHERENT, so that an application that obeys the spec
flushes and invalidates (without it, `shadow_cached` leaves a coherent-only reader with stale data, see below). With `shadow_cached` a shadow
starts as A's current contents at allocation; `verify` as above; `hostptr` / `dmabuf` force that rung as the ceiling when its probe passed;
`shadow` (a whole token: `shadow_cached` does not imply it) means the shadow rung (2026-11-17): it keeps the normal ladder when B only
records, instead of `direct_a`, and caps the shared rungs exactly as `no_shared` does, so the shadow path is taken on a driver whose
dma-buf or host-pointer probe passes too (RADV; before, the ladder then chose `dmabuf` and nothing was shadowed). `no_probe` skips the
host-pointer and dma-buf probes (`MIRROR_ICD_DIAG probe ... result=skipped/... note="skipped: WDB_TEST_MEM=no_probe"`); the host rung then
follows the rule for a probe that did not say yes (`shadow`, `direct_a` under record_only) and `hostptr` / `dmabuf` force nothing. It
exists to tell the probes apart from the rest of the layer in an exit-time abort (DESIGN.md, 2026-11-17). All items are whole tokens.
`dirty_init` fills A and B with 0xA5 before a shadow is initialised and always uses the zeroing
initialisation (also with `shadow_cached`), so a test sees garbage if the layer ever skipped invariant 19's initialisation.
With `shadow_cached` an application that reads GPU-written host-coherent memory without `vkInvalidateMappedMemoryRanges` sees stale
data, by design: GPU-written coherent non-cached memory reaches a shadow only through invalidate.

## `MIRROR_STATS` (src/layer/mirror/stats.cpp)

INFO, at most once a second while submits happen, and once at vkDestroyDevice (`why=destroy`). One line:

`MIRROR_STATS why=<periodic|forced|destroy> dt_ms=<since the previous line> up_ms=<since the first mirror device was created> b_state=<healthy|degraded|lost> b_exec=<full|record_only> record_only=<0|1> a_submits=<n> b_submits=<n> b_submits_sync_only=<n> b_cmdbufs_dropped=<n> b_waits_elided=<n> b_consumes=<n> drops_total=<n> drop_<reason>=<n>... pnext_stripped=<n> pnext_stripped_types=<n> arena_hwm=<bytes> wait_slices=<n> wait_timeouts=<n> b_failures=<n> degrade_events=<n> deferred_destroys=<n> deferred_released=<n> b_calls_after_degrade=<n> b_lag_samples=<n> b_lag_p50_us=<n> b_lag_p99_us=<n> b_lag_max_us=<n> device_lost_a=<n> device_lost_b=<n> dirty_backend=<name|-> dirty_pages_per_submit=<f> dirty_bytes_per_submit=<n> dirty_pages_total=<n> dirty_bytes_total=<n> budget_pct=<n> shadow_gpu_writes=<n> shadow_gpu_writes_xfer=<n> shadow_gpu_writes_image=<n> shadow_gpu_writes_xfb=<n> shadow_storage_binds_ro=<n> shadow_storage_binds_rw=<n> shadow_storage_binds_unknown=<n> shadow_uav_binds=<n> shadow_storage_rw_transitions=<n> bda_writes=unobservable verify=<0|1> verify_ok=<n> verify_twin_bytes=<n> verify_mismatch=<n> verify_skipped=<n> live=<on|off|off_restart_needed> drop_present_image=<n> drop_present_scope=<n> drops_unexpected=<n> bda_replay_paired=<n> bda_replay_refused=<n> bda_replay_oom=<n> upload_dmabuf_allocs=<n> upload_dmabuf_mib=<f> upload_hostptr_allocs=<n> upload_hostptr_mib=<f> upload_hostptr_relaxed=<n> upload_shadow_allocs=<n> upload_shadow_mib=<f> drops_after_degrade=<n> vsync=<app|off|on> vsync_present_rewrites=<n> sparse=<shown|hidden> sparse_bind_calls=<n> ... sparse_excluded_transfer=<n>`

- `a_submits`: queue submits sent to A (vkQueueSubmit/2 calls). `b_submits`: submits that reached B, including the present
  "consume" submits. `b_submits_sync_only`: of those, the ones without command buffers (record_only, nothing recorded on B, or a
  consume submit). `b_cmdbufs_dropped`: command buffers left out of a B submit (record_only, or not recorded on B).
  Per command: the `MIRROR_DROPS` line below follows every `destroy` or `forced` `MIRROR_STATS` line with drops.
- `b_waits_elided` (the dropped-B-waits counter): binary semaphore waits not submitted to B because the semaphore is not pending
  there (invariant 13; the swapchain acquire signals on A only). `b_consumes` (the consume-submit counter): B submits that consume a
  semaphore a present consumed on A only.
- `drops_total` and `drop_<reason>`: commands (or array elements) not executed on B, per reason: `missing_on_B`, `missing_on_A`,
  `scope_suppressed`, `shared_host_dst`, `b_not_active`, `no_state`, `bad_magic`, `pnext_strict`, `oom`, `no_entry_point`,
  `unsupported`, `b_out_of_use` (B degraded or lost: host-side actions and recorded commands skip B's half, invariant 22). `drop_shared_host_dst` is the one that is explicitly wanted visible: writes into host-shared memory B must not
  repeat; it is always printed, also when zero. Swapchain images exist on A only, so views / framebuffers of them and the render
  scopes that use them show up as `missing_on_B` / `scope_suppressed`.
  Worked example (RTX 5080, 2026-11-18): every 300-frame mirror run of `afr_gamelike` and of DXVK `d3d11_tri` ends with
  `drops_total=1504 drop_missing_on_B=904 drop_scope_suppressed=600`, whatever the load; `MIRROR_DROPS` splits it as
  `vkCreateImageView:missing_on_B=4` (one view per swapchain image), and per frame one `vkCmdBeginRendering:missing_on_B`
  (the final pass renders into a swapchain view), its `vkCmdDraw` and `vkCmdEndRendering` as `scope_suppressed` (the scope
  whose opener was dropped) and two `vkCmdPipelineBarrier`/`2:missing_on_B` (the swapchain image to the attachment layout and
  to PRESENT_SRC): 4 + 300 x 5 = 1504, all on presentation images, expected in mirror mode. These counts do not yet tell a
  presentation-image drop from a real one (open: an appended split such as `drop_present_image=`).
- `pnext_stripped`: total strips; `pnext_stripped_types`: distinct sTypes stripped.
- `arena_hwm`: highest live bytes of any thread arena, sampled at begin / end / submit / present (not exact: a peak inside a
  command can be missed).
- `wait_slices`: blocking calls of the sliced waits (50 ms; A phase and B phase of app waits, internal waits); `wait_timeouts`:
  waits where B exceeded `WDB_B_LAG_MS` (app waits, status polls, idle) or an internal wait hit `WDB_WAIT_LIMIT_MS`; `b_failures`:
  times B was declared failed (`MIRROR_B_DEGRADED` or `MIRROR_B_LOST`); `degrade_events`: times D1 switched B off (`MIRROR_B_DEGRADED`).
- `deferred_destroys` / `deferred_released` (this device): destroys of B objects held back because B was out of use (degraded or
  lost) and might still be executing work that names them (invariant 22), and how many of them have run on B since it was found idle
  (`MIRROR_B_DEFERRED_RELEASED`). Both 0 in a healthy run. At `why=destroy` the difference is what teardown abandoned with B
  (`MIRROR_B_ABANDONED deferred_abandoned=`).
- `b_calls_after_degrade` (process): calls that reached B while it was out of use, other than the deferred destroys, the idle
  probe, the teardown drain and calls already in flight (gate passed before the degrade, a create's rollback, a B wait slice
  under way) (`MIRROR_B_CALL_AFTER_DEGRADE`). Always 0; anything else is a bug.
- `dirty_backend`: the dirty-page backend (`-` before a device exists). `dirty_pages_per_submit` / `dirty_bytes_per_submit`: candidate pages the dirty
  passes handed to the write-back / bytes the twin-diff actually wrote to the real mappings (`diff_bytes`, flushes included), per `vkQueueSubmit*` on A, over the interval since the previous `MIRROR_STATS` line (rolling); `dirty_*_total`
  are cumulative. `budget_pct`: the percentage of the heap sizes / budget shown to the application (D7).
- `shadow_gpu_writes`: definite GPU writes A records into a buffer / image bound to upload-class memory, whatever the rung (GPU-write
  detector, below); the total of `shadow_gpu_writes_xfer` (transfer destinations: `vkCmdCopyBuffer*`, `CopyImageToBuffer*`,
  `CopyQueryPoolResults`, `FillBuffer`, `UpdateBuffer`, `WriteBufferMarker*`), `shadow_gpu_writes_image` (image destinations and
  rendering attachments) and `shadow_gpu_writes_xfb` (transform feedback buffers). `shadow_storage_binds_ro` / `_rw` / `_unknown`:
  storage descriptors written (or copied) to name such memory whose binding every reflected shader reads only (`NonWritable`) / some
  reflected shader writes / no reflected pipeline uses yet. `shadow_uav_binds`: possible writes, i.e. `_rw` + `_unknown` plus the
  descriptors a bind found turned writable; `shadow_storage_rw_transitions`: entries of a bound set whose binding changed class since
  the descriptor was written (a pipeline created later).
  `bda_writes=unobservable`: shader writes through buffer device addresses cannot be seen (always printed so a reader does not take
  `shadow_gpu_writes=0` as proof). Always printed, also when zero. Per command: `MIRROR_SHADOW_GPU_WRITE_TOTAL` at device destroy.
- `verify`, `verify_ok` (shadow pages found equal on A and B), `verify_twin_bytes` (twin bytes equal to A's destination), `verify_mismatch`
  (`VERIFY_MISMATCH` events), `verify_skipped` (twins / samples that could not be checked): see "WDB_VERIFY" below.
- `upload_*` (process, appended 2026-11-18, ruling 48 c): upload-class allocations (not readback, refused, direct_a or without a
  tracker) by what they got: shared by dma-buf (`upload_dmabuf_allocs`, `_mib`), shared by one host pointer imported on A and B
  (`upload_hostptr_allocs`, `_mib`; `upload_hostptr_relaxed`: of those, the ones a device imported into a type whose flags differ
  from the requested type's only by HOST_CACHED, ruling 48 b), or shadowed with dirty tracking and write-back
  (`upload_shadow_allocs`, `_mib`). Every allocation made, never decremented at free; MiB = 2^20 bytes, one decimal.
- `b_lag_*`: the B-after-A delay, over every app wait, fence status poll, timeline counter poll and idle wait that had to wait for B
  after A was done. Cumulative since the first device; `b_lag_samples` is the count, `p50`/`p99` are the upper edge of a log2
  microsecond bucket (never above the maximum), `max` is exact. `device_lost_a` / `device_lost_b`: VK_ERROR_DEVICE_LOST seen.
- `drop_present_image`, `drop_present_scope`, `drops_unexpected` (appended 2026-11-18): the presentation subset of the drops. In mirror
  mode B has no swapchain, so every command whose target or source is a presentation image (a swapchain image, a view of one, a
  framebuffer with one as an attachment: marked `kResPresent` in the wrapper's `reserved` field) is not replayed on B, about five per
  frame (the gamelike run: 4 views + 300 x (BeginRendering + 2 barriers) missing_on_B, 300 x (Draw + EndRendering) scope_suppressed
  = 1504). `drop_present_image`: of `drop_missing_on_B`, the commands (or array elements, a barrier's image) dropped because only
  presentation objects were missing on B. `drop_present_scope`: of `drop_scope_suppressed`, the commands inside or closing a render
  scope whose opener was dropped for that reason (with nested suppressed scopes of mixed causes the inner ones count as unexpected).
  Both are counted in `drops_total` and their reason as before (`drops_total` keeps its meaning); `drops_unexpected` = `drops_total`
  minus both, the number a reader should look at (0 on a healthy mirror run). In afr mode the swapchain images have proxies on B and
  are not dropped. Pure decisions: `mirror_drop_logic.h`.
- `drops_after_degrade` (appended 2026-11-18, kit-f): of the drops, the commands not replayed on B because B was not recording the
  command buffer (`drop_b_not_active`) or went out of use while it was recorded (`drop_b_out_of_use`) at a time B had already been
  degraded (`MIRROR_B_DEGRADED`, process-wide). Expected once B is given up on (the chaos ladder's documented
  `chaos_shared_queue_wait` degrade: 16 per process). Counted in `drops_total` and their reason as before, and left out of
  `drops_unexpected` (= `drops_total` minus the presentation drops minus these), so `drops_unexpected` stays 0 after a degrade.
- `bda_replay_paired`, `bda_replay_refused`, `bda_replay_oom` (appended 2026-11-18): the BDA address pairing of `memory.cpp`
  alloc_paired (only with capture/replay enabled on both devices, `MIRROR_DEVICE_CREATE bda_replay=1`, and separate address spaces):
  allocations B placed at A's capture address / where B refused A's address (`MIRROR_ASSERT BDA replay refused on B`: B is then
  `b_exec=record_only` from that allocation on, and later allocations keep being offered A's address) / where B was out of memory
  with and without the address (`MIRROR_MEM B out of memory for a replayed allocation`). `capture_replay.h` tally_replay.
- Appended (ruling 61, 2026-11-19), at the very end of the line: ` sparse=<shown|hidden> sparse_bind_calls=<n> sparse_binds=<n>
  sparse_binds_a=<n> sparse_binds_b=<n> sparse_unbinds_b=<n> sparse_skipped_record_only=<n> sparse_skipped_b_out_of_use=<n>
  sparse_refused_shared_memory=<n> sparse_refused_queue_family=<n> sparse_missing_on_b=<n> sparse_b_failures=<n> sparse_a_failures=<n> sparse_images=<n>
  sparse_buffers=<n> sparse_reqs_differ=<n> sparse_excluded_transfer=<n>` (process totals; `sparse.cpp stats_fields`). `sparse`: the
  instance's decision (`MIRROR_SPARSE`). `sparse_bind_calls`: the application's `vkQueueBindSparse` calls; `sparse_binds`: the bind
  entries in them (buffer, opaque image and image binds); `sparse_binds_a` / `sparse_binds_b`: entries carried out on A / on B with
  B's own memory (calls the device accepted); `sparse_unbinds_b`: of `sparse_binds_b`, entries with memory `VK_NULL_HANDLE`.
  Skipped on B: `sparse_skipped_record_only` (B record-only: its semaphores and fence went, no binds), `sparse_skipped_b_out_of_use`
  (B degraded, lost or without a queue for this one). Refused for B, B degraded (`MIRROR_B_DEGRADED reason=...`, the counter is per
  call): `sparse_refused_shared_memory` (`sparse_shared_memory`: memory both devices map, the dmabuf / hostptr rungs),
  `sparse_refused_queue_family` (`sparse_queue_family`: B's queue family of the application's queue has no
  `VK_QUEUE_SPARSE_BINDING_BIT`, possible only on a mismatched pair), `sparse_missing_on_b` (`sparse_missing_on_b`: the resource
  or memory has no B half). `sparse_b_failures`: B's call returned an
  error (`b_error`); `sparse_a_failures`: A's did (returned to the application). `sparse_images` / `sparse_buffers`: created with a
  SPARSE_BINDING flag; `sparse_reqs_differ`: sparse images whose sparse requirements differ on B (`sparse_reqs_differ`, B degraded);
  `sparse_excluded_transfer`: sparse images kept out of the dependency recon, the dependency transfer and its audit (only counted
  where one of those is on).

`MIRROR_DROPS why=<destroy|forced> total=<n> pairs=<n> more=<n> <command>:<reason>=<n>...` (INFO) follows a `destroy` or `forced`
`MIRROR_STATS` line when `drops_total` is not zero: every command / drop reason pair with a non-zero process total (the first 48;
`more` counts the rest), so a reader can tell drops that cost nothing (a swapchain acquire semaphore that exists on A only) from
drops that leave B's recording incomplete. Appended (2026-11-18): `present_pairs=<command>:<reason>:<n>,...` (or `-`): for each listed
pair with presentation drops, how many of its drops they are (`drop_present_image` for `missing_on_B`, `drop_present_scope` for
`scope_suppressed`); a pair whose `<n>` equals its count is entirely presentation (by design in mirror mode). The gamelike line then
ends `present_pairs=vkCmdBeginRendering:missing_on_B:300,vkCmdDraw:scope_suppressed:300,vkCmdEndRendering:scope_suppressed:300,...`.

### Waits, D1 and device loss (src/layer/mirror/sync.cpp, syncstate.h)

An app wait that only waits on A is not capped (infinite timeouts stay infinite, in 50 ms slices). Once A's side is satisfied, B gets
`WDB_B_LAG_MS` (default 3000). Fences: wait-all waits for all fences on A then all on B; wait-any waits for any on A and then for
that same fence on B. `vkGetFenceStatus`: A signalled and B not returns VK_NOT_READY from a per-fence lag timer until B signals or
the budget expires. Timelines: `vkWaitSemaphores` (all / any) as fences; `vkGetSemaphoreCounterValue` returns min(A, B) while B is
healthy, else A. Its lag timer is per VALUE (the stall lane, `wdb/dist/reports-2616904/twocard/stall/STALL.md`; `syncstate.h
value_lag_poll`): a poll that finds B behind starts a timer on A's value of that poll; the timer ends at the first poll where B has
reached that value (a `b_lag` sample; a new timer starts if B is behind A's newer value), and B degrades only when that value is
still not reached after `WDB_B_LAG_MS`. Before it, the timer ended only at a poll that found B level with A, so an application that
polls a busy timeline while B is always a little behind (Cyberpunk 2077 under owner mode: 306 of 323 polls) degraded a healthy B
(`reason=b_lag_timeout what=vkGetSemaphoreCounterValue`). A `b_lag` sample from this path is bounded below by the application's
poll interval (B reached the value at some time between two polls). `vkQueueWaitIdle` / `vkDeviceWaitIdle`: A as the app expects, then B within the budget.

| Line | Level | Meaning |
|---|---|---|
| `MIRROR_DEVICE_LOST side=<A\|B> in=<call>` | ERROR | VK_ERROR_DEVICE_LOST returned by A or B (first 8 per side). A-lost is returned to the app; B-lost goes through D1 |
| `MIRROR_CONSUME_STUCK age_ms=<n>` | WARN | a present consume submit on B has not completed within `WDB_WAIT_LIMIT_MS`; D1 follows |
| `MIRROR_TEST_B_ABANDON hold: <n> B queue(s) stalled for good before the teardown drain` | WARN | `WDB_TEST_B_ABANDON=hold` at vkDestroyDevice with B still in use: every B queue got a command buffer that waits for an event nobody sets; the drain then times out (`MIRROR_B_DEGRADED reason=idle_timeout`) and B is abandoned |
| `MIRROR_TEST_B_STALL injected: ...` | WARN | `WDB_TEST_B_STALL=1`: the next B submit was given a command buffer that waits for a host event nobody sets (released when B is declared failed or at teardown); `WDB_TEST_B_STALL=handover`: the same, in front of the first AFR handover copy-out; `WDB_TEST_B_STALL=after_present:<frame>`: in front of the first application B submit once AFR's present thread runs and that frame was reached (the `AFR_*` lines of the deferred present: `AFR.md` section 12) |

The layer's log keeps only lines starting with `STATS `, `MIRROR_STATS `, `MIRROR_DROPS `, `MIRROR_B_DEGRADED `, `MIRROR_B_LOST `, `MIRROR_LEAK `,
`VERIFY_MISMATCH `, `HUD_STATS `, `HUD_LAYER `, `MIRROR_CHAOS ` or `CHAOS_DIFF` (all chaos report lines) once the size cap is reached
(`LOG_TRUNCATED`); every other line is dropped from then on.

## WDB_VERIFY and the GPU-write detector (src/layer/mirror/memory.cpp, storage_rw.cpp)

### `VERIFY_OK` (INFO; about once a second while checks pass, and at device destroy with `why=destroy`)

`VERIFY_OK n=<ranges compared since the previous line> why=<periodic|destroy> total_pages=<n> twin_bytes=<n> mismatches=<n> skipped=<n> redirects=<n> sample=<N>`

`WDB_VERIFY=1` compares device B's results with A's, only when work is observed complete on both: a `vkWaitForFences` wait-all or a
`vkGetFenceStatus` that covered B and the newest submit (a frame still in flight writes memory too), `vkQueueWaitIdle` / `vkDeviceWaitIdle`
(a semaphore wait does not say what else is in flight, so it triggers nothing). It never blocks a frame: the pass and twin mutexes are only
try-locked, at most one unforced check per 5 ms, at most `WDB_VERIFY_SAMPLE` (default 64, max 256) pages and 256 KiB of twin (over all twins) per
check. Nothing is compared while B does not execute (`b_exec=record_only`) or is not in use. `n` counts pages (shadow) plus compared twin bytes.

- Shadow memory: A's and B's real mappings of sampled pages of the shadowed allocations. First the most recent dirty (copied) run of each region,
  then random pages. In this mode both real mappings are cleared at allocation (a shadowed allocation over 256 MiB is not cleared and not
  compared), so pages nobody wrote compare equal. An allocation that a `vkCmdCopyQueryPoolResults` wrote into is excluded for good (timestamp
  results differ between devices); query-result copies are never redirected to a twin either (dropped on B as without `WDB_VERIFY`).
- Twin redirect: a transfer write that B would make into shared-host memory (dropped otherwise, `drop_shared_host_dst`) goes to a B-private
  twin buffer (at most 64 MiB; larger buffers count as `skipped`) that starts filled with the byte 0xA5. After completion the bytes B changed are
  compared with A's destination (a window of 256 KiB per check, refilled with the sentinel as it is compared). Needs A's mapping (hostptr rung, or the application
  has the memory mapped), else `skipped`. Best effort: a byte B wrote that happens to be 0xA5 is not seen, and CPU writes to the shared memory
  after the GPU write give a false mismatch.

### `VERIFY_MISMATCH` (ERROR; the first 16, all counted in `verify_mismatch`)

`VERIFY_MISMATCH kind=<shadow|twin> alloc=<id> type=<memory type> offset=<byte offset in the allocation of the first differing byte> a=<hex of up to 8 bytes of A from there> b=<same for B> last_copy_after_submit=<n> last_submit=<n> gpu_writes=<n> buf=0x<twin buffer|0>`

`alloc` is the id in the GPU-write detector's lines. The "last submit that touched it": `last_copy_after_submit` is the number of `vkQueueSubmit*` calls on A
at the time of the last dirty pass that copied pages into this allocation (the copy belongs to submit `last_copy_after_submit + 1`);
`last_submit` the number at detection. The layer does not track which submit's GPU work wrote an allocation, so `gpu_writes` (transfer commands
that wrote a buffer bound to it, see `shadow_gpu_writes`) says whether the GPU is a possible author. A mismatch while other submits are still in
flight can be transient (A and B finish at different times); a repeated one at the same `offset` is real.

### `VERIFY_TEST_B_CORRUPT` (WARN, once)

`WDB_TEST_B_CORRUPT=1` (needs `WDB_VERIFY=1`): `VERIFY_TEST_B_CORRUPT injected alloc=<id> offset=<n> (...)`. One byte of B's copy of the first sampled
page is flipped, so the same check must report a `VERIFY_MISMATCH`; this proves the verifier can fail.

### GPU-write detector (WP11b): `MIRROR_ASSERT shadow_gpu_write` (ERROR) / `MIRROR_UPLOAD_GPU_WRITE` (WARN), once per allocation

`MIRROR_ASSERT shadow_gpu_write alloc=<id> type=<memory type> size=<bytes> name=<debug name|-> cmd=<vkCmd...> rung=<shadow> reclassified=<0|1>`
`MIRROR_UPLOAD_GPU_WRITE alloc=<id> type=<memory type> size=<bytes> name=<debug name|-> cmd=<vkCmd...> rung=<direct_a|dmabuf|hostptr|no_tracker> reclassified=<0|1>`

A records a command that definitely writes a buffer / image bound to upload-class memory (`classify_mem`): a transfer destination, an image
destination (`vkCmdCopyImage*`, `CopyBufferToImage*`, `BlitImage*`, `ResolveImage*`, `ClearColorImage`, `ClearDepthStencilImage`), a rendering
attachment (`vkCmdBeginRendering*`, `vkCmdBeginRenderPass*`: the framebuffer's or the imageless views) or a transform feedback buffer / counter
buffer. Upload memory carries the D3D12 UPLOAD contract (the GPU only reads it); the twin-diff write-back of a shadowed allocation relies on it,
so a write into one is a `MIRROR_ASSERT` (`reclassified=1`: the type is `HOST_CACHED` and only `WDB_TEST_MEM=shadow_cached` made it upload,
expected on lavapipe). On the other rungs nothing breaks, the line is a WARN. `name`: the `vkSetDebugUtilsObjectNameEXT` /
`vkDebugMarkerSetObjectNameEXT` name of the buffer, else of the memory (spaces and `=` become `_`). The pages the write may cover (a buffer's
requirement size from its bind offset; an image: the same, from its memory requirements) are skipped by `WDB_TEST_MEM=verify`.

`MIRROR_SHADOW_STORAGE_BIND alloc=<id> type=<memory type> size=<bytes> name=<..> desc=<storage_buffer|storage_buffer_dynamic|storage_texel_buffer|storage_image> rw=<0|1|unknown>` (WARN, once per allocation)

A storage descriptor (`vkUpdateDescriptorSets`, a descriptor update template, push descriptors, or a `VkCopyDescriptorSet` that carries
one) names upload-class memory. `rw`: what the shaders reflected so far declare at that (set layout, binding), unioned over every
pipeline (`0`: `NonWritable` everywhere; `1`: some shader writes it; `unknown`: no reflected pipeline uses the binding yet, counted as
written). A write that rolls over past the end of a binding is attributed to the binding that receives each descriptor.

`MIRROR_SHADOW_UAV_BIND alloc=<id> type=<memory type> size=<bytes> name=<..> desc=<..> binding=<n> rw=<1|unknown> cmd=<vk...> rung=<..> reclassified=<0|1> (...)` (WARN, once per allocation)

The first possible write per allocation: a descriptor written with `rw=1` or `rw=unknown`, or one classified `rw=0` that a later
`vkCmdBindDescriptorSets*` found writable because a pipeline created after the write declares the binding written
(`cmd=vkCmdBindDescriptorSets`). Under `WDB_TEST_MEM=verify` the descriptor's pages are skipped by the verify comparison.

`MIRROR_REFLECT mutable_binding layout=<id> binding=<n> rw=<0|1>` (INFO; when a `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` binding is first
classified and when it becomes writable)

vkd3d-proton's bindless heaps alias SRVs and UAVs in one mutable binding; writability is per binding, so the read-only / writable split
is coarse there: once any shader writes the heap binding it is writable (`rw=1`), and every upload-class descriptor in it counts as a
possible write. `layout` numbers the set layouts in creation order.

`MIRROR_SHADOW_GPU_WRITE_TOTAL total=<n> xfer=<n> image=<n> xfb=<n> storage_binds_ro=<n> storage_binds_rw=<n> storage_binds_unknown=<n> uav_binds=<n> rw_transitions=<n> cmds=<name>:<n>,...|-` (INFO, device destroy; absent when all are zero)

The `MIRROR_STATS` counters with the per-command breakdown of the definite writes.

`MIRROR_GPU_WRITE_DETECTOR Shader writes through buffer device addresses (...) are invisible to the layer; shadow_gpu_writes=0 does not prove the GPU never wrote upload-class memory.` (INFO, once per process)

`MIRROR_REFLECT modules=<n> inline_stages=<n> words=<n> us_total=<n> us_max=<n> failed=<n>` (INFO, device destroy; absent when nothing was reflected)

Cost of the SPIR-V reflection behind `rw`: shader modules reflected at creation, inline stages (maintenance5) reflected at pipeline creation,
SPIR-V words read, total and largest time per module in microseconds, and modules that did not parse (their bindings stay unknown).

## AFR lines: fields appended by lane w7-handover (2026-11-18; the lines themselves are in `docs/AFR.md`)

| Line | Level | Appended fields (always present on a layer that has them; older layers lack them) |
|---|---|---|
| `AFR_STATS` | INFO | ` handover_split=<n> handover_ts=<n> handover_us_avg=<n> handover_queued_us_avg=<n> handover_b_render_us_avg=<n> handover_b_copyout_us_avg=<n> handover_after_b_us_avg=<n> handover_copyin_us_avg=<n> handover_xfer_us_avg=<n>` (after `drains_destroy`): the deferred handover's legs, averages in us (AFR.md 12.9). `handover_split` deferred handovers counted, `handover_ts` those with B's GPU timestamps (the B legs average over these; 0 when B's queue family has none). `b_render` = the wait for B's fence minus B's copy-out on B's GPU (B still rendering: not a handover cost); `xfer` = `b_copyout` + `after_b` + `copyin` (the transfer itself). `handover_us_avg` is the exact average of what `handover_us_p50` buckets |
| `AFR_FRAME` | DEBUG | ` queued_us=<n> b_render_us=<n> b_copyout_us=<n> after_b_us=<n> copyin_us=<n> ts=<0\|1>` (after `diag_us`): the same legs per handed-over frame |
| `AFR_SCREEN` | INFO | ` wait_lost_timeouts=<n>` (after `wait_retired`): `vkWaitForPresentKHR` returns of `VK_ERROR_DEVICE_LOST` at the call's deadline, taken as timeouts (Mesa's X11 WSI before 26.2.6 reports a timeout that way; AFR.md 19) |

## AFR judder: animation error and start-to-screen latency (ruling 59; src/layer/mirror/afr_screen.h; docs/AFR.md 19.5)

Measured wherever `WDB_AFR_SCREEN=1` measures (afr and mirror mode, every pattern), with no knob of its own and no thread of its
own. A frame's START is the return of the previous frame's `vkQueuePresentKHR` to the application (after every hold of the layer in
that call); its SCREEN time is the one `AFR_SCREEN` already takes. All fields are appended; nothing existing moved.

| Line | Level | Appended fields |
|---|---|---|
| `AFR_SCREEN` | INFO | ` anim_n=<n> anim_err_us_p50=<n> anim_err_us_p95=<n> anim_err_us_p99=<n> anim_pm_p50=<n> anim_pm_p95=<n> lat_a_n=<n> lat_a_us_p50=<n> lat_a_us_p95=<n> lat_b_n=<n> lat_b_us_p50=<n> lat_b_us_p95=<n> lat_ab_diff_us=<n> start_alt_pm=<n>` (after `wait_lost_timeouts`) |
| `AFR_SCREEN_FRAME` | DEBUG | `dev=D<n> id=<n> frame=<n> owner=<a\|b> t_start_us=<n> t_acq_us=<n> t_kick_us=<n> t_release_us=<n> t_screen_us=<n> lat_us=<n>`, one per reported frame, from the helper thread (absolute `mono_ns()` in us; 0 = unknown; `lat_us` -1 without a start) |
| `AFR_SCREEN_OFF` | INFO | ` fallback=<release\|none>` (after `reason`): `release` when the device has no present_wait (`no_extension`, `no_feature`): its swapchains are measured with the layer's release time as the screen time, `AFR_SCREEN src=release`, no helper thread and no present id |

- `anim_err_*`: per frame k whose predecessor k-1 also reported and both have a start, |(screen[k] - screen[k-1]) - (start[k] -
  start[k-1])|: how far the on-screen step differs from the step the application advanced its world by. 50 us buckets; a percentile is
  the LOWER edge of its bucket (an error under 50 us reads 0). `anim_n` counts the frames.
- `anim_pm_p50|p95`: the same percentile in per mille of the mean on-screen interval (`int_*`'s mean).
- `lat_a_*` / `lat_b_*`: screen time minus start, per owning device (250 us buckets, as `int_*`); `lat_<o>_n` frames with a start.
  Outside afr everything is `a`.
- `lat_ab_diff_us`: |mean latency of A's frames - mean latency of B's frames|; 0 unless both devices have frames.
- `start_alt_pm`: `alt_pm`'s formula applied to the start intervals.
- Identity: anim_err[k] = latency[k] - latency[k-1]. With pattern ab, consecutive frames are on different devices, so equal latencies on
  both devices are what makes the starts as even as the screen.

## AFR true completion times (`WDB_AFR_TRUE_DONE`; src/layer/mirror/afr_truedone.h, afr_truedone.cpp; docs/AFR.md 19.4)

The AFR lines themselves are documented in docs/AFR.md (sections 7, 12, 19). This section lists what the true-completion
instrument adds; every field is appended, nothing existing moved.

### `AFR_PACE_INIT` (INFO; appended)

`... pt_poll=<always|start> td=<0|1>`: the present thread's polling rule (`WDB_AFR_PT_POLL`, default `start`) and the knob.

### `AFR_TDONE_INIT` (INFO / WARN; once per device, only when `WDB_AFR_TRUE_DONE=1`)

`AFR_TDONE_INIT dev=D<n> state=on pool=<fences per device> site=present_call`, or `state=off reason=<no_pacer|b_out_of_use>`
(INFO: the knob is on where the instrument cannot run: mirror mode, exec=both, AFR off at creation), or `state=failed
step=<fence|thread>` (WARN: nothing is measured).

### `AFR_PACE` (INFO; appended after the phase fields)

Knob off: ` td=0` only. Knob on (` td=1` and):

| Field | Meaning |
|---|---|
| `td_n_a`, `td_n_b` | frames stamped on A / on B (a stamp: the watcher saw the layer's fence, submitted at the start of the frame's present call on the owner's queue, signalled) |
| `td_miss_a`, `td_miss_b` | frames without a stamp (fence pool full, submit failed, a wait error, the watcher stopped first) |
| `td_n`, `td_reorder`, `td_gaps` | frames of the in-order series; frames that truly completed before the frame ahead of them (interval 0); chain breaks at a frame without a stamp |
| `td_alt_pm`, `td_ft_us_p50/p95/p99` | alternation (per mille, the `alt_pm` definition) and intervals of the true completions in frame order |
| `td_img_n`, `td_img_reorder`, `td_img_alt_pm`, `td_img_ft_us_p50/p95/p99` | the same for the image complete on A: an A frame at its true completion, a B frame when its copy-in fence was seen signalled (own queue only) |
| `td_c2d_a_us_p50/p99`, `td_c2d_b_us_p50/p99` | the application's present call to the true completion, per owner (AFR_LAT's `render_*` without the present thread's in-order look) |
| `td_early_a`, `td_early_b` | frames that completed before their present call (not in `td_c2d_*`) |
| `td_k2d_a_us_p50`, `td_k2d_b_us_p50` | the frame's kick (first forwarded submit) to its true completion |
| `td_svc_a_us_p50/avg`, `td_svc_b_us_p50/avg` | true service: completion - max(kick, the same device's previous completion); the figure to read next to the pacer's `hr_svc_a_us` / `hr_svc_b_us` |
| `td_render_q` | (appended, review F10) frames whose fence went to the queue of the owner device's last submit that carried render work, because that is not the present's queue (a game that renders on one queue and presents on another) |
| `td_other_queue` | (appended, review F10) frames left without a stamp because that render queue could not take the fence on the owner device (no matching B queue): a stamp on the present queue could be earlier than the rendering. Not in `td_miss_*` |

Histograms are the pacer's (250 us buckets; a percentile is a bucket's upper edge, clamped to the maximum).

### `AFR_TDONE` / `AFR_TDONE_IMG` (DEBUG; one per stamped frame / per B frame copied in, knob on only)

`AFR_TDONE frame=<f> owner=<a|b> t_kick_us=<abs> t_call_us=<abs> t_done_us=<abs> c2d_us=<signed> svc_us=<n>` and
`AFR_TDONE_IMG frame=<f> owner=b t_img_us=<abs>`: absolute `mono_ns()` times in microseconds (the clock of the log's first
column), so `tools/td_timeline.py` can join them with the `AFR_LAT_FRAME` legs, which count from the same present call.

## `MIRROR_VSYNC` (src/layer/mirror/vsync.cpp; ruling 55, `WDB_VSYNC`)

INFO once per swapchain creation in mirror and afr mode, after A's `vkCreateSwapchainKHR` (WARN when the knob could not be
honoured: `why=unsupported_kept_app` or `why=shared_kept_app`):

`MIRROR_VSYNC sc=<the application's swapchain handle, or - when the create failed> res=<VkResult as a number> knob=<app|off|on> requested=<mode> used=<mode> why=<app|forced|unsupported_fallback_mailbox|unsupported_kept_app|shared_kept_app> supported=<modes|-|?> list=<none|kept|rewritten|stripped>`

- Modes are written as `AFR_SCREEN present_mode=` writes them: `immediate`, `mailbox`, `fifo`, `fifo_relaxed`,
  `shared_demand_refresh`, `shared_continuous_refresh`, `fifo_latest_ready`, else `other`.
- `requested`: the application's `presentMode`; `used`: the mode A's swapchain was created with (what the pacer, the screen
  timing, the HUD and the recon's `PRESENT_TIMING present_mode=` see).
- `why`: `app` (the knob is app: nothing changed, nothing queried); `forced` (off: IMMEDIATE; on: FIFO);
  `unsupported_fallback_mailbox` (off, the surface does not offer IMMEDIATE); `unsupported_kept_app` (off, neither IMMEDIATE nor
  MAILBOX is offered, or a maintenance1 scaling request is not valid for the forced mode); `shared_kept_app` (a shared
  presentable image mode is never replaced).
- `supported`: what `vkGetPhysicalDeviceSurfacePresentModesKHR` returned for the surface on device A (queried at each swapchain creation), `-`
  when not queried (knob app), `?` when the query failed.
- `list`: a `VkSwapchainPresentModesCreateInfo` (VK_EXT/KHR_swapchain_maintenance1) in the application's chain: `none`;
  `stripped` (the layer hides swapchain_maintenance1 in mirror and afr mode, so the generated chain walk drops it and A's
  swapchain has the single mode `used`); `rewritten` (only if that policy ever lets it through: the list becomes exactly
  `used`); `kept` (knob app).
- The `sc` is the application's (wrapped) handle, the one the recon's `SWAPCHAIN_CREATE handle=` names; `AFR_SCREEN sc=` names
  A's real handle.

In recon mode the knob is not applied (the swapchain is the next layer's); when it is given, one line per process says so:
`MIRROR_VSYNC sc=- res=0 knob=<value as given> requested=- used=- why=not_applied_recon supported=- list=none (...)`.

`MIRROR_STATS` (appended, after `drops_after_degrade`): `vsync=<app|off|on>` (the knob of the process's first mirror
instance) and `vsync_present_rewrites=<n>`: presents whose chain carried a `VkSwapchainPresentModeInfo` (the per-present
switch) asking a swapchain whose mode the knob forced for another mode; its entries are rewritten to that swapchain's mode, or, as today, the node
is stripped with the hidden extension. 0 when no application sends one.

## AFR dependency lines: fields appended by lane w8-depsel (DECISIONS ruling 56, 2026-11-18; the lines themselves are in `docs/AFR.md` 17)

| Line | Level | Appended fields (always present on a layer that has them; older layers lack them) |
|---|---|---|
| `AFR_DEP_SYNC_TOTAL` | INFO | ` proof_left=<n> proof_promoted=<n>` (after `dir_ba_us_in_avg`): images the exact rule's proof left out (the default `auto`, or `WDB_TEST_DEPSYNC_RULE=exact`; each counted once), and images promoted because the proof broke after it had left them out (`first=proof_break`). Both 0 under the other rules |
| `AFR_DEP_AUTO ... state=promoted` | INFO | ` proof=<proved\|pending\|why> proof_ok=<n>` (after `first=`): the proof's state when the image was promoted (`why`: `read`, `same_cmd_read`, `partial_area`, `partial_range`, `partial_write`, `readable_layout`, `layout_unknown`, `layout_varies`, `queue_family`, `unseen`; AFR.md 17.9) and the frames it had proved; `proof=-` under the reads and conservative rules. `first=` gains the value `proof_break` (promoted because the proof broke) |
| `AFR_DEP_AUTO ... state=dropped` | DEBUG | ` proof= proof_ok=` as above; `first=proved` when the proof left it out (a proof still pending when the learning window ends leaves the choice to the conservative rule) |
| `AFR_DEP_AUTO ... state=would_promote` | INFO | ` proof= proof_ok=` as above (measure-only mode) |
| `AFR_DEP_AUTO dev=D<n> image=0x<h> state=proved frame=<f> sig=<sig> ord=<n> bytes=<A memory size> rule=exact proof_ok=<n>` | INFO | new line, once per image: the proof left the image out (it is not synchronised after its learning window) |

## AFR dependency lines: the overlapped copy, lane w8-overlap (DECISIONS ruling 57, 2026-11-19; `docs/AFR.md` 17.10)

With `WDB_AFR_DEPSYNC_WAIT` unset or `cpu` (the default) `AFR_DEP_INIT` and `AFR_DEP_SYNC` are written as before; only
`AFR_DEP_SYNC_TOTAL` gains the fields below (with `wait=cpu`, `wait_knob=cpu` and zeros).

| Line | Level | Appended fields, or the new line |
|---|---|---|
| `AFR_DEP_INIT ... tracking=` | INFO | under `WDB_AFR_DEPSYNC_WAIT=gpu` only: `wait=gpu` (in place of `wait=cpu`) when the overlapped form is in use, and ` wait_knob=gpu wait_why=<none\|api_version\|no_timeline_feature\|no_entry_point\|create_chain>` appended (after `presented=`): why the device runs `cpu` although `gpu` was asked (`none`: it does not) |
| `AFR_DEP_OVERLAP dev=D<n> state=fallback wait=cpu reason=<why> ...` | WARN | new line, at most once per device: `gpu` was asked and the device runs `cpu` from now on. At creation: `reason=` as `wait_why` above. At the first owner change that needs it: `reason=semaphore` (the timeline semaphore could not be made) or `reason=pool` (the job's command buffers or fences), with ` step=<step> vk=<VkResult>` |
| `AFR_DEP_OVERLAP dev=D<n> state=drain_timeout jobs_done=<n>` | WARN | new line: a wait for the copies in flight (an idle call, an image's destroy, the audit, a dropped learning window, device destroy) passed its bound; nothing more is waited for there |
| `AFR_DEP_SYNC` | DEBUG | under `gpu`, written by the helper thread when a copy completed: ` wait=gpu us_present=<n> ahead_us=<n\|-1>` (after `us_in`). `us`: from the present's start to the copy-in seen complete; `us_out`: from the present's start to the copy-out seen complete; `us_host`: the host step; `us_in`: from the host step's end to the copy-in seen complete; `us_present`: the part of it spent inside the application's present call; `ahead_us`: how long before the copy-in could start the application had already submitted its next work on the receiving queue (that work waited on the GPU at most this long; -1: no such submit) |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` wait=<cpu\|gpu> wait_knob=<cpu\|gpu> wait_why=<why\|none> overlapped=<n> ov_jobs=<n> present_us_avg=<n> backpressure=<n> backpressure_us=<n> second_queue_waits=<n> second_queue_wait_us=<n> ahead_n=<n> ahead_us_avg=<n> ahead_us_max=<n> unsignalled=<n> fallback_syncs=<n> drains=<n> drain_us=<n>` (after `proof_promoted`). `wait`: the form in use at destroy; `overlapped`: syncs completed in the overlapped form (equal to `syncs` when every sync ran so); `ov_jobs`: overlapped copies started (a failed one included); `present_us_avg`: the average time of those inside the application's present call; `backpressure` / `_us`: presents that waited for the copy two owner changes earlier (its transport slots and command buffers are reused) and the time they waited; `second_queue_waits` / `_us`: application submits on another queue than the copy's that waited on the CPU for it; `ahead_n` / `ahead_us_avg` / `ahead_us_max`: copies whose receiving queue had already been given the application's next work before the copy-in could start, and by how long (an upper bound of that work's wait on the GPU); `unsignalled`: copies whose value was not signalled because device B was out of use; `fallback_syncs`: syncs run in the CPU-waited form although `gpu` was asked; `drains` / `drain_us`: waits for the copies in flight (idle calls, destroys, the audit) |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` ring=<n>` (after `layout_fixes`): the overlapped copy's ring entries (2, or `WDB_TEST_DSYNC_RING`; 2 under `cpu`, where it is not used) |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` layout_fixes=<n>` (after `drain_us`; review F6): images the layer moved, on the device that holds their contents, from the layout that device's copy rests in to the layout the next frame was recorded against (a barrier only, contents kept), at a change of owner after which nothing was sent (AFR.md 17.11) |
| `AFR_DEP_LAYOUT_FIX dev=D<n> frame=<n> on=<a\|b> images=<n> first=0x<image> old=<layout> new=<layout>` | DEBUG | new line (review F6), one per present that repaired layouts: the device, how many images, the first one and its old and new layout (VkImageLayout values) |
| `AFR_DEP_AUTO ... state=promoted` | INFO | ` layout_a=<layout> layout_b=<layout>` (after `proof_ok=`, the promotion of an image that had no channels; review F6): the layout each device's copy rests in as the layer followed it (VkImageLayout values; 0: not known). After a proof break these are the layouts the frames left on each device, not the application's layout |

`AFR_DEP_FAIL` keeps its form; under `gpu` a copy that fails after the present returned is reported by the helper thread, with
the step `wait` (a fence that did not signal in time), `host_step`, `signal` or `b_out_of_use`, and turns AFR off
(`AFR_OFF reason=dep_transfer`) as under `cpu`. A step that fails inside the present (`record_produce`, `record_consume`,
`submit`, `b_queue_lock`, `fence_lost`, `backpressure`) is reported there, at once. A layout repair (review F6) that fails is reported as `step=layout_fix_<step>` (`layout_fix_submit`,
`layout_fix_wait`, `layout_fix_fence_lost`, ...) and turns AFR off the same way.

## AFR dependency lines: the copy-in at the first touch, lane w13-late (DECISIONS ruling 67, 2026-11-23; `docs/AFR.md` 17.18)

`WDB_AFR_DEPSYNC_WAIT` defaults to `auto` (`gpu` on two physical devices, `cpu` on one used as both; since ruling 67a `gpu` only when both are RADV); `WDB_AFR_DEPSYNC_AT=start|touch`
(default `start`). Fields are appended only.

| Line | Level | Appended fields, or the new line |
|---|---|---|
| `AFR_DEP_INIT ... tracking=` | INFO | ` wait_knob=<auto\|cpu\|gpu> wait_why=<why> at=<start\|touch> at_knob=<start\|touch>[ at_why=wait_cpu]`, now on every such line (after `presented=`; before, only under `gpu` and without `at`). `wait=` is the form in use. `wait_why`: a fallback's reason (17.10's list: `api_version`, `no_timeline_feature`, `no_entry_point`, `create_chain`), else `auto_two_devices` (auto chose `gpu`), `auto_same_device` (auto chose `cpu`), or `none` (`cpu` or `gpu` asked by name and in use, as before). `at`: the copy-in's landing in use; `at_why=wait_cpu`: `touch` was asked and the device runs `cpu` |
| `AFR_DEP_OVERLAP dev=D<n> state=fallback ...` | WARN | written only when `gpu` was asked by name (`WDB_AFR_DEPSYNC_WAIT=gpu`); under `auto` the fallback is in `wait_why` only |
| `AFR_DEP_OVERLAP dev=D<n> state=held_bound frame=<f>: ...` | WARN | new line: a held copy-in was not submitted within the helper's bound (`3 x WDB_WAIT_LIMIT_MS + 1 s`); the helper submitted it itself (`flush=bound`) |
| `AFR_DEP_SYNC ... ahead_us=<n>` | DEBUG | ` at=<start\|touch> flush=<start\|touch_tracked\|touch_blind\|present\|drain\|second_queue\|off\|bound> land=<n> frame_submits=<n> held_us=<n>`. The line is now written once both the copy completed and the next present closed its frame (by the helper or by that present, whichever is later). `flush`: why the copy-in was submitted (`start`: at the present, `at=start`); `land`: the application submits (calls of `vkQueueSubmit*`, any queue) of the frame before the copy-in was submitted (0: before the first; equal to `frame_submits`: at the next present); `frame_submits`: the frame's submits; `held_us`: from the present that recorded it to its submission (0 under `start`) |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` at=<start\|touch> at_knob=<start\|touch> flush_start=<n> flush_touch_tracked=<n> flush_touch_blind=<n> flush_present=<n> flush_drain=<n> flush_second_queue=<n> flush_off=<n> flush_bound=<n> undecided=<n> held_us_avg=<n> held_us_max=<n> landed=<n> land_avg=<f> frame_submits_avg=<f> land_first=<n> land_last=<n>` (after `profile_uncertain`). `flush_*`: copy-ins by the reason they were submitted (`flush_start`: copy-ins submitted at the present under `at=start`, counted when their frame closed); `undecided`: touch flushes for which a command buffer had no complete access log (counted in `flush_touch_blind` too); `held_us_avg` / `_max`: over the held copy-ins; `landed`: copies whose frame closed; `land_avg` / `frame_submits_avg`: their mean landing index and the mean submits of their frames; `land_first`: those that landed before the frame's first submit; `land_last`: those that landed at the next present. `wait_knob=` now prints the knob as given (`auto` by default) |

### Ruling 67 as reviewed (lane w13-late, REVIEW R1-R7)

| Line | Level | Appended fields, or the new line |
|---|---|---|
| `AFR_DEP_SYNC ... flush=` | DEBUG | two new reasons: `touch_wait` (review R3: under `touch`, a submit on the copy-in's queue that waits on a timeline semaphore; binary waits do not count) and `bind_sparse` (review R6: a `vkQueueBindSparse` on the device). A line whose frame no later present closed (the last job of a run) is now written at quiesce / device destruction, `frame_submits` then being the submits so far |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` flush_touch_wait=<n> flush_bind_sparse=<n> nohold_sparse=<n> nohold_unbound=<n> nohold_aliased=<n> destroy_drains=<n> flush_after_destroy=<n>` (after `land_last`). `nohold_*`: owner changes under `touch` whose copy-in was not held but submitted at the present (R5 / R6): a job image is sparse, was bound by a bind the layer did not see (a swapchain bind), or its memory range overlaps another binding of the same memory (the layer keeps every binding per memory object; bindings of destroyed buffers stay until the memory is freed, and a memory object with more than 256 bindings counts every tracked image in it as aliased: never held when not sure). `destroy_drains`: `vkDestroyImage` of a tracked image or `vkFreeMemory` of memory a tracked image is bound to that drained the jobs in flight before the driver's call (R1; at teardown too). `flush_after_destroy`: held copy-ins submitted after one of their images was destroyed (must stay 0; each also logs `AFR_DEP_OVERLAP state=flush_after_destroy`, WARN) |
| `AFR_DEP_OVERLAP dev=D<n> state=flush_after_destroy frame=<f>: ...` | WARN | new line, see `flush_after_destroy` |
| `AFR_DEP_ALIAS dev=D<n> sig=<sig> ord=<n> nohold=<aliased\|unbound\|sparse> why=<overlap\|size_unknown\|crowded\|-> off=<n> size=<n> other_off=<n> other_size=<n>` | INFO | new line, once per image, at the first owner change whose copy-in R5 / R6 kept from being held because of it: its binding (`off`, `size`) and the first other binding that overlaps it (`other_*`; 0 for `crowded`). Measured on vkd3d-proton (d3d12_tri): every image placed in a heap overlaps the 16 MiB buffer vkd3d-proton binds over the whole heap (`other_off=0 other_size=16777216`), so no job of such an image is held |

### Round 4 (branch join-o: REVIEW4 N1-N4, P5, rulings 67a, 70, 68.10a)

| Line | Level | Appended fields, or the new line |
|---|---|---|
| `AFR_DEP_INIT ... wait_why=` | INFO | ruling 67a: under `auto` the values are `auto_radv_pair` (two devices, both RADV: gpu), `auto_unverified_driver` (two devices, not both RADV: cpu) and `auto_same_device`; `auto_two_devices` is no longer written. Never a fallback (`tools/kit_report.py` skips every `auto_*`) |
| `AFR_DEP_ALIAS ...` | INFO | ruling 70: ` kind=<none\|buffer\|image\|unknown> held=<0\|1> linear=<0\|1>` appended; `nohold=` can be `none` (the job was held: a buffer over a non-linear image no longer refuses it). Printed once per image that is aliased, unbound or sparse, whether or not the job was held |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` hold_alias_buffer=<n>` appended (after `flush_after_destroy`): jobs held under ruling 70 although a buffer overlaps a job image |
| `AFR_DEP_SYNC_TOTAL` | INFO | ` nohold_external=<n>` appended (after `hold_alias_buffer`; review 5 F7): owner changes under `touch` whose copy-in was not held because a job image has DRM-format-modifier tiling or external memory (exported or imported): readers outside the aliasing rules |
| `AFR_DEP_OVERLAP dev=D<n> state=flush_after_destroy frame=<f>: a held copy-in names an image the application destroyed; cancelled` | WARN | review 4 N1: the copy-in is cancelled, never submitted; followed by `AFR_DEP_FAIL ... step=held_image_destroyed` (the job is lost, AFR off at the frame's end) |
| `AFR_DEP_OWNPAIR*` | | review 4 P5: the own_pairs lines (`AFR_DEP_PAIR`, `_COPY`, `_AUDIT`, `_DECIDE`, `_TOTAL` of lane w13-pairs) are renamed; see the own_pairs section. Package L's `AFR_DEP_PAIR dev= sig= ...` is unchanged |

`sync.cpp submit_impl` calls, in this order: ruling 67's `before_submit` (a held copy-in may land first, the second-queue
rule), then 68.10's `pairs_before_submit` (a same-card copy on another queue), then package L's `skel_submit`, so the
`AFR_DEP_XQ wait_us` of a submit covers both CPU waits.

## AFR dependency lines: where the copy-in could land, ruling 68 package L (lane w13-late, 2026-11-23; RULING-68-design.md 10 and 11.4)

Written only when `WDB_AFR_REPORT=1` made the recon (not the recon ruling 54 turns on by default) on a device with dependency
synchronisation state; otherwise nothing of them runs (one flag test per submit and present). The token and fingerprint are
`src/layer/mirror/afr_anchor_logic.h`'s (68.1): the skeleton is the frame's submits (calls of `vkQueueSubmit*`) on the queue of the
frame's present that carry a command buffer; a submit's token is FNV-1a 32 over the sorted signatures (each followed by a newline)
of the images it writes first in the frame (attachment writes, clears, copy / blit / resolve destinations, as the recon logs them;
an image the layer did not create, such as a swapchain image, has the signature `-`); `00000000`: it writes nothing first;
`fp_hash`: FNV-1a 64 over the tokens (4 bytes little-endian each). Keys are append-only. `tools/log2summary.py` prints them under
"Where the copy-in could land".

| Line | Level | When | Fields |
|---|---|---|---|
| `AFR_DEP_SKEL dev=D<n> why=<periodic\|change\|destroy> owner=<a\|b> queue=0x<q> submits=<n> cbs=<n> cbs_per_submit_max=<n> tokens=<n> tokenless=<n> fp_hash=<h64> stable_pm=<n> frames=<n>[ state=too_long] tok=<t0>,<t1>,...` | INFO | per owner: every 256th frame of that owner (`periodic`), a frame whose fingerprint differs from the owner's previous frame (`change`, at most once per 64 frames of the owner), and its last frame at device destruction (`destroy`) | `tokens`: submits with a token other than 0; `tokenless`: with token 0; `stable_pm`: permille of the owner's frames equal to its previous frame; `frames`: the owner's frames so far; `state=too_long`: more than 256 submits (the skeleton keeps the first 256); `tok`: the first 32 tokens (`,...` when there are more) |
| `AFR_DEP_JOBPOS dev=D<n> frame=<f> job=<seq> to=<a\|b> submits=<n> flush_at=<i> flush_cb=- flush_why=<w> img=<sig>:<ord>:<layout>:<first_tracked_submit\|->:<first_tracked_cb\|->:<kind> ... blind_cbs_before=<n> images=<n>` | INFO | the reader frame of every 64th change of owner, and of a change whose reader frame changed its skeleton (at most once per 16 changes) | `frame`: the present that made the job; `submits`: the reader frame's skeleton length; `flush_at`: the skeleton submits before the copy-in was submitted (`start`: 0; the next present: `submits`); `flush_cb`: `-` (whole submits only until 68.12); `flush_why`: ruling 67's reason (`start`, `touch_tracked`, ...; `held`: still held when the frame closed). One `img=` per job image (at most 16): the signature (split the field from the right: the signature holds colons), ordinal, its resting layout at the present (VkImageLayout), the skeleton index and command-buffer index of its first tracked use in the reader frame (`-`: none on that queue), and the kind of that use (`layout_barrier`, `render_pass`: the layer's layout notes; `read`, `copy_src`, `write`, `load`, `store`, `discard`, `barrier`: the recon's events). `blind_cbs_before`: command buffers on that queue that draw or dispatch (or have no access log) before the first tracked use of any job image; `images`: the job's images |
| `AFR_DEP_GPUPOS dev=D<n> frame=<f> owner=<a\|b> submits=<n> t_us=<t0>,<t1>,... clock=cpu present_us=<n>` | INFO | every 256th frame | **CPU** time (us after the previous present) at which each skeleton submit was made, and of the present. The design asks for GPU timestamps between the application's submits (`clock=gpu`); writing them needs a layer submit with a timestamp query between every two application submits (or a command buffer added to each batch), which changes the submit structure the anchors are judged on and is not cheap: not built. `clock=cpu` says the times are the CPU's |
| `AFR_DEP_XQ dev=D<n> frame=<f> queue=0x<q> at_main_submit=<i> may_touch=<0\|1\|-> why=<tracked\|blind\|undecided\|none\|no_job> wait_us=<n> main_submits=<n>` | INFO | every 64th frame, each submit on a queue other than the last present's (at most 16 per frame; then one `state=dropped dropped=<n>` line) | `at_main_submit`: the present queue's skeleton submits before it; `may_touch` / `why`: ruling 67's decision for it against the held job (or the newest one; `-` / `no_job`: none yet); `wait_us`: what the second-queue rule waited on the CPU before it; `main_submits`: the frame's skeleton length |
| `AFR_DEP_PAIR dev=D<n> sig=<sig> ords=<a>,<b> state=<pair\|ambiguous\|unstable> writ_a=<x>/<y> writ_b=<x>/<y> why=<qualification\|destroy> cross_a=<n> cross_b=<n> images=<n>` | INFO | evaluated every 64 frames from 16 frames of each owner on, for every signature with two or more tracked images; printed when the state changes (`qualification`) and once when the first image of the signature is destroyed or at device destruction (`destroy`, the newest evaluation) | 68.10's test, observed only (nothing is kept own): `pair`: two images each written in at least three quarters of one owner's frames and never in the other's; `ambiguous`: more than one image shows such a pattern for an owner; `unstable`: neither, after a pair was seen (a signature that never paired prints nothing). `writ_a`: frames of A in which ord `a` was written / A's frames; `writ_b`: the same for ord `b` and B; `cross_a`: A's frames in which ord `b` was written; `cross_b`: B's frames in which ord `a` was written |
| `AFR_DEP_FIRSTW dev=D<n> why=destroy sig=<sig> ord=<n> first_w_submit_p50=<i> last_w_submit_p50=<i> of=<n> first_w_ord_pm=<n> last_w_ord_pm=<n> frames=<n>` | INFO | each tracked image (needed and candidates) at its destruction or at device destruction | medians over the frames that wrote it: the skeleton index of its first and last write (a write on another queue counts at the present queue's submits before it), the frame's skeleton length (`of`), and the position of its first and last write in the frame's recorded work in permille (10-permille steps); `frames`: the frames that wrote it |

## Packed transfers (`WDB_AFR_XFER_PACK`; DECISIONS ruling 58, lane w8-pack, 2026-11-19; `docs/AFR.md` section 21)

With `WDB_AFR_XFER_PACK` unset or `off` (the default) none of these lines is written and no other line changes. Fields are only
ever appended.

| Line | Level | Fields |
|---|---|---|
| `AFR_XFER_PACK_SELFTEST dev=D<n> knob=<drop\|auto> rung=<dmabuf\|hostptr> result=<ok\|fail> cases=<n> packed=<n> fail=<case\|-> first_diff=<byte\|-> us=<n>` | INFO (fail: WARN) | once per device at creation, knob `drop` or `auto` on a shared rung: 67x33 B8G8R8A8 and R16G16B16A16_SFLOAT images, opaque and not, every content kind, both directions, through the live rung and the shaders; the GPU's stream against the reference encoder and the readback against the image. `fail=<format>:<content>:<opaque\|alpha>:<b2a\|a2b>:<step>`, step `stream` (the stream differs at byte `first_diff`) or `compare` (the readback differs at byte `first_diff`) or a transfer step. A failure turns packing off on the device (`why=selftest`) |
| `AFR_XFER_PACK dev=D<n> knob=<k> rung=<r> selftest=<ok\|fail\|->` | INFO | once per device, after the self-test (`-`: not run: memcpy rung or knob `raw`) |
| `AFR_XFER_PACK dev=D<n> pipelines=fail (...)` | WARN | the device's compute pipelines could not be made: every transfer raw, `why=pipeline` |
| `AFR_XFER_PACK_CHANNEL dev=D<n> client=<handover\|dep> tag=0x<h> knob=<k> mode=<code\|drop\|raw> why=<reason\|-> format=<VkFormat> opaque=<0\|1> nch=<channels sent> blocks=<n> raw_bytes=<n> slot_bytes=<n>` | INFO | per client channel, after `AFR_XFER_CHANNEL`. `mode=raw` with the channel's reason: `knob_raw`, `rung`, `format`, `pipeline`, `memory`, `storage`, `range`, `test_mark`, `selftest`, `budget` (chaos exec with a budget on B's memory) |
| `AFR_XFER_PACK_BENCH dev=D<n> rung=<r> dir=b2a extent=<w>x<h> format=<VkFormat> variant=<raw\|drop\|auto> opaque=<0\|1> content=<gradient\|scene\|noise> why=<reason\|-> raw_bytes=<n> sent_bytes=<n per transfer> ratio=<sent/raw> n=<n> packed=<n> out_p50_us=<f> in_p50_us=<f> out_min_us=<f> in_min_us=<f> legs_p50_us=<f> total_p50_us=<n> check=<ok\|mismatch\|->` | INFO (fail: WARN `result=fail step=<s>`) | with `WDB_TEST_XFER_BENCH` and the knob not off, after `AFR_XFER_BENCH`: per extent and format, B to A on the live rung, every variant; the image uploaded before each transfer; `out` / `in` the producer's and the consumer's leg from GPU timestamps; `total` submit to fence of both legs plus the host step; the first transfer checked byte for byte |
| `AFR_XFER_PACK_STATS why=<w> pack=<knob>` then per client `c` in `handover`, `dep`: ` pack_<c>_n=<transfers> pack_<c>_packed=<n> pack_<c>_raw_bytes=<n> pack_<c>_sent_bytes=<n> pack_<c>_ratio=<sent/raw, 3 decimals> pack_<c>_out_us_avg=<n> pack_<c>_in_us_avg=<n> pack_<c>_ts=<out stamps>/<in stamps> pack_<c>_raw_why=<reason:n,...\|->` | INFO | right after every `AFR_STATS` (process-wide counts since start). `raw_bytes` is what `off` would have sent, `sent_bytes` what crossed (a raw transfer counts its raw bytes). `out` / `in`: averages over the transfers with timestamps of the producer's leg (scratch copy and encoder, or the plain copy) and the consumer's (decoder and copy, or the plain copy), in us. `raw_why`: transfers that went raw by reason (`knob_raw`, `rung`, `format`, `pipeline`, `memory`, `storage`, `range`, `queue`, `test_mark`, `selftest`, `budget`, `backoff`; an opaque image backing off is sent as step 1 and counts as packed). The audit's reads count as `dep` transfers |

## GPU buffer writes on both devices (`WDB_AFR_BUFWRITE`; DECISIONS ruling 60, lane w9-bufwrite, 2026-11-19; `docs/AFR.md` 5.4, 18.5)

Fields are only ever appended. Under `WDB_AFR_BUFWRITE=owner`, `exec=both` or AFR off at creation no `buf_*` reason is noted;
`AFR_BUFW` is still written (its counts then show the owner / both split without ruling 60).

| Line | Level | Fields |
|---|---|---|
| `AFR_INIT ... bufwrite=<both\|owner\|inactive>` | INFO | appended. `inactive`: `exec=both`, or AFR off at creation |
| `AFR_BOTH_REASON dev=D<n> reason=<r> cmd=<vkCmd...> object=0x<cb> name=-` | INFO | new reasons: `buf_storage` (a draw or dispatch whose bound pipeline may write a storage buffer or storage texel buffer through a descriptor), `buf_unreflected` (... whose pipeline could not be reflected), `buf_bda` (... whose pipeline stores through a buffer device address), `buf_xfer` (an image-to-buffer copy, a query result copy or a buffer marker into a buffer that is not readback memory, or transform feedback). Once per reason per device, written by results tracking (section 15 of AFR.md; on by default under `exec=owner`) |
| `AFR_RESULTS ... both_buf_storage=<n> both_buf_unreflected=<n> both_buf_bda=<n> both_buf_xfer=<n>` | INFO | appended: render command buffers that ran on both devices, once per buffer-write reason they carry |
| `AFR_BUFW why=<w> bufwrite=<both\|owner\|inactive> frames=<n> cbs_submitted=<n> cbs_render=<n> cbs_owner_only=<n> cbs_both=<n> bufw_both=<n> bufw_only=<n> bufw_storage=<n> bufw_unreflected=<n> bufw_bda=<n> bufw_xfer=<n> owner_only_pct=<x.y> render_per_frame=<x.y> owner_only_per_frame=<x.y>` | INFO | right after every `AFR_STATS` (process-wide counts since start; continues past the log cap). A's half of every submit under an owner route: application command buffers (`cbs_submitted`), the render ones (`cbs_render`), those that ran on the owner only (`cbs_owner_only`), on both devices for any reason (`cbs_both`), with a buffer-write reason (`bufw_both`), with no other record-time or submit-time reason (`bufw_only`: they would have run on the owner only without ruling 60), per reason (a command buffer may count under several). `owner_only_pct` = `cbs_owner_only` / `cbs_render` in per cent; the per-frame values divide by `frames` (presents) |
| `AFR_DEP ... both_bufw=<n>`, `AFR_DEP_TOTAL ... both_bufw=<n>` | INFO | appended (dependency recon): render command buffers on both devices with a buffer-write reason |
| `AFR_BUFW_BUF dev=D<n> rank=<r> id=<n> buf=0x<wrapper> size=<bytes> how=<storage_rw\|storage_unknown> memory=<device_local\|host_visible> state=<live\|freed>` | INFO | at device destroy with `WDB_AFR_REPORT` set by hand (not the recon the default `WDB_AFR_DEPSYNC=auto` turns on): the `WDB_AFR_REPORT_TOP` largest buffers with `STORAGE_BUFFER` usage that a storage buffer descriptor at a binding not proven read-only named (`storage_rw`: a reflected pipeline writes the binding; `storage_unknown`: none reflected yet). `id`: creation order. `state=freed`: the application had freed it (the largest 256 freed ones are kept) |
| `AFR_BUFW_BUFS dev=D<n> live_storage_buffers=<n> written=<n> written_bytes=<n> device_local=<n> device_local_bytes=<n> freed=<n> listed=<n>` | INFO | after the `AFR_BUFW_BUF` lines |
| `AFR_AUDIT_INIT ... buf_mb=<n>` | INFO | appended: `WDB_AFR_AUDIT_BUF_MB` (default 64; 0: no buffer is compared) |
| `AFR_AUDIT ... buffers=<n> buf_mismatched=<n> buf_bytes=<n>` | INFO / WARN | appended: buffers compared at this audit's post phase, those that differed (each also counts in `mismatched` and makes the frame `result=mismatch`), bytes read back on both devices |
| `AFR_AUDIT_BUF dev=D<n> frame=<f> id=<n> buf=0x<wrapper> size=<bytes> how=<..> result=differ diff_bytes=<n> first_diff=<byte> diff_words=<n> a=<32 hex> b=<32 hex>` | WARN | a written storage buffer in device-local memory whose bytes differ between A and B after the audit frame ran on both devices; `diff_words`: 4-byte words that differ; `a` / `b`: A's and B's 16 bytes from the 4-byte word of the first difference; `result=equal` at DEBUG |
| `AFR_AUDIT_FAIL dev=D<n> frame=<f> phase=buffers step=<buf_staging\|buf_staging_type\|buf_staging_memory\|buf_staging_bind\|buf_staging_map\|buf_record\|buf_submit\|buf_wait\|b_queue_lock\|fence_lost\|b_out_of_use\|...> vk=<n>` | WARN | the buffers' readback failed (never turns AFR off; counted in `buf_fail`) |
| `AFR_AUDIT_STATS ... buffers_compared=<n> buf_mismatch=<n> buf_bytes=<n> buf_fail=<n>` | INFO | appended |
| `MIRROR_REFLECT ... pipes=<n> pipes_bufw=<n> pipes_unreflected=<n> pipes_bdaw=<n>` | INFO | appended: compute pipelines and graphics pipelines with shader stages, those that may write a storage buffer / texel buffer, that could not be reflected, that store through a buffer device address |
| `MIRROR_SHADOW_GPU_READBACK alloc=<id> type=<memory type> size=<bytes> name=<..> cmd=<vk...\|submit> rung=shadow reclassified=<0\|1> (...)` | WARN | once per allocation, at the first evidence that the GPU writes this shadowed upload allocation (DESIGN.md invariant 20a): a recorded transfer, image or attachment write into it (`cmd=` that command), or a submit whose draws or dispatches may write it through a writable binding of their pipeline or a device address (`cmd=submit`). A descriptor write alone is no evidence. The bytes a submit may write are merged from A into what the application maps once that submit is known done (REALAPPS U3). Replaces `MIRROR_ASSERT shadow_gpu_write` for such an allocation; the assertion remains only where the merge is impossible (no shadow, twin or internal mapping), or with `WDB_TEST_MEM=no_gpu_readback` |
| `MIRROR_SHADOW_GPU_READBACK_TOTAL allocs=<n> merges=<n> bytes=<n> submits=<n> ranges=<n> listed_bytes=<n> pending=<n> cancels=<n> d3d_upload_skips=<n> d3d_upload_rule=<0\|1> hulls=<n> unmapped_skips=<n> first_maps=<n>` | INFO | at device destroy when anything was listed, merged or skipped: allocations with evidence, ranges merged and their bytes, submits that listed ranges, the ranges and bytes listed, entries still pending, entries dropped for a failed submit, storage descriptors not recorded under D3D12's upload rule, whether that rule applied (vkd3d-proton), command-buffer lists that collapsed into per-allocation hulls (more than 64 ranges), done ranges not merged because the application had never mapped the allocation, and whole-allocation merges at such an allocation's first map |
| `MIRROR_GPU_WRITTEN why=<periodic\|...> dt_ms=<n> submits=<n> merges=<n> merged_bytes=<n> merged_bytes_per_s=<f> pending=<n> allocs=<n> d3d_upload_skips=<n> bda_reach=<n> hulls=<n> presents=<n> merges_per_frame=<f\|-> merged_bytes_per_frame=<f\|-> resolve_locked=<n>` | INFO | right after every `MIRROR_MEM` line of a device with shadowed memory: since the previous line, the submits that listed GPU-written shadowed ranges, the merges and their bytes; then the entries pending now, the allocations with evidence, the D3D12 upload-rule skips, the shadowed buffers a device-address store can reach, the hulls (totals); then, since the previous line, the application's presents and the merges and merged bytes per present (`-` when there was no present); last the submits that resolved their ranges under the tracker's lock because allocations were freed on other threads meanwhile (total). How to read it in a game's log: AFR.md 5.4 |

`WDB_TEST_MEM=no_gpu_readback` (testing): the reclassification is off (the negative control of the AFR bench's 26.7).

## The learning run and learned profiles (`WDB_AFR_LEARN`; DECISIONS ruling 63, lane w10-learn, 2026-11-20; `docs/AFR.md` 17.14)

Nothing below is written unless `WDB_AFR_LEARN=1` (with `WDB_AFR_EXEC=both` and `WDB_AFR_VERIFY=1`) or, for the owner-mode lines,
a `WDB_AFR_PROFILE` with `policy=discard` lines under the default `WDB_AFR_DEPSYNC=auto`. Existing lines gain fields only at their end.

| Line | Level | Fields |
|---|---|---|
| `AFR_LEARN_INIT dev=D<n> state=<on\|off> reason=<ok\|afr_off\|exec_owner\|no_verify\|no_transport\|no_recon> frames=<n> group=<n> settle=<n> baseline=<n>` | INFO | once per device with the knob set |
| `AFR_LEARN state=start dev=D<n> profile=<path> owner_pattern=<p>` | INFO | the file the profile is written to; the pattern the would-transfer counts follow |
| `AFR_LEARN state=baseline dev=D<n> frame=<f> frames=<n> exact=<0\|1> diff_px=<n> max_delta=<n> px=<n> yardstick=<exact\|noise_floor>` | INFO | the comparison with nothing spoiled |
| `AFR_LEARN state=noisy dev=D<n>: ...` | WARN | the baseline was not bit-equal |
| `AFR_LEARN state=control_differs dev=D<n> trial=<t> frames=<n> differ=<n> max_diff_px=<n> max_delta=<n>: ...` | WARN | a control trial (every ninth, nothing spoiled) differed beyond the floor; the floor is raised to it, and a later trial within only the raised floor (not within the baseline's) is uncertain, `why=within_control_floor` (W12-F1) |
| `AFR_LEARN state=idle dev=D<n> frame=<f>: ...` | INFO | every candidate so far is decided (then `AFR_LEARN_TABLE`, `AFR_LEARN_SUMMARY why=idle`, the profile) |
| `AFR_LEARN state=stopped dev=D<n> frame=<f> why=<b_out_of_use\|no_b_queue\|spoil_failed\|repair_failed> (...)` | WARN | learning ends; the trial in progress counts as needed |
| `AFR_LEARN_CANDIDATE dev=D<n> n=<i> sig=<sig> ord=<n> bytes=<n> state=candidate spoil=<float\|uint\|sint\|depth\|stencil\|depth_stencil> reason=<class> first=<first>` | INFO | an image the selection would synchronise in owner mode |
| `AFR_LEARN_CANDIDATE ... state=not_learnable why=<compressed\|multiplanar\|multisampled\|sparse\|unknown_format\|no_channel>` | INFO | it cannot be spoiled and repaired; the profile does not name it |
| `AFR_LEARN_TRIAL dev=D<n> trial=<t> control=0 images=<n> spoiled=<n> frames=<n> differ=<n> above=<n> uncertain=<n> max_diff_px=<n> max_delta=<n> verdict=<needed\|not_needed\|uncertain> why=<above_floor\|uncertain\|too_few_frames\|equal\|within_floor> members=<i:sig/ord,...>` | INFO | one judged trial (`control=1`: a control trial, shorter line) |
| `AFR_LEARN_TRIAL_START dev=D<n> trial=<t> control=<0\|1> images=<n> frame=<f>` | DEBUG | |
| `AFR_LEARN_RESULT dev=D<n> n=<i> sig=<sig> ord=<n> result=<needed\|not_needed\|uncertain\|not_learnable> bytes=<n> frames=<n> differ=<n> max_diff_px=<n> max_delta=<n> trial=<t> group=<n>` | INFO | a candidate decided |
| `AFR_LEARN_TABLE dev=D<n> n=<i> sig=<sig> ord=<n> result=<r> bytes=<n> frames=<n> differ=<n> max_diff_px=<n> max_delta=<n> why=<w>` | INFO | the final table, one per candidate (`untested`: not yet tried) |
| `AFR_LEARN_SUMMARY dev=D<n> why=<idle\|stopped\|exit> frame=<f> candidates=<n> needed=<n> uncertain=<n> not_needed=<n> not_learnable=<n> untested=<n> bytes_needed=<n> bytes_not_needed=<n> trials=<n> controls=<n> controls_differ=<n> spoils=<n> spoil_skips=<n> heals=<n> heal_images=<n> heal_skips=<n> floor_frames=<n> floor_exact=<0\|1> floor_diff_px=<n> floor_max_delta=<n> profile=<path>` | INFO | after the table |
| `AFR_LEARN_PROFILE dev=D<n> state=<written\|error> path=<p> images=<n> why=<progress\|idle\|stopped\|exit>` (`errno=<n>` on error) | INFO / WARN | the profile file |
| `AFR_LEARN_FAIL dev=D<n> frame=<f> step=<spoil:<step>\|repair:<step>> ...` | WARN | a spoil or a repair copy failed (learning stops) |
| `AFR_VERIFY ... exact=0 learn=1 shown=a` | INFO | during learning a frame of B that differs is not an ERROR: A's own picture is presented instead; `diff_px` / `max_delta` are measured at tolerance 0. An equal frame is logged at DEBUG with `learn=1` |
| `AFR_DEP_IMAGE dev=D<n> state=left_out sig=<sig> ord=<n> line=<n> policy=discard audited=<0\|1>` | INFO | owner mode: a profile line left the image out |
| `AFR_DEP_PROFILE_PROMOTED dev=D<n> image=0x<h> sig=<sig> ord=<n> frame=<f> audit=<class>: ...` | WARN | the audit found a left-out image different: it is synchronised from the next present on, for the rest of the run (`state=refused step= vk=` when its channels could not be made) |
| `AFR_DEP_SYNC_PERIOD dev=D<n> frame=<f> syncs=<n> images=<n> bytes=<n> us_avg=<n> promotions=<n> profile_left=<n> profile_left_bytes=<n> profile_saved_syncs=<n> profile_saved_bytes=<n> profile_promoted=<n>` | INFO | every 256 presents under `auto` in owner mode, cumulative (a program stopped from outside never writes `AFR_DEP_SYNC_TOTAL`) |
| `AFR_DEP_SYNC_TOTAL ... profile_left=<n> profile_left_bytes=<n> profile_saved_syncs=<n> profile_saved_bytes=<n> profile_promoted=<n> learn=<0\|1>` | INFO | appended: images the profile left out and their A memory size, transfers not made because of it (an owner change after the owner wrote one) and their bytes, images the audit promoted |

## Each card keeps its own history (`WDB_AFR_HISTORY`; DECISIONS ruling 66, lane w11-learn2, 2026-11-20; `docs/AFR.md` 17.15)

Nothing below is written unless `WDB_AFR_HISTORY=own` or a profile line `policy=own`, except the fields appended to existing lines
(which read `history=sync own_images=0 ...` and `own_history=0` otherwise). Since this lane `AFR_DEP_SYNC_PERIOD` is written every
256 presents in owner mode whenever dependency synchronisation has state, not only under `auto`.

| Line | Level | Fields |
|---|---|---|
| `AFR_DEP_OWN dev=D<n> state=init history=own exec=<owner\|both>: ...` | INFO | once per device with the switch set |
| `AFR_DEP_OWN dev=D<n> image=0x<h> state=own frame=<f> sig=<sig> ord=<n> bytes=<n> why=<switch\|profile> last=<copied\|current> written_a=<w>/<n> written_b=<w>/<n>` | INFO | once per image: from the change of owner after frame `<f>` it is never copied again. `last=copied`: that change of owner copied it one last time; `current`: the other device already held the newest contents. `written_a` / `written_b`: the frames each device owned after which it was written, of those looked at |
| `AFR_DEP_SYNC_TOTAL ... history=<sync\|own> own_images=<n> own_bytes=<n> own_saved_syncs=<n> own_saved_bytes=<n> profile_uncertain=<transfer\|discard>` | INFO | appended: images kept own and their slot bytes; image copies not made because of it (a change of owner at which one was due) and their bytes; `WDB_AFR_PROFILE_UNCERTAIN` (ruling 64) |
| `AFR_DEP_SYNC_PERIOD ... history=<sync\|own> own_images=<n> own_bytes=<n> own_saved_syncs=<n> own_saved_bytes=<n>` | INFO | appended, cumulative |

## Own history for ping-pong pairs (`WDB_AFR_HISTORY=own_pairs`; DECISIONS ruling 68.10, lane w13-pairs, 2026-11-23; `docs/AFR.md` 17.19)

Nothing below is written unless `WDB_AFR_HISTORY=own_pairs` or a profile line `policy=own_pair`, except `history=` on
`AFR_DEP_INIT` (every such line) and the two fields appended to `AFR_DEP_SYNC_PERIOD` (0 otherwise). `history=` on
`AFR_DEP_SYNC_TOTAL`, `AFR_DEP_SYNC_PERIOD` and `AFR_DEP_OWN state=init` reads `own_pairs` under the new value. A half of a pair kept
own also has its `AFR_DEP_OWN ... state=own` line (17.15's format); the audit classes it `own_history`.

| Line | Level | Fields |
|---|---|---|
| `AFR_DEP_INIT ... tracking=` | INFO | ` history=<sync\|own\|own_pairs>` appended (after `at_knob=` / `at_why=`): `WDB_AFR_HISTORY` as parsed |
| `AFR_DEP_OWN dev=D<n> state=init history=own_pairs exec=<owner\|both>: ...; a ping-pong pair ... (ruling 68.10: ...)` | INFO | once per device with the value set |
| `AFR_DEP_OWNPAIR dev=D<n> state=<pair\|refused\|broken\|dissolved> frame=<f> sig=<sig> ords=<a>,<b> writ_a=<w>/<n>,<w>/<n> writ_b=<w>/<n>,<w>/<n> why=<w> reads=<seen\|blind> rd_a=<a0>,<b0> rd_b=<a1>,<b1>` | INFO | (review 4 P5: was `AFR_DEP_PAIR`, which package L keeps; ruling 68.10a: `reads`: whether the recon saw read edges of either half, `rd_a` / `rd_b`: A's / B's frames in which each half's first access was a read, first image then second; a refusal can be `read_pattern`, re-decided at every present) `pair` (why `switch` or `profile`): two images of the signature qualified (their last synchronisation is the change of owner after `<f>`); `writ_a`: of the frames A owned and that were looked at, those after which each image was written (first image, then the second); `writ_b` the same for B. `refused` (at most 8 lines per reason; for good): `third`, `rotating`, `partial`, `sparse`, `alias`, `planar`, `profile`, `profile_half`, the first two images of the signature named. `broken` (`both_writers`: the owner wrote the other device's half; `layout`: a layout the copy cannot use; `cap`): the pair goes back to synchronisation for good; `dissolved` (`partner_gone`): its partner was destroyed |
| `AFR_DEP_IMAGE dev=D<n> state=own_pair image=0x<h> sig=<sig> ord=<n> partner_ord=<n> writer=<a\|b> frame=<f> bytes=<n>` | INFO | once per half, when both halves are kept own: from then on, after each frame of `writer`, this half is copied into its partner on the same card |
| `AFR_DEP_IMAGE dev=D<n> state=tracked ... policy=own_pair ...` | INFO | a profile line said `policy=own_pair` (17.13's line; `policy=` gains the value) |
| `AFR_DEP_OWNPAIR_COPY dev=D<n> frame=<f> on=<a\|b> pairs=<n> bytes=<n>` | DEBUG | each same-card copy submitted (`bytes`: the partners' slot sizes) |
| `AFR_DEP_OWNPAIR_AUDIT dev=D<n> frame=<f> owner=<a\|b> pairs=<n>` | DEBUG | an audit frame: the pattern owner's half copied into the partner on its card, the other card's own half copied back over it |
| `AFR_DEP_OWNPAIR_DECIDE dev=D<n> frame=<f> sig=<sig> images=<n> why=<w> ord:writ_a/seen_a,writ_b/seen_b= <ord>:<w>/<n>,<w>/<n> ...` | DEBUG | every 64th present and at a pair: the decision for each signature with two or more candidate images, with each image's counters |
| `AFR_DEP_FAIL dev=D<n> frame=<f> step=own_pair_<step> on=<a\|b> pairs=<n> vk=<r>` | WARN | a same-card copy could not be recorded or submitted (`pair_objects`, `pair_command_pool`, `pair_command_buffer`, `pair_fence`, `pair_fence_lost`, `pair_wait`, `pair_record`, `pair_fence_reset`, `b_out_of_use`, `submit`, `b_queue_lock`): AFR off |
| `AFR_DEP_OWNPAIR_TOTAL dev=D<n> history=<h> own_pairs=<n> own_pair_copies=<n> own_pair_bytes=<n> own_pair_idle=<n> own_pair_refused=<n> own_pair_broken=<n> own_pair_dissolved=<n> own_pair_fails=<n> second_queue_waits=<n> second_queue_wait_us=<n> reuse_waits=<n>` | INFO | at device teardown, after `AFR_DEP_SYNC_TOTAL` (with `own_pairs` set, or after a pair or a refusal): pairs made; same-card copies (pair copies, one per pair and frame) and their bytes; owner frames that did not write their half (nothing copied); signatures refused; pairs broken and dissolved; failed copies; submits on another queue that waited on the CPU for a same-card copy and the time; slot reuses that waited for a fence |
| `AFR_DEP_SYNC_PERIOD ... own_pairs=<n> own_pair_copies=<n>` | INFO | appended, cumulative |
| `afr: WDB_TEST_OWN_PAIR_FAULT=<skip\|cross>: own pairs are broken on purpose (test only: the picture check must fail)` | WARN | test only |

| `AFR_DEP_IMAGE dev=D<n> state=tracked ... policy=<transfer\|own> bytes=<n> rung=<r> evidence=<needed\|uncertain>` | INFO | `policy=own` for a profile's own line (it was `policy=transfer` always); `evidence=` appended (ruling 64) |
| `AFR_DEP_IMAGE dev=D<n> state=left_out ... audited=<0\|1> evidence=<needed\|uncertain>` | INFO | appended (ruling 64: `uncertain` with `WDB_AFR_PROFILE_UNCERTAIN=discard`) |
| `AFR_PROFILE_ERROR line=<n> reason=unknown_policy text="..."` | WARN | a `policy=` value this layer does not know: the line is kept and read as `policy=transfer` (an older layer skipped such a line with `reason=bad_value`) |
| `AFR_AUDIT ... own_history=<n>` | INFO | appended: image results of this audit classed `own_history` (an image kept own; a difference is expected, never a mismatch) |
| `AFR_AUDIT_RES ... class=own_history ...` | DEBUG | the class of such an image |
| `AFR_AUDIT_SUMMARY ... suggest=<s> own_history=<n>` | INFO | appended |
| `AFR_AUDIT_STATS ... buf_no_src=<n> own_history=<n>` | INFO | appended |

## Uncertain images settled, needed images learned level by level (rulings 64, 65; lane w11-learn2, 2026-11-20; `docs/AFR.md` 17.16)

Written only with `WDB_AFR_LEARN=1` (and its conditions), except `AFR_DEP_IMAGE`'s fields, which every tracked image's line has.

| Line | Level | Fields |
|---|---|---|
| `AFR_LEARN_RETRY dev=D<n> trial=<t> n=<i> control=1 frames=<n> differ=<n>` | INFO | the control half of a retry (nothing spoiled) |
| `AFR_LEARN_RETRY dev=D<n> trial=<t> n=<i> control=0 sig=<sig> ord=<n> rep=<r>/<R> spoiled=<0\|1> verdict=<needed\|not_needed\|uncertain> why=<equal\|above_exact\|larger_delta\|more_texels\|like_control\|unmeasured\|too_few_frames> z=<f> differ=<n>/<n> control_differ=<n>/<n> max_diff_px=<n>/<n> max_delta=<n>/<n>` | INFO | one repeat: the image spoiled alone against the control just before it (spoiled / control) |
| `AFR_LEARN_RESULT ... group=1 retries=<needed>/<not needed>/<uncertain>` | INFO | appended when the retries decided the image |
| `AFR_LEARN_LEVELS dev=D<n> n=<i> sig=<sig> ord=<n> dim=<mips\|layers> count=<n> state=start` | INFO | a needed image's levels (then its layers) are learned |
| `AFR_LEARN_LEVELS dev=D<n> n=<i> sig=<sig> ord=<n> dim=<mips\|layers> count=<n> needed=<list\|*>` (` why=levels_inconsistent`) | INFO | what is needed (`*`: all) |
| `AFR_LEARN_TRIAL dev=D<n> trial=<t> control=0 kind=level n=<i> dim=<mips\|layers> subset=<list> spoiled=<0\|1> frames=<n> differ=<n> max_diff_px=<n> max_delta=<n> verdict=<v> why=<w>` | INFO | one level trial |
| `AFR_LEARN_TRIAL_START ... kind=<search\|control\|retry_control\|retry\|level> images=<n> frames=<n> frame=<f>` | DEBUG | `kind=` and `frames=` inserted |
| `AFR_LEARN state=repair dev=D<n> frame=<f> images=<n> new_channels=<n> no_channel=<n> layout_unknown=<n> (...)` | INFO | the repair's reach: at the first repair and whenever it made or failed to make a channel |
| `AFR_LEARN_TABLE ... why=<w> retries=<n>/<n>/<n> need_mips=<list\|*> need_layers=<list\|*> tiles_changed_pct=<min>/<median>/<max>` | INFO | appended; `tiles_changed_pct` (measurement D, `-` without a sample): the share of 64x64 tiles of the base level that changed between two consecutive writes |
| `AFR_LEARN_TABLE ... tiles_changed_pct=<p> bytes_copied=<n>` | INFO | appended (W12-F4): what owner mode copies of a needed or uncertain image (the slot of its `need_mips` / `need_layers` subset; the whole image otherwise), 0 for the rest. `AFR_LEARN_SUMMARY bytes_needed=` adds these, and counts a needed image's levels left out under `bytes_not_needed=` |
| `AFR_LEARN_RESULT dev=D<n> n=<i> sig=<sig> ord=<n> result=uncertain bytes=<n> why=halves_inconsistent trial=<t>` | INFO | W12-F2: both halves of a group that changed the frame came back not needed; their members are uncertain (synchronised) |
| `AFR_DEP_SYNC_PERIOD ... own_saved_bytes=<n> syncs_none=<n>` | INFO | appended (W12-F3), cumulative: owner changes at which nothing was due. Owner changes = `syncs` + `syncs_none` (plus `skip_no_images` of the totals); per change of owner divide by that, not by `syncs` |
| `AFR_LEARN_SUMMARY ... profile=<p> retries=<n> retry_controls=<n> level_trials=<n> repair_extra=<n> repair_no_channel=<n> tile_samples=<n>` | INFO | appended |
| `AFR_LEARN_FAIL dev=D<n> frame=<f> step=tiles:<step> vk=<n> (...)` | WARN | the tile measurement's read-back failed: it stops, learning goes on |
| `AFR_DEP_IMAGE dev=D<n> state=tracked ... evidence=<e> mip_mask=0x<m> layers=<base>+<count> subset_why=<-\|subset_out_of_range\|layers_hull>` | INFO | appended (ruling 65): the levels (bit m = level m, `0x0`: all) and layers (`0+0`: all) the transfer carries |

A learned profile's lines (`docs/AFR.md` 17.16): `image sig=<sig> ord=<n> policy=transfer when=written evidence=uncertain # ...` and
`image sig=<sig> ord=<n> policy=transfer when=written need_mips=<list> # ...`, each followed by
`image sig=<sig> ord=<n> policy=transfer when=written # the same image for a reader without ...: transfer it whole`.

## The B stall trace (`WDB_B_TRACE=1`; src/layer/mirror/btrace.{h,cpp}; the stall lane, `wdb/dist/reports-2616904/twocard/stall/STALL.md`)

Off by default: nothing is recorded and every hook is one relaxed load. On, the layer keeps a bounded trace (16384 records, 8192
semaphores; a mutex, heap at first use only) of every queue operation on A and B: the application's submits as each device got them
(only the semaphores that device has; `app_not_sent`: B's half was not sent), `vkQueueBindSparse`, host signals (the application's
and the layer's own), the layer's own submits (tags `present_consume`, `handover_out`, `pt_copy_out`, `pt_copy_in`, `pt_a`,
`pt_forward`, `dsync_recorded`, `dsync_pair`, `dsync_buf`, `results_fence`; host signals `dsync_signal`, `dsync_signal_abandon`),
per semaphore its last 12 signals per device and the highest value each device was given, the last 64 waits given to a device
before a signal of that value was (wait-before-signal), and the threads inside a layer wait (application `vkWaitSemaphores`,
`vkWaitForFences`, `vkQueuePresentKHR`, B's queue lock, the dependency second-queue wait, the present thread's B-frame and copy-in
waits). At the first B failure (a `b_lag_timeout` on a semaphore, or any `b_fail` while B is still usable), or at the present of
frame `WDB_TEST_B_TRACE_DUMP_AT`, it writes once, at ERROR, just before `MIRROR_B_DEGRADED`:

| Line | Meaning |
|---|---|
| `MIRROR_B_TRACE state=on ring=<n> sems=<n> dump_at_frame=<n>` | INFO, per instance: the trace is on |
| `MIRROR_B_STALL head why=<b_lag_timeout\|knob\|reason> what=<call> sem=0x<wrapper> want=<v> b_has=<v> frame=<n> records=<n> sems=<n> b_usable=<0\|1>` | the dump starts: the semaphore (application handle) and value B did not reach, B's value then |
| `MIRROR_B_STALL sem role=chain<d> key=0x.. kind=<app\|layer>,<timeline\|binary>[,destroyed] want=<v> a_now=<v> b_now=<v> a_given=<v> b_given=<v> real_a=0x.. real_b=0x.. signals=<dev>[h]:<value>@<seq>/<age ms>,...` | one semaphore of the chain: its value on each device now, the highest value each device was given (submitted or host-signalled), its last signals (`h`: host signal; `seq` names a `rec` line) |
| `MIRROR_B_STALL lag role=chain<d> key=0x.. polls=<n> behind=<n> timer_ms=<n> timer_polls=<n> timer_b_moved=<n> timer_gap_max=<n> a_at_start=<v> b_at_start=<v> a_last=<v> b_last=<v> last_poll_ms=<n>` | the counter-value lag watch on that semaphore: polls in all and polls that found B behind; for the timer in force, its age, its polls, at how many of them B had moved on, the most values B was behind, A's and B's values at its start and at the last poll. A timer of seconds with `timer_b_moved` > 0 is a B that kept moving: not a stall |
| `MIRROR_B_STALL rec role=<b_signaller\|a_signaller\|its_b_half\|ahead_on_queue\|queue_tail> seq=<n> dev=<A\|B> q=0x.. qa=0x.. tag=<site>[:<why>] route=<mirror\|owner_a\|owner_b> age_ms=<n> tid=<n> pre_us=<n> batches=<n> cbs=<sent>/<app> r=<VkResult> waits=<key>:<v>(now=<v>,<ok\|NOT_REACHED>[,wbs]),... signals=...` | one record. `b_signaller`: the B submit that should reach the value; `pre_us`: the call's time in the layer before this device's driver call (the layer's CPU waits included); `wbs`: the wait was given to that device before a signal of its value; `now=?`: unknown (destroyed, binary) |
| `MIRROR_B_STALL verdict depth=<d> key=0x.. want=<v> b_signal=<none\|seq<n>> ...` | the chain's end: `b_signal=none`: no signal of that value was ever given to B (its A signaller and that submit's B half follow); `waits_met=1`: B was given the signal and its waits are reached, so B's queue is held by earlier work (`ahead_on_queue`) or is merely behind |
| `MIRROR_B_STALL wbs seq=<n> dev=<A\|B> q=0x.. key=0x.. want=<v> given=<v> now=<v> age_ms=<n>` | a wait-before-signal that the device has not reached yet (newest 24) |
| `MIRROR_B_STALL waiting tid=<n> in=<what> obj=0x.. for_ms=<n>` | a thread inside a layer wait |
| `MIRROR_B_STALL jobs in_flight=<n\|?>` / `MIRROR_B_STALL end` | dependency jobs in flight (`?`: the dump ran inside a B failure, where the jobs mutex may be held); the end of the dump |

The chain follows B's unmet waits from the value B did not reach (depth up to 8). The `queue_tail` lines give each queue's last six
records (both devices, up to 16 queues).

