# WP12 GOT core: scan_got and got_store

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. No lane, bench or agent runs it on a real machine; the kits run it only with `--with-isolation` (DECISIONS-addendum-4.md, ruling 62). The lavapipe benches run it in Docker on a software renderer, where it falls back and no GPU is touched.

`WDB_TEST_ISOLATE=got` gives device B its own kernel VM on one card by bypassing libdrm_amdgpu's device dedup for B's
`vkCreateDevice` only. Everything around it - the routing hook, the thread-local flag, the RAII window, run-time
verification, the topology verdict, the logging, the tests and the kit - was built first, with two functions in
`src/layer/mirror/isolate.cpp` left to the owner:

- `GotScan scan_got(void* handle, const std::vector<std::string>& names);`
- `bool got_store(const GotSlot& s, uintptr_t value, std::string* err);`

The owner asked for them and both are implemented to this contract (2026-11-17; section 7 says what was tested and what
is still unproven). This file remains the contract they follow.

Invariant 21 (DESIGN.md) is binding: the slot is patched only for the duration of one call, routing happens only on the
thread with `t_isolate` set, the slot is restored byte-for-byte before `icd_create_device` returns, and the store is a
single aligned 8-byte atomic (another thread, or `_dl_fixup`, may read the slot during the window and must never see a
torn pointer; the tests cannot tell an atomic store from a plain aligned one, so this rests on the code). Isolation is never assumed without proof.

What the surrounding code already guarantees (so `got_store` does not have to):

- **Originals never go away.** `IsoWindow::open` publishes the hooks' originals (`amdgpu_device_initialize`,
  `amdgpu_device_initialize2`) with release ordering *before* the first `got_store`, and never clears or changes them. A
  later window with a different libdrm is refused (`no_init2`). So whenever any thread reaches a hook through a slot,
  including on aarch64 with a stale load of the slot, the hook has a valid original to call.
- **A failed restore is safe forever.** If restoring a slot fails, that slot keeps pointing at the hook. With `t_isolate`
  clear on every thread, the hook calls the original: behaviour identical to the unpatched slot. That is the designed safe
  state; the window still reports `reason=restore` (and an extra ERROR line naming the slot), and B falls back to
  `record_only`.
- **No slot is ever patched without a restore record.** `open()` reserves the restore list up front and records each slot
  before storing into it; `close()` (also run by the destructor) restores whatever is recorded.
- **B's fd is read under the lock.** `close()` calls `amdgpu_device_get_fd` on the one routed handle while it still holds the
  window lock, and only when B's `vkCreateDevice` succeeded and exactly one call was routed; `verify_isolation` reads that
  copy, never the hooks' globals.

## 1. The data structures (from `isolate.h`)

```c++
struct GotSlot {
    uintptr_t addr;      // the slot in memory: dlpi_addr + r_offset
    uintptr_t saved;     // *(uintptr_t*)addr at scan time - what restore writes back
    std::string sym;     // "amdgpu_device_initialize" or "amdgpu_device_initialize2"
    bool glob_dat;       // R_*_GLOB_DAT (an -fno-plt build) rather than R_*_JUMP_SLOT
    bool relro;          // the slot lies in the read-only part of PT_GNU_RELRO
    bool lazy;           // the slot currently holds a lazy-binding stub (an address inside the object's .plt/.plt.sec)
    std::string version; // the import's .gnu.version: "<version>@<file>", or "unversioned"
};
struct GotScan {
    bool ok;                      // the object could be inspected (an empty slot list is NOT an error)
    std::string detail;           // why not, when !ok
    std::string path;             // the object's file (optional; informational)
    std::vector<GotSlot> slots;   // one per matched relocation
    uintptr_t plt_lo, plt_hi;     // the object's .plt/.plt.sec range (for the lazy-stub test); 0/0 if unknown
};
```

## 2. `scan_got(handle, names)`

Return every JUMP_SLOT / GLOB_DAT relocation of the object behind the dlopen `handle` whose symbol name is in `names`,
with each slot's current value read into `saved`.

Steps:

0. **Architecture.** x86_64 and aarch64 only. On any other architecture return `ok = false` with
   `detail = "scan_got: unsupported architecture"` (-> `reason=no_slot`); do not guess relocation numbers.
1. `dlinfo(handle, RTLD_DI_LINKMAP, &lm)` to get the `struct link_map*`. `lm->l_addr` is the load bias; `lm->l_ld` is the
   object's `PT_DYNAMIC`.
2. Find the object's `dl_iterate_phdr` entry by **`l_ld` (or name), not by `dlpi_addr`**: the entry whose `PT_DYNAMIC`
   satisfies `dlpi_addr + p_vaddr == (uintptr_t)lm->l_ld`, or whose `dlpi_name` equals `lm->l_name`. Load biases are not
   unique (a non-PIE executable and the vDSO can both have bias 0), so `dlpi_addr == l_addr` can pick the wrong object. You
   need its program headers for the `PT_GNU_RELRO` test; the load bias for slot addresses is that entry's `dlpi_addr`
   (== `l_addr`).
3. Walk `PT_DYNAMIC` and read the tags:
   - `DT_SYMTAB` (`ElfW(Sym)*`), `DT_STRTAB` (`const char*`), `DT_SYMENT`.
   - `DT_JMPREL` + `DT_PLTRELSZ` + `DT_PLTREL` (the PLT relocations; `DT_PLTREL` says RELA or REL - on x86_64 and aarch64
     it is RELA).
   - `DT_RELA` + `DT_RELASZ` + `DT_RELAENT` (the general relocations; GLOB_DAT for `amdgpu_device_initialize` lives here on
     an `-fno-plt` build).
   - For `.gnu.version`: `DT_VERSYM` (`ElfW(Half)*`, one per symbol), `DT_VERNEED` + `DT_VERNEEDNUM` and `DT_VERDEF` to map a
     versym index to a version string. Mask the versym with `0x7fff` (bit 15 is the "hidden" flag); 0 and 1 mean
     unversioned. For an import, walk the `ElfW(Verneed)` chain and its `ElfW(Vernaux)` entries and match
     `vna_other == (versym & 0x7fff)`; the version is `strtab + vna_name`, the file `strtab + vn_file`.
   - **Which `d_ptr` values are already relocated (per tag).** glibc (`elf/get-dynamic-info.h`) rewrites these in place to
     run-time addresses: `DT_HASH`, `DT_PLTGOT`, `DT_STRTAB`, `DT_SYMTAB`, `DT_RELA`/`DT_REL`, `DT_JMPREL`, `DT_VERSYM` and
     `DT_GNU_HASH`. It does **not** relocate `DT_VERNEED` or `DT_VERDEF`: add `l_addr` to those yourself. For portability
     (other libcs, and architectures whose `.dynamic` is read-only and never rewritten), use a guard rather than trusting a
     per-tag table: `addr = d_ptr < l_addr ? l_addr + d_ptr : d_ptr` (a link-time address in a shared object is always below
     its load bias; a relocated one is at or above it).
4. For each relocation in `DT_JMPREL` and in `DT_RELA`:
   - type = `ELF64_R_TYPE(r_info)`; sym index = `ELF64_R_SYM(r_info)`.
   - keep it only if the type is a jump slot or glob-dat for this architecture:
     - x86_64: `R_X86_64_JUMP_SLOT` (7), `R_X86_64_GLOB_DAT` (6).
     - aarch64: `R_AARCH64_JUMP_SLOT` (1026), `R_AARCH64_GLOB_DAT` (1025).
   - symbol name = `strtab + symtab[symidx].st_name`; keep it only if it is in `names`.
   - `slot.addr = dlpi_addr + r_offset`; `slot.saved = *(uintptr_t*)slot.addr`; set `glob_dat` from the type.
   - **De-duplicate by `slot.addr`.** `DT_RELA` + `DT_RELASZ` may cover `.rela.plt` too (some linkers lay `.rela.plt` out
     right after `.rela.dyn` and include it in `DT_RELASZ`), so the same relocation can be seen twice. One slot per address.
   - `slot.version` from `DT_VERSYM[symidx] & 0x7fff` mapped through verneed (above); "unversioned" if 0/1.
   - `slot.relro = true` if `slot.addr` lies within any `PT_GNU_RELRO` segment
     (`dlpi_addr + p_vaddr .. + p_memsz`). (The dynamic loader has already applied RELRO by the time our layer runs, so a
     relro slot's page is currently read-only.)
   - `slot.lazy = (slot.saved >= plt_lo && slot.saved < plt_hi)` once you have the `.plt`/`.plt.sec` range; a JUMP_SLOT that
     has not yet been bound points into `.plt`. **Prefer the section headers**: open `lm->l_name` read-only, read the ELF
     header, the section headers and `.shstrtab`, and take `.plt` (and `.plt.sec` on x86_64 with IBT) as
     `l_addr + sh_addr .. + sh_size`. The weaker fallback is the object's executable `PT_LOAD` segment (when the file cannot
     be read, or has no section headers). Its consequence: any value pointing anywhere into the driver's own code is then
     accepted as "lazy", so an interposer that lives *inside* the driver object is not detected as `interposed` (one in any
     other object still is). Record which source was used in `GotScan::detail` so it shows up in diagnostics.
5. Set `ok = true` even when `slots` is empty (a statically linked or non-RADV driver legitimately has no such import -
   that is `no_slot`, not an error). Set `ok = false` only when the object could not be inspected at all, with `detail`.

Error mapping (done for you in `IsoWindow::open`): `!ok || slots.empty()` -> `reason=no_slot` (this includes an unsupported
architecture).

Notes:
- `names` is `{"amdgpu_device_initialize", "amdgpu_device_initialize2"}`. RADV imports the former
  (`ac_linux_drm.c:58`); if a build imports the latter directly, patch that slot too - the hook for it
  (`wdb_iso_hook_init2`) is already written.
- The test DSOs (`tests/unit/got_dso`) import `got_provider_fn`; `scan_got(handle, {"got_provider_fn"})` must work on them.
  They are built lazy, `-z now -z relro`, and `-fno-plt`, so you get a JUMP_SLOT, a relro JUMP_SLOT, and a GLOB_DAT.

## 3. `got_store(s, value, err)`

Write `value` into the slot at `s.addr` as a single aligned 8-byte atomic release store, handling RELRO.

1. If `!page_writable(s.addr)` (that helper is implemented; `s.relro` is the usual reason), first record the page's
   **current** protection (from `/proc/self/maps`, the same source `page_writable` reads), then `mprotect` the page(s)
   spanning `[s.addr, s.addr + 8)` to that protection plus `PROT_WRITE`. Page-align the start with
   `s.addr & ~(uintptr_t)(sysconf(_SC_PAGESIZE) - 1)` and cover 8 bytes (a slot never straddles a page in practice, but
   round the length up anyway). On `mprotect` failure return `false` with `*err` set; write nothing.
2. Do the store: `std::atomic_ref<uintptr_t>(*reinterpret_cast<uintptr_t*>(s.addr)).store(value, std::memory_order_release);`
   (or `__atomic_store_n((uintptr_t*)s.addr, value, __ATOMIC_RELEASE)`). It must be one aligned 8-byte store so a concurrent
   `_dl_fixup` or another thread's call through the slot never reads a torn pointer. GOT slots are naturally 8-byte aligned.
3. If you changed the protection, put back the page's **original** protection recorded in step 1 - not a hard-coded
   `PROT_READ` (a page can carry other bits, and a non-relro `.got.plt` is normally already writable, so only touch
   protection when you changed it). If this final `mprotect` fails, the value is already stored: return `true` but set
   `*err` so the caller can log it; never undo a completed store.
4. Return `true`.

Error mapping (done for you in `IsoWindow`): a failed install store -> `reason=mprotect` (after the already-patched slots
are rolled back); a failed restore store, in that rollback or in `close()` -> `reason=restore`, plus an ERROR naming the
slot. The slot then keeps pointing at the hook, which is safe (see the top of this file).

`got_store` is used both to install the hook (`value = &wdb_iso_hook_init` / `&wdb_iso_hook_init2`) and to restore
(`value = s.saved`). Restore must reproduce `s.saved` exactly; the window relies on that for invariant 21.

## 4. The source facts (verified against libdrm 2.4.134 and Mesa main, 2026-10-21)

- `amdgpu_device_initialize2(int fd, bool deduplicate_device, uint32_t* major, uint32_t* minor, amdgpu_device_handle*)`:
  `amdgpu/amdgpu.h:562`; the symbol is exported (`amdgpu/amdgpu-symbols.txt:60`).
- `_amdgpu_device_initialize` (`amdgpu/amdgpu_device.c:203`): with `deduplicate_device` false it skips the dedup lookup
  (`:229-231`) and does not add the device to `dev_list` (`:329-331`, guarded by `if (deduplicate_device)`), so a later
  dedup'd call from A cannot match B. It dups `fd` with `F_DUPFD_CLOEXEC` (`:282`).
- `amdgpu_device_initialize(fd, ...)` is `_amdgpu_device_initialize(..., true)` (`:347-352`).
- The "lookup failure = equal" quirk is in `fd_compare` (`amdgpu/amdgpu_device.c:49-66`): if either
  `drmGetPrimaryDeviceNameFromFd` returns NULL it returns 0, which the dedup loop reads as "same device". This is why
  verification must never compare node names - the WDB code uses drm-client-id / `kcmp` only.
- `amdgpu_device_get_fd(handle)` returns `dev->fd` (`amdgpu/amdgpu_device.c:369-371`); the hook captures the handle a
  routed call returns, and `verify_isolation` calls this (resolved via `dlsym`) to get B's fd.
- Mesa: `ac_drm_device_initialize` calls `amdgpu_device_initialize` directly for the non-virtio path
  (`src/amd/common/ac_linux_drm.c:57-58`), i.e. through RADV's PLT/GOT. The virtio path calls `amdvgpu_device_initialize`
  instead (`:46-53`), so on virtio there is no `amdgpu_device_initialize` call during `vkCreateDevice` -> `reason=no_call`.
- RADV opens its own render-node fd inside `vkCreateDevice` (`src/amd/vulkan/radv_device.c:1352`), creates the winsys
  (`:1361`, `radv_amdgpu_winsys_create` -> `ac_drm_device_initialize`, `radv_amdgpu_winsys.c:231`), then closes that fd
  (`:1365`). So B's VM is decided inside B's `vkCreateDevice`, which is exactly the window.
- `radv_amdgpu_winsys_query_info` / `radv_amdgpu_winsys_query_heap_info` at enumeration also call `ac_drm_device_initialize`
  (`radv_amdgpu_winsys.c:330`, `radv_physical_device.c:3258`), but those are query-only and happen outside B's
  `vkCreateDevice`, so they do not affect B's VM. **New vs the brief's facts:** Mesa main added a *lazy, per-physical-device*
  `radv_create_drm_device_locked` (`radv_physical_device.c:~3240-3260`) that does a dedup'd `ac_drm_device_initialize` for
  heap-info / budget queries. It still sits outside `vkCreateDevice` and is query-only, so it does not change B's VM; it does
  mean a dedup'd amdgpu_device for the *physical device* may already exist in `dev_list` before B's `vkCreateDevice` runs,
  which is exactly why B must be initialised with dedup off (it must not match that one).

## 5. How to test

- Unit tests (`tests/unit/test_got.cpp`, Linux only for the GOT cases; `ctest -R mirror_unit`, target `wdb_mirror_tests`,
  or `wdb_mirror_tests -tc='got:*'`). The test DSOs (`tests/unit/got_dso`, RELRO set explicitly per variant in
  `CMakeLists.txt`): `libgot_lazy` (`-z lazy -z norelro`), `libgot_lazyrelro` (`-z lazy -z relro`: the object has RELRO but
  its `.got.plt` stays writable), `libgot_now` (`-z now -z relro`), `libgot_fnoplt` (`-fno-plt -z relro`: GLOB_DAT in `.got`),
  `libgot_archlike` (Arch Linux's makepkg flags: `-fno-plt`, `-z now -z relro -z pack-relative-relocs`, so a GLOB_DAT in a
  read-only `.got` beside a `DT_RELR` table, the layout expected on the first RADV machine), `libgot_lazyfresh` (a copy of
  lazy that only the lazy-stub test loads, so its slots are still unbound), the fake libdrm
  `libgot_fakedrm` and two fake drivers: `libgot_fakedrv` (`amdgpu_device_initialize` through a relro JUMP_SLOT, like a
  full-RELRO RADV) and `libgot_fakedrv2` (`amdgpu_device_initialize` through a writable JUMP_SLOT and
  `amdgpu_device_initialize2` through a read-only GLOB_DAT). What the cases check:
  - the scan, per variant: one slot, its kind, `relro` (cross-checked against the page's real protection), the bound value
    equal to the provider's symbol, `lazy` false, `unversioned`, the `.plt` range inside the object; two slots; a name the
    object defines but does not import; a versioned import (`GLIBC_2.34@libc.so.6` style, the test binary's own `dlopen`);
  - an unbound lazy slot: `lazy` true and inside `.plt`, patched (the call goes to the hook), restored to the stub, and the
    next call still binds through `_dl_fixup` to the real definition;
  - patch and restore per variant: byte-identical, the page protection exactly as before after each store; two slots
    patched and restored independently; an unaligned, a zero and an unmapped slot refused with nothing written; a read-only
    anonymous page made writable for one store and read-only again;
  - layouts the linker does not produce on request, from a patched byte copy of a test DSO loaded from `/tmp`: `DT_RELASZ`
    widened over `.rela.plt` (each slot found once: the de-duplication by address), no section headers (`plt=exec_segment`,
    an unbound slot still `lazy`, bound after a call), and `PT_GNU_RELRO` cut to end just past the slot inside its page
    (the slot is writable and must not be `relro`: the end is rounded down);
  - concurrency: a thread calling through the slot while it is patched and restored 2000 times, with the caller proven to be
    running before the first store and to have made calls during the loop; two threads, only the flagged one routed; 200
    windows with another thread calling `amdgpu_device_initialize` throughout, also proven to overlap them (never routed,
    every window `calls=1`, `init2` called exactly once per window). These show the store / `mprotect` sequence never leaves
    a caller with a wrong or unmapped target. They do not prove the store is untearable: an aligned plain 8-byte store does
    not tear on x86_64 or aarch64 either. That rests on the code (`__atomic_store_n`, reviewed), not on a test;
  - the window: routing on this thread only, restore, B's fd through `amdgpu_device_get_fd`; `multi_call` (and no `b_fd`);
    `interposed` (nothing written); a two-slot window through either import;
  - failure injection, in a forked child in which a seccomp filter makes `mprotect` fail with EPERM: an install that fails
    (`reason=mprotect`, nothing stays patched; on `libgot_fakedrv2` the writable slot, already installed, is rolled back) and a
    restore that fails (`reason=restore`, the writable slot restored, the read-only one still on the hook, and calls through it
    reach the original with the caller's dedup on every thread). Where seccomp cannot be proven to deny `mprotect` (an
    emulated architecture), these report a MESSAGE and check nothing.
  Run on 2026-11-17 in Docker (Debian trixie, gcc 14, glibc 2.41): linux/arm64 natively, 30 GOT cases, all pass, the
  failure-injection cases included; linux/amd64 under QEMU emulation (x86_64 relocation types `R_X86_64_JUMP_SLOT` /
  `R_X86_64_GLOB_DAT` and the x86_64 RELRO layout exercised, the Arch-like GLOB_DAT + RELRO + `DT_RELR` layout included),
  all pass, but the failure-injection cases do not run there (seccomp is not applied under the emulator: they report a
  MESSAGE) and the concurrency cases ran on an emulated CPU. So on x86_64 the `reason=mprotect` and `reason=restore` paths
  are unexercised; running `wdb_mirror_tests -tc='got:*'` on a real x86_64 Linux host (any distribution, no GPU needed)
  would close that gap. Wrong implementations were checked to fail on arm64: restoring a fixed `PROT_READ`, not restoring
  the protection, reading `DT_VERNEED` without the load bias, computing `relro` from the unrounded end of `PT_GNU_RELRO`,
  and dropping the de-duplication by address.
- `scripts/test-isolate-lavapipe.sh`: lavapipe has no `amdgpu_device_initialize`, so this must stay
  `result=fallback reason=no_slot`, `b_exec=record_only`, all `wdb_smoke` scenarios passing. It should not change when the
  core lands (lavapipe still has no slot).
- `scripts/run_stage1.sh` step `smoke_mirror_iso` on RADV (section 7 lists what it must show). Every fallback is a FAIL,
  `no_slot` included, with its reason and detail printed.
- `bin/icd_bringup` with `WDB_TEST_ISOLATE=got WDB_TEST_SAME_DEVICE=1` and without the layer: `ICD_BRINGUP ... isolate=got
  result=ok reason=none bda_replay=ok` once isolated (`ok` means opaque != 0 and B's buffer at A's exact address;
  `ICD_BRINGUP_DIAG` prints the addresses), and it exits non-zero if isolation says ok without that.

## 5a. Reason mapping (all fall back to `record_only` with an ERROR)

| reason | set by | when |
|---|---|---|
| `no_slot` | `open()` | `scan_got` returned `!ok` (incl. unsupported architecture) or no slots |
| `no_init2` | `open()` | `amdgpu_device_initialize2` or `_initialize` not resolvable, or a libdrm other than the one the hooks were first bound to |
| `interposed` | `open()` | a slot holds neither the driver's symbol nor a `.plt` stub |
| `mprotect` | `open()` | an install `got_store` failed (earlier slots rolled back) |
| `restore` | `open()` rollback / `close()` | a restore `got_store` failed; extra ERROR; the slot stays on the (safe) hook |
| `init2_failed` | `close()` | a routed `amdgpu_device_initialize2(fd, false)` failed and the original ran |
| `no_call` | `close()` | no routed call during B's `vkCreateDevice` |
| `multi_call` | `close()` | more than one routed call: the verified handle may not be the winsys's |
| `client_id_shared` | `verify_isolation` | B's DRM file shared, or not proven distinct (B's fd not in the snapshot, no other amdgpu fd, unknown ids/kcmp) |
| `replay` | `decide_report` | B did not replay A's capture at A's exact address (or opaque == 0) |

The VA-overlap probe is supporting evidence only (`va=` in `MIRROR_ISOLATE`), never a reason.

## 6. Known risks

- **Static libdrm:** no dynamic relocation to patch -> `scan_got` returns no slots -> `reason=no_slot`. Correct fallback.
- **Older libdrm in pressure-vessel** without `amdgpu_device_initialize2`: `dlsym` returns null -> `reason=no_init2`.
- **virtio** (`ac_drm_device_initialize` with `is_virtio`): `amdgpu_device_initialize` is not called -> `reason=no_call`.
- **Lazy binding / `_dl_fixup`:** between installing the hook and the first call the real `_dl_fixup` could re-resolve a
  JUMP_SLOT and overwrite it. The single-atomic store and the post-window verification (`calls==1`, client distinct, exact
  replay) catch a lost patch; on a `-z now` / full-RELRO driver there is no lazy binding to race. The `slot.lazy` flag lets `open()`
  accept a current `.plt` stub value as legitimate rather than flagging it `interposed`.
- **A foreign interposer** already in the slot (neither the driver symbol nor a `.plt` stub): detected by `open()` ->
  `reason=interposed`.

## 7. Status (2026-11-17): implemented, unproven on RADV

Built as specified above, with these choices where the contract left room:

- The scan walks `.rela.plt` (`DT_JMPREL`) before `.rela.dyn` (`DT_RELA`), so a JUMP_SLOT comes before a GLOB_DAT in
  `GotScan::slots`, and the window installs in that order. `DT_PLTREL` other than `DT_RELA`, or an unexpected `DT_SYMENT` /
  `DT_RELAENT`, makes the object uninspectable (`ok=false`).
- `relro` is the part of `PT_GNU_RELRO` the loader really made read-only: both ends rounded down to a page, as glibc's
  `_dl_protect_relro` does. `got_store` never trusts it: it reads the protection from `/proc/self/maps` itself and adds
  `PROT_WRITE` only when that is missing.
- `got_store` also refuses a zero or unaligned address and a slot whose page is not mapped, before writing anything. The
  kernel gives no consistent snapshot of `/proc/self/maps` across `read()` calls, so in a busy process a line can be
  skipped: a slot not found is looked up again twice before `got_store` gives up with "slot VMA not found in
  /proc/self/maps". That failure is still reported as `reason=mprotect` (install) or `reason=restore`; the detail says
  which.
- On success `GotScan::detail` names the `.plt` source (`plt=shdr`, `plt=none (shdr)`, `plt=exec_segment (no section
  headers)`, `plt=unknown`); with no slot it says which names were looked for in which file. The window logs a
  `MIRROR_ISOLATE_SCAN` line (`MIRROR_LOG_FORMAT.md`) and a WARN when a store succeeded but the page protection could not be
  put back.
- A version that is neither unversioned nor found in `DT_VERNEED` is reported as `unknown`.

What the one-card RADV run must show (`run_stage1.sh`, step `smoke_mirror_iso`, and the summary's "VM isolation" block):

- On the first RADV machine (Arch Linux, Mesa 26.2.4-arch1.1): `MIRROR_ISOLATE_SCAN path=/usr/lib/libvulkan_radeon.so
  slots=1 relocs=amdgpu_device_initialize:GLOB_DAT:relro ... symver=unversioned`. Arch's makepkg builds with `-fno-plt`
  and `-z relro -z now`, so the import is most likely a GLOB_DAT in a read-only `.got` (this follows from Arch's build
  defaults; the real binary has not been inspected). A distribution built with a PLT gives
  `amdgpu_device_initialize:JUMP_SLOT:relro` instead (with `-z now`), or `JUMP_SLOT` without `:relro` (lazy binding). Each of
  these is a correct result; only `slots=0` (`reason=no_slot`) is wrong on RADV.
- In every layer log of the `iso`, `iso-fullcopy`, `iso-uffd_sync` (and, with a display, `iso-win`) runs:
  `MIRROR_ISOLATE mode=got result=ok reason=none calls=1 init2_fail=0 restored=1 client=unique`, `MIRROR_TOPOLOGY
  topology=SameIso`, and a final `MIRROR_STATS` with `b_exec=full` and `verify_mismatch=0` (the step's isolation
  verdict); over each run `b_submits`, `VERIFY_OK`, `shadow_allocs` and `diff_bytes` above 0 (its activity verdict), and
  every `wdb_smoke` scenario passing, `bda` included. The two verdicts are printed separately (`iso <run>: isolation=ok
  activity=FAIL(verify_ok=0 ...)`, also in `smoke-<run>/iso-verdict.txt` and the summary's VM isolation block): the
  activity expectation is the original kit's and has not been seen on RADV (the first run's B-executing `smoke-mirror-full`,
  without isolation, had `verify_ok=0` and `shadow_allocs=0` in every log), so `isolation=ok` with an activity FAIL means
  isolation worked and the shadow path did not engage, not that isolation failed.
- `icd_bringup-iso/out.txt`: `ICD_BRINGUP ... isolate=got result=ok reason=none bda_replay=ok`, exit 0.

What is unproven until then (nothing here ran against RADV or a real libdrm_amdgpu):

- that the slot is where the scan looks in the real `libvulkan_radeon.so`, and that the store and restore work on its page;
- that exactly one routed call happens inside B's `vkCreateDevice`. If Mesa's lazy `radv_create_drm_device_locked` (section 4)
  runs for the first time inside B's `vkCreateDevice` the window sees two calls and reports `multi_call`; that would need a
  narrower window, not a weaker check;
- that `amdgpu_device_initialize2(fd, false)` really gives B a distinct DRM file (`client=unique` by drm-client-id) and that B
  then replays A's capture address at A's exact address (`bda_replay=ok`, `topology=SameIso`);
- the shadow path and B-side BDA replay under real execution, which this test exists to reach; in particular that
  `WDB_TEST_MEM=no_shared` makes the shadow rung engage and `WDB_VERIFY` sample (`verify_ok>0`, `shadow_allocs>0`);
- the failure-injection paths (`reason=mprotect`, `reason=restore`) on x86_64 (run only on arm64, see section 5);
- a game: Darktide in M3 (`MIRROR_RUNBOOK.md`) and through AFR on one card, inside pressure-vessel, where the libdrm in use
  is the one the runtime provides.

Kit corrections made with the core (they would have misjudged a successful run): the activity counts are judged over the
run, not per layer log (wdb_smoke's parent process creates a device and submits nothing; some scenarios allocate no host
memory), and the isolation and activity verdicts are reported apart; the iso `icd_bringup` runs with `WDB_DISABLE=1` and
without the layer environment that the iso runs exported (on the first RADV run
`WDB_ENABLE=1` loaded the layer into `icd_bringup`, `VK_EXT_pci_bus_info` was then not visible, and it printed
`ICD_BRINGUP FAIL WDB_GPU_A matches no physical device`; its layer log also landed in `smoke-iso/`).
