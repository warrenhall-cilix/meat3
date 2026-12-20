# What the layer costs the CPU to record a frame

Angle: `record-cost`. Date: 2026-11-17. Lane `cmd-bench`.

A game that is limited by the CPU cannot gain from a second GPU, and the layer records every command twice (once for A, once
for B). This note measures what the layer's own work costs per command and per frame, where that cost goes, and what the
memory mirroring costs per frame. It does **not** measure the drivers: the cost of the driver recording the same command on
device B is on top of every figure here, and it is the part the layer cannot reduce.

## 1. Summary

- On this Mac (Apple M3 Ultra) the layer adds **about 5 to 7 ns to a simple command** (draw, push constants, bind pipeline,
  viewport), **about 30 ns to a descriptor-set bind or a barrier** and **about 60 ns to a `vkCmdBeginRendering`**. In a Linux
  arm64 container (same chip, virtualised, shared with other jobs) the figures are 1.5 to 2 times higher and noisier.
- Per synthetic frame (single recording thread, B live): **0.12 / 0.58 / 1.74 ms on the Mac and 0.18 / 0.88 / 2.28 ms in the
  container for 2,000 / 10,000 / 30,000 draws**, against 0.02 / 0.08 / 0.26 ms for the bare pass-through. Added work at
  10,000 draws is about 0.5 to 0.8 ms (3 to 5 percent of a 16.7 ms frame); at 30,000 draws about 1.5 to 2.0 ms (9 to 12 percent).
- The layer's recording cost is **not** halved when B is out of use or degraded: A's arguments are rebuilt from wrapper handles
  too, so only B's half goes away. As added cost over pass-through at 10,000 draws, absent is 0.333 against 0.494 ms on the
  Mac (about 67 percent) and 0.389 against 0.772 ms in the container (about 50 percent); as total frame time it is 0.42 of
  0.58 ms on the Mac. "Absent" means command buffers recorded while B is out of use or degraded; with no B device at all the
  layer falls back to pass-through (`MIRROR_FALLBACK action=pass_through`) and this path is not run.
- Three things account for most of it (section 5): thread-local access through the dynamic TLS model, the per-command fixed
  setup that runs even for commands with no handle arguments, and the arena allocator and deep copy for array and struct
  arguments. A fourth, outside this benchmark's stubs, matters when several threads record at once: the real `cb_state()`
  does a shared atomic add on every lookup (section 5.4).
- These are lower bounds on the layer's cost: the benchmark leaves out the hand-written paths (section 2.3).
- Memory mirroring: the real RX 9070 XT run's figures are whole-run totals over 3 to 48 passes (section 6.1). Per pass the uffd
  shadow costs about 2.6 us scan and 3.4 us diff in the default scenario (48 passes, 336 KB diffed in all), and up to about
  0.04 ms in the scenarios with fewer passes; the full-copy fallback is about 54 us per pass in the default scenario and
  about 7 ms per pass in `dirty_init`. `uffd_probe` could not run its tracking scenarios in the Linux
  container (its kernel has no `userfaultfd`); section 6.

The target machine is x86_64; every absolute figure here will differ there. The shapes (which commands cost most, how much of
the cost is fixed per command) are the transferable part. The TLS finding in particular is expected to be worse on x86_64,
where a dynamic-model access is a call to `__tls_get_addr` (not measured, see section 7).

## 2. What was measured and how

### 2.1 The benchmark

`wdb/tests/bench/record_cost.cpp` (with `frame_mix.h` and `main.cpp`), built by CMake only with `-DWDB_BUILD_BENCH=ON`
(target `wdb_record_bench`; not part of the default build or `ctest`). It calls the generated `mirror_vkCmd*` entry points
against the unit tests' fake device pair (`tests/unit/mirror_stubs.cpp`: dispatch tables of one-store functions, no driver)
and compares four modes:

| mode | what runs |
|---|---|
| pass | the fake A table called directly: the floor (call, one store) |
| mirror | `mirror_vkCmd*` with B live: unwrap, rebuild arguments in the arena, gate, record on A and B |
| absent | `mirror_vkCmd*`, the command buffer has no B (`CbState::b_active` false): the B gate drops every command |
| degraded | `mirror_vkCmd*`, `g_b_degraded` set and B out of use after the command buffer began (first command flips `b_active`) |

Per command: 1,000 identical commands per timed batch, 300 batches per command and mode after 20 warm-up batches; the figure is
the p50 (p99 where stated) of the per-command mean of a batch. Per frame: the synthetic frame below, 300 / 60 / 40 frames timed
per mode at 2,000 / 10,000 / 30,000 draws after 10 warm-up frames; p50, p90, p99 across frames. The building-block section
times each piece the generated code is made of (4 million iterations, single thread) and the arena section reports the bytes
each command rebuilds. The measured code lives in a shared library (`libwdb_bench_rt`) so it is compiled and linked as the
layer is (position independent, `thread_local` through the dynamic TLS model), not as an executable whose linker relaxes
thread-local access.

### 2.2 The synthetic frame

All of it is one table, `tests/bench/frame_mix.h` (`kMix`, plus `kDrawsPerScope`, `kMinScopes`, `kMaxScopes` and the argument
shapes). Replace the numbers when a recon log of the real game shows its mix. Today's numbers are **assumptions** from
`vkd3d-frame-structure.md` (all rendering through `vkCmdBeginRendering`, descriptor sets plus push constants for root signature
data, a barrier per resource state change) and from the general shape of vkd3d-proton output; none was measured on the target game.

| command | rate | argument shape |
|---|---|---|
| vkCmdDrawIndexed / vkCmdDraw | 75 percent / 25 percent of the draws | |
| vkCmdPushConstants | 1.00 per draw | 32 bytes |
| vkCmdBindDescriptorSets | 0.60 per draw | 3 sets, no dynamic offsets |
| vkCmdBindPipeline | 0.25 per draw | |
| vkCmdBindVertexBuffers / BindIndexBuffer | 0.25 / 0.30 per draw | 2 buffers / 1 |
| vkCmdPipelineBarrier2 | 0.03 per draw (300 at 10,000) | 2 image barriers and 1 memory barrier |
| vkCmdCopyBuffer / CopyImage / ClearColorImage / Dispatch | 0.01 / 0.002 / 0.003 / 0.02 per draw | 1 region each |
| BeginRendering, EndRendering, SetViewport, SetScissor | 1 each per render scope | 4 colour attachments and a depth attachment |
| render scopes | draws / 250, between 12 and 80 | 12 / 40 / 80 at 2,000 / 10,000 / 30,000 |

That gives 6,978 / 34,810 / 104,270 commands per frame (the frame tables in section 4 were timed with an earlier
scheduler that emitted 6,976 / 34,808 / 104,268; the mix is the same to within two commands, and `build_frame()` now emits
exactly what `frame_counts()` gives for every row of the table, aborting if it does not). Handles rotate through pools (64 pipelines, 256 descriptor sets, 128
buffers, 128 images, 64 views) so consecutive commands do not hit one cache line.

### 2.3 What it leaves out

- `cb_state()` is the test stub (one compare). The real one is a thread-local-cached hash map (section 5.4).
- All hand-written recording code: `vkBeginCommandBuffer` / `vkEndCommandBuffer`, `vkCmdExecuteCommands`, push descriptors,
  descriptor updates (`vkUpdateDescriptorSets` and templates, which under vkd3d-proton arrive from many threads), the
  storage-descriptor tracking hooks, and everything in `vkQueueSubmit` (the dirty pass, B's submit, the AFR routing).
- The drivers. Device B's driver records every command again; its cost per command is of the same order as A's and is the
  larger part of a second device's CPU cost.
- Cache and branch-predictor pressure from a real game's other work. The synthetic frame is a hot loop over one pool.
- Anything multi-threaded except the one `CbMap` measurement.

### 2.4 Where it ran

| | Mac | Linux arm64 container |
|---|---|---|
| machine | Apple M3 Ultra, 28 hardware threads, macOS 26 (Darwin 25.2), AppleClang, `-O3 -DNDEBUG` | the same chip through Docker's VM (`7.0.12-linuxkit`), 16 hardware threads, `debian:bookworm`, GCC 12, `-O3 -DNDEBUG` |
| load | shared with other agents' builds all night; figures can drift by 10 to 30 percent between runs | same, plus virtualisation: p99 is noisy |

Two container runs were made: the 10,000-draw mirror p50 was 0.685 ms in the first and 0.879 ms in the second (the table
shows the second); use ranges, not digits. The Mac runs agreed to within a few percent. An `amd64` container (QEMU
emulation) was built and run with `--quick` only to prove the benchmark builds and runs on x86_64 Linux; its timings (about
10 times slower) are emulation and are not used.

## 3. Per command

Nanoseconds per command, p50. Instructions are callgrind counts per command in the arm64 container (the difference of two run
lengths, so start-up cancels; they include about 38 instructions of the benchmark's own dispatch loop, which is why `pass`
reads 40 and not 15).

| command | Mac pass | Mac mirror | Mac absent | Linux pass | Linux mirror | Linux mirror p99 | Linux absent | instr pass | instr mirror | instr absent |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| vkCmdDraw | 1.4 | 6.6 | 5.4 | 1.7 | 11.2 | 69 | 8.1 | 42 | 216 | 167 |
| vkCmdDrawIndexed | 2.1 | 7.2 | 5.8 | 1.8 | 11.2 | 50 | 8.0 | 43 | 217 | 168 |
| vkCmdBindDescriptorSets | 2.0 | 31.9 | 17.8 | 2.0 | 28.9 | 84 | 18.0 | 62 | 549 | 370 |
| vkCmdPushConstants | 1.4 | 7.5 | 6.1 | 1.8 | 12.8 | 56 | 9.4 | 46 | 257 | 194 |
| vkCmdBindPipeline | 2.0 | 7.8 | 6.5 | 1.8 | 12.5 | 53 | 9.2 | 42 | 247 | 186 |
| vkCmdBindVertexBuffers | 1.5 | 22.9 | 10.7 | 2.0 | 22.9 | 42 | 13.7 | 44 | 435 | 279 |
| vkCmdBindIndexBuffer | 1.4 | 7.4 | 6.0 | 1.7 | 12.6 | 56 | 9.4 | 43 | 249 | 188 |
| vkCmdSetViewport | 1.7 | 6.5 | 5.2 | 1.8 | 11.1 | 29 | 7.8 | 42 | 210 | 162 |
| vkCmdSetScissor | 1.4 | 6.5 | 5.4 | 1.8 | 11.1 | 31 | 7.7 | 42 | 210 | 162 |
| vkCmdBeginRendering | 2.0 | 61.7 | 32.2 | 1.7 | 53.6 | 113 | 30.5 | 40 | 1108 | 656 |
| vkCmdEndRendering | 1.4 | 6.6 | 6.1 | 1.8 | 9.8 | 39 | 8.0 | 38 | 186 | 146 |
| vkCmdPipelineBarrier2 | 1.8 | 31.7 | 15.3 | 1.8 | 44.8 | 146 | 19.4 | 42 | 674 | 397 |
| vkCmdCopyBuffer | 1.6 | 11.1 | 7.7 | 2.1 | 15.7 | 64 | 11.0 | 47 | 358 | 241 |
| vkCmdCopyImage | 1.6 | 9.3 | 7.5 | 1.7 | 13.3 | 46 | 9.8 | 49 | 282 | 211 |
| vkCmdClearColorImage | 1.6 | 7.5 | 6.0 | 2.0 | 12.9 | 55 | 10.1 | 47 | 254 | 194 |
| vkCmdDispatch | 1.5 | 6.6 | 5.2 | 1.7 | 11.2 | 30 | 8.0 | 41 | 212 | 164 |

Reading it:

- A simple command costs about 5 ns more through the layer on the Mac (9 to 11 ns more in the container) and about 170 more
  instructions. A descriptor-set bind or barrier is 4 to 5 times that, and `vkCmdBeginRendering` 10 times.
- With B absent the cost drops only to about 75 percent for simple commands (`absent` 167 against `mirror` 216 instructions
  for `vkCmdDraw`) and to about 60 to 67 percent for commands with array or struct arguments. The fixed per-command setup and
  A's own unwrap stay.
- `degraded` equals `absent` within noise (a second `b_active` check is the only difference once the first command has flipped it).

## 4. Per frame

Milliseconds per frame, recording only, one thread.

| draws | commands | mode | Mac p50 | Mac p99 | Linux p50 | Linux p90 | Linux p99 | Linux ns/cmd |
|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 2000 | 6976 | pass | 0.017 | 0.021 | 0.019 | 0.032 | 0.072 | 2.8 |
| 2000 | 6976 | mirror | 0.117 | 0.138 | 0.182 | 0.225 | 0.354 | 26.2 |
| 2000 | 6976 | absent | 0.083 | 0.095 | 0.132 | 0.175 | 0.238 | 18.9 |
| 2000 | 6976 | degraded | 0.083 | 0.090 | 0.131 | 0.188 | 0.302 | 18.8 |
| 10000 | 34808 | pass | 0.084 | 0.095 | 0.107 | 0.154 | 0.181 | 3.1 |
| 10000 | 34808 | mirror | 0.576 | 0.651 | 0.879 | 1.064 | 1.155 | 25.3 |
| 10000 | 34808 | absent | 0.415 | 0.474 | 0.496 | 0.555 | 1.653 | 14.2 |
| 10000 | 34808 | degraded | 0.408 | 0.465 | 0.524 | 0.734 | 1.332 | 15.1 |
| 30000 | 104268 | pass | 0.257 | 0.272 | 0.290 | 0.427 | 0.576 | 2.8 |
| 30000 | 104268 | mirror | 1.742 | 1.808 | 2.275 | 2.450 | 2.987 | 21.8 |
| 30000 | 104268 | absent | 1.266 | 1.317 | 1.576 | 1.740 | 2.202 | 15.1 |
| 30000 | 104268 | degraded | 1.275 | 1.325 | 1.587 | 1.937 | 3.534 | 15.2 |

- The `mirror` row minus the `pass` row is the layer's added recording time on this thread: Mac 0.10 / 0.49 / 1.49 ms,
  container 0.16 / 0.77 / 1.99 ms at 2,000 / 10,000 / 30,000 draws.
- Cost is linear in commands: 16 to 17 ns per command on the Mac, 22 to 26 ns in the container, whatever the frame size. There is
  no knee up to 104,000 commands per frame.
- p99 on the Mac is within 20 percent of p50. In the container p99 is up to 2 times p50 (the VM is shared).
- The layer's work is per recording thread and parallelises across the game's threads (except through shared state, section 5.4).
  vkd3d-proton records on the game's threads, so these milliseconds spread over them; they add to the frame only for whichever
  thread is the critical path.

## 5. The three most expensive things, with evidence

Evidence: `perf record` of the 10,000-draw mirror frame in the container (software clock, `-g`), callgrind line-level counts for
`vkCmdDraw`, `vkCmdPushConstants`, `vkCmdBindDescriptorSets`, `vkCmdBeginRendering`, `vkCmdPipelineBarrier2` and
`vkCmdBindVertexBuffers` (120,000 calls each, divided to per-call figures below), and the building-block timings:

| piece | Mac ns | Linux arm64 ns |
|---|---:|---:|
| empty loop body | 0.29 | 0.29 |
| fake driver call (noinline, one store) | 1.16 | 2.17 |
| ArenaScope ctor+dtor | 2.83 | 4.09 |
| ArenaScope + one 64-byte arena alloc | 7.86 | 5.06 |
| UnwrapCtx construct | 1.75 | 1.77 |
| unwrap_h, one handle | 0.59 | 0.87 |
| b_gate (B live) | 0.43 | 0.45 |
| BSanctioned ctor+dtor | 2.31 | 2.93 |
| dtab(md, 1) | 0.32 | 0.29 |
| count_drop (atomic add) | 2.00 | 2.19 |
| CbMap::find, cache hit (1 thread) | 2.15 | 3.16 |
| CbMap::find, cache hit (2 threads at once) | 21.20 | 23.38 |
| CbMap::find, cache hit (4 threads at once) | 134.35 | 94.96 |
| CbMap::find, cache hit (8 threads at once) | 441.10 | 356.85 |

The `ArenaScope + one 64-byte alloc` line is partly optimised away in the microbenchmark: read it as a floor, and use the
callgrind figures for `Arena::alloc` below.

`perf` of the 10,000-draw frame (percent of samples; `issue<true>` is the benchmark's own switch and argument building, ignore
it): `_dl_tlsdesc_return` 12.3, `mirror_vkCmdBindDescriptorSets` 13.1, `mirror_vkCmdPushConstants` 8.3,
`mirror_vkCmdDrawIndexed` 6.7, `b_gate` 6.3, `cb_state` (the stub) 5.1, `Arena::alloc` 4.8. Raw output:
`perf.log` in the lane's scratch directory; see section 8.

### 5.1 Every command: the fixed setup (about 170 instructions, 5 to 11 ns)

For `vkCmdDraw`, callgrind per call: the generated body about 47 instructions, inlined `runtime.h` code (`ArenaScope`,
`BSanctioned`, `dtab`) about 58, `b_gate` 22 (a real call under GCC; clang inlines it), the TLS descriptor stub
`_dl_tlsdesc_return` about 18 (two to three calls per command), `cb_state` stub 9, the two fake calls 28. `UnwrapCtx` does not
appear: both compilers drop it for a command with no handle arguments (checked in the Mac disassembly of `mirror_vkCmdDraw`),
so it is not a cost for `vkCmdDraw`, `vkCmdDispatch`, `vkCmdEndRendering`, `vkCmdSetViewport` and `vkCmdSetScissor`.
Three costs inside what remains:

1. **`thread_local` through the dynamic TLS model, twice per command.** `thread_arena()` (a function-local
   `static thread_local Arena`, with its init guard) and `t_b_sanctioned` (`BSanctioned`'s `++` and `--`, B's half only) are each
   a TLS-descriptor call in a shared library: `_dl_tlsdesc_return` is 12 percent of the arm64 profile, and `ArenaScope` (2.8 to
   4.1 ns) plus `BSanctioned` (2.3 to 2.9 ns) measured in isolation add up to about a simple command's whole added cost
   (5 ns), though part of those figures is the mark / rewind and the increments rather than the lookup. Cheap fix: one TLS
   lookup per command (a single thread-local struct holding the arena and the sanctioned counter, fetched once and passed down),
   or no TLS for the arena at all, because a command buffer is externally synchronised and the arena could hang off `CbState`.
   Alternative: the initial-exec TLS model for these two variables (small static TLS, but it limits `dlopen` of the layer in a
   process that has used up the static TLS surplus: check on the Steam runtime before adopting).
2. **`ArenaScope` is opened in every generated command, including the ones that allocate nothing.** The arena table below shows
   zero bytes for 12 of the 16 commands in the frame (all but bind descriptor sets, bind vertex buffers, begin rendering and
   barrier), yet each pays the TLS lookup, the init guard and the mark / rewind stores. Cheap fix: in the generator, open the
   scope only in commands whose arguments need arena space.
3. **`b_gate` is not inlined under GCC** (22 instructions, most of them the early-out tests) and `cb_state()` is an out-of-line
   call. `b_gate` is already declared `inline` (`runtime.h`) but GCC declines to inline it. Cheap fix: `always_inline`, or an inline `b_active` pre-test in the generated code before the call.

### 5.2 Commands with array or struct arguments

The extra cost is the deep copy and unwrap, once for A and once for B (arena bytes per device: `vkCmdBeginRendering` 448,
`vkCmdPipelineBarrier2` 256, `vkCmdBindDescriptorSets` 32, `vkCmdBindVertexBuffers` 16):

| command | arena bytes for A | for B |
|---|---:|---:|
| vkCmdBindDescriptorSets | 32 | 32 |
| vkCmdBindVertexBuffers | 16 | 16 |
| vkCmdBeginRendering | 448 | 448 |
| vkCmdPipelineBarrier2 | 256 | 256 |

| command | ns (Mac, mirror) | top three costs | cheap fix |
|---|---:|---|---|
| `vkCmdBeginRendering` | 62 | 1. `fix_VkRenderingInfo` and `fixo_` copy-and-unwrap of the struct and its 5 attachment structs, twice: about 245 instructions per call attributed to `runtime.h` lines and 134 to `mirror_unwrap.h` lines. 2. `gpu_write_check(VkRenderingInfo*)` on A: about 87 instructions per call (flag test on each view and resolve view). 3. The TLS stubs (72 instructions per call, 8 calls) and `walk_pnext` (22). | fuse the A-side `gpu_write_check` into the fix pass that already visits each attachment; skip `walk_pnext` when `pNext` is null (check inline). |
| `vkCmdPipelineBarrier2` | 32 | 1. `fix_VkDependencyInfo` copying and unwrapping three arrays: about 120 instructions per call attributed to `runtime.h` lines, 77 to `mirror_unwrap.h` and 43 to `mirror_unwrap.cpp`. 2. TLS stubs (54 per call). 3. `Arena::alloc` calls for the three arrays. | allocate the three arrays with one arena request; skip an array whose count is zero without a call. |
| `vkCmdBindDescriptorSets` | 32 | 1. `Arena::alloc`: about 82 instructions per command (two calls to a non-inlined allocator, about 41 each). 2. Unwrapping 3 handles per device (`unwrap_harr`). 3. `bound_sets_check` and TLS stubs. | an inlined bump-pointer fast path in `Arena::alloc` (the current function checks size limits, rounds, walks the block chain and updates `live_` and the high-water mark on every call: 40 to 90 instructions per call by the callgrind counts); a small on-stack array for up to 8 handles (no arena at all). |
| `vkCmdBindVertexBuffers` | 23 | 1. `Arena::alloc` about 176 instructions per command in the allocator itself (two calls, about 88 each). 2. `unwrap_harr` 3. TLS stubs. | same as above. |
| everything else | 6 to 11 | the fixed setup of 5.1 | |

### 5.3 Why `pass` is not the right baseline for the application

The application's own `vkCmd*` calls hit wrappers, not real handles, so even A's recording has to be rebuilt by the layer. The
`absent` figures are the floor for command buffers recorded while B is out of use or degraded (not for a layer with no B at
all, which falls back to pass-through): about 67 percent of `mirror`'s added cost on the Mac and about 50 percent in the container.

### 5.4 Outside the stubs: `cb_state()` takes a shared atomic add on every lookup

The generated code calls `cb_state()` once per command. The real one is `CbMap::find` (`cbmap.h`): a thread-local two-entry
cache, an acquire load of the epoch, and then **`hits_.fetch_add(1, relaxed)`** on a counter shared by every thread. The
benchmark stubs it with one compare, so none of that is in the per-command figures above. Measured separately (building-block
table): 2.2 to 3.2 ns for one thread (itself about half of a simple command's whole added cost), and **21 to 23 ns per call with
2 threads recording, 95 to 134 with 4, 357 to 441 with 8**, because every recording thread writes the same cache line.
`cache_hits()` and `cache_misses()` are read only by `tests/unit/test_cbmap.cpp`. Cheap fix: keep the miss counter (rare) and
drop the hit counter from the hot path, or make it a per-thread counter folded on miss. It is a header-only change in
`cbmap.h`; the lane that owns `state.h` / `runtime.h` should take it. Not implemented here, as instructed. (Done on
2026-11-18 with the drop counters below and `b_gate`: section 10.)

The B-absent / degraded path has the same pattern: `b_gate` calls `count_drop()`, a relaxed `fetch_add` on
`g_drops[cmd_id][reason]`, for every dropped command, so all threads recording one command type write one cache line.
Measured with the same harness (every thread calls `count_drop` on `vkCmdDraw`; Mac, two runs, noisy because the machine is
shared): 2.0 ns for one thread, 6 to 7 ns at 2 threads, 62 to 73 at 4, 300 to 350 at 8. The single-thread "absent is about
two thirds of mirror" figure therefore does not hold with several recording threads. Cheap fix for the lane that owns
`runtime.h`: per-thread drop counters folded at `vkEndCommandBuffer` or at the stats tick.

## 6. Memory mirroring per frame

### 6.1 Real machine (RX 9070 XT, one card as A and the iGPU as B; `stage1-.../summary.txt`, `mem_shadow` host run, kernel 7.2.9-1-MANJARO)

Whole-run totals per test run, microseconds, from each run's `MIRROR_MEM_TOTAL` line (`mem_shadow.cpp` reads them from there;
`MIRROR_LOG_FORMAT.md` defines that line as whole-run totals). They are **not** per frame: divide by the pass count. `scan`
finds the dirty pages, `diff` compares and copies them. The write-back tests run with B recording only
(`b_exec=record_only`), so this is the A-side cost of the shadow; the pressure-vessel rows differ by a few microseconds from
the host rows (not repeated).

| scenario | passes | diff bytes | uffd_async scan / diff total | uffd_sync scan / diff total | fullcopy scan / diff total |
|---|---:|---:|---:|---:|---:|
| default (3 allocations) | 48 | 335,848 | 125 / 163 | 58 / 159 | 4 / 2,596 |
| gpu_half | 6 | 2,144 | 13 / 216 | 12 / 217 | 0 / 307 |
| dirty_init | 5 | 17 | 100 / 57 | 17 / 57 | 0 / 35,847 |
| gpu_first | 5 | 2,112 | 16 / 52 | 8 / 56 | 0 / 528 |
| never_mapped (68 allocations) | 3 | 17,394 | 16 / 150 | 19 / 144 | 0 / 259 |

Per pass (total divided by passes), microseconds:

| scenario | uffd_async scan / diff | uffd_sync scan / diff | fullcopy scan / diff |
|---|---:|---:|---:|
| default | 2.6 / 3.4 | 1.2 / 3.3 | 0.1 / 54 |
| gpu_half | 2.2 / 36 | 2.0 / 36 | 0 / 51 |
| dirty_init | 20 / 11 | 3.4 / 11 | 0 / 7,169 |
| gpu_first | 3.2 / 10 | 1.6 / 11 | 0 / 106 |
| never_mapped | 5.3 / 50 | 6.3 / 48 | 0 / 86 |

The pass counts are small (3 to 48), these are short test runs and not a game, and the first passes carry set-up cost, so read
the per-pass figures as orders of magnitude only.

`init_zero_us_max` was 17 to 21 ms for `dirty_init` under every backend (a one-off at allocation, not per frame). The same run's
HUD figures for the present path: `present_cpu_p50_us=6.8` (p99 13.0) and `present_submit_p50_us=5.9` for vkcube under the mirror
layer, 7.3 (p99 21.7) in pressure-vessel.

Reading: with tracking, the per-pass cost of a small dirty set is a few to a few tens of microseconds in these runs; the
full-copy fallback scales with what it copies (about 50 to 110 us per pass here, 7 ms per pass for `dirty_init`, whose 35.8 ms
total over 5 passes includes copying the whole region). These tests dirty up to 335 KB; a game that rewrites tens of MB of upload memory per frame is not covered by them,
which is what `uffd_probe`'s throughput scenarios are for.

### 6.2 `uffd_probe` in the Linux container

Run: `uffd_probe --out DIR --total-timeout 1500` in a privileged `debian:bookworm` arm64 container (kernel `7.0.12-linuxkit`).
**Result: no tracking scenario could run.** `userfaultfd` returns `ENOSYS` in that kernel (both `usermode` and `full`
flavours; `/dev/userfaultfd` does not exist), and soft-dirty is not available (`CONFIG_MEM_SOFT_DIRTY` appears disabled: the
correctness test fails). The probe's verdict is `RECOMMENDED_PATH=none`, and the per-frame overhead figures
(`tp.<tracker>.<scenario>.overhead_ms`) are not produced. This is a property of Docker Desktop's VM kernel, not of the
probe. What the run does give is the **baseline: the cost for the application of dirtying the pages itself with no tracking at
all**, which every tracker's overhead is added to (arm64 VM, 20 frames per scenario):

| scenario | pages per frame | frame ms (write only) | ns per page p50 / p99 |
|---|---:|---:|---:|
| 1 MiB sequential | 256 | 0.047 | 166 / 334 |
| 1 MiB random | 256 | 0.175 | 625 / 1,000 |
| 8 MiB sequential | 2,048 | 0.372 | 84 / 417 |
| 8 MiB random | 2,048 | 1.262 | 542 / 875 |
| 32 MiB sequential | 8,192 | 1.025 | 83 / 334 |
| 32 MiB random | 8,192 | 4.909 | 542 / 875 |
| 128 MiB sequential | 32,768 | 3.551 | 83 / 208 |
| 128 MiB random | 32,768 | 17.467 | 500 / 833 |
| 32 MiB as 64 KiB / 256 KiB / 1 MiB / 4 MiB memcpy | 8,192 | 1.273 / 0.879 / 0.898 / 0.892 | 143 / 100 / 105 / 104 |

The probe's own acceptance rule is an overhead of at most 1.0 ms per frame at 32 MiB dirty (`--max-overhead-ms`). The
real-machine figures for the uffd backends in 6.1 are far below it for small dirty sets; the 32 MiB case needs the probe run
on a host kernel with `userfaultfd` (any ordinary Linux host: `scripts/run_stage0.sh` runs it). **Open gap: the per-frame
overhead of tracking at 32 MiB and 128 MiB dirty is not measured anywhere yet.**

## 7. What could not be measured, and what to do next

1. **x86_64 numbers.** Everything here is arm64. The only x86_64 run was emulated and used for a build check. On x86_64 the
   same code takes a call to `__tls_get_addr` per dynamic-TLS access and a locked instruction for each atomic add: both
   probably larger than shown. Run the benchmark natively on the target machine (section 9). Done on 2026-11-18: section 12 (the TLS expectation did not come true).
2. **B's driver cost and the real hand-written paths.** Measure end to end on the RX 9070 XT with the existing smoke / vkcube
   runs at low resolution (CPU-bound): frame time with the layer off, `WDB_MODE` mirror `record_only` and `full`, and AFR.
3. **A real game's mix.** Replace `kMix` from a recon log of the game. Until then 2,000 to 30,000 draws is a range, not a prediction.
4. **Multi-thread recording** beyond the one `CbMap` test: a threaded version of the frame (N threads, one command buffer each)
   would show the shared-state costs of every hook; `thread_arena()` and `BSanctioned` are per thread and should scale.
5. **`uffd_probe` tracking scenarios** on a host kernel with `userfaultfd`.

## 8. Re-running

Native (Mac or Linux), from `wdb/`:

```
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_BENCH=ON
cmake --build build-bench --target wdb_record_bench
build-bench/wdb_record_bench --csv bench.csv > bench.md        # about 6 seconds; --quick for a smoke run
```

Options: `--only cmd,frame,micro,arena,threads`, `--draws 2000,10000,30000`, `--modes pass,mirror,absent,degraded,xfer`,
`--threads 1,2,4,8`, `--thread-draws N`, `--cmd NAME` (an
exact command name, or a substring), `--reps`, `--batch`, `--frames`, `--micro-iters`, `--csv FILE` (one line per figure; the
micro names are quoted). Use a Release build: the program prints a warning when `NDEBUG` is not defined.

Linux container (arm64 natively, x86_64 under emulation): build in `debian:bookworm` with `build-essential cmake ninja-build`
and run the same commands. For callgrind: `valgrind --tool=callgrind build/wdb_record_bench --only cmd --cmd vkCmdDraw --modes
mirror --reps 100 --batch 1000` (build `RelWithDebInfo`, install `valgrind`); `perf record` works in a privileged container
with `linux-perf` (software clock only). The scratch scripts used tonight were `docker_bench.sh`, `docker_perf.sh`, `docker_ir.sh`
in `scratchpad/overnight/cmd-bench/`; they are not part of the tree.

The benchmark depends only on the generated `mirror_vkCmd*` entry points, the inline helpers of `runtime.h`, and the test stubs'
globals (`test::g_md`, `g_tab`, `g_cb`, `g_b_out_of_use` in `tests/unit/mirror_stubs.cpp`). **After other lanes change the
recording path:** if a command is renamed or its signature changes, the compile fails in `issue()` (one `case` per command, in
`record_cost.cpp`); if `mirror_stubs.cpp` or the generated library starts needing another hand-written source, the link fails
and the fix is to add that source to the `wdb_bench_rt` list in `wdb/CMakeLists.txt` (the list of the unit tests'
`wdb_unit_tests` target is the reference). `wdb_mirror_gen` is linked whole-archive, so new generated files need no edit. To
compare before and after a change, run both builds on the same machine at the same time of day and compare the `mirror` and
`absent` rows and the instruction counts (instructions do not drift with load).

## 9. Files

- `wdb/tests/bench/record_cost.cpp`, `frame_mix.h`, `main.cpp`: the benchmark (`wdb/CMakeLists.txt`: option `WDB_BUILD_BENCH`).
- Raw outputs of tonight's runs: `/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/overnight/cmd-bench/` (`mac.md`, `arm64.md`, `*.csv`, `perf.log`, `ir.csv`, `uffd/`).

## 10. 2026-11-18: ruling 30, before and after (lane D, wave 2)

What changed in the layer (commits "AFR 2b record-cost: ..." on the lane branch):

1. **Drop counters per thread.** `count_drop` counts into the recording thread's own table (`src/layer/mirror/split_counters.h`:
   64 slots of (cell, count), single writer, relaxed load and store, no locked instruction). The tables are folded into the
   process totals at `vkEndCommandBuffer` (`drops_fold_thread`, cmdbuf.cpp), at thread exit, and by every read
   (`drop_count` / `drop_total` fold every live thread's table first), so `MIRROR_STATS` and `MIRROR_DROPS` report exactly
   the totals the shared atomics reported; the mirror and AFR benches pass unchanged. A full table sends new cells to the
   shared total (exact, the old cost). Unit tests: `tests/unit/test_split_counters.cpp` (8 threads with a concurrent reader,
   thread exit without a fold, a live thread that never folds, a full table, the runtime's own counters).
2. **CbMap's hit counter per thread.** Hits are counted in the thread's own cache and folded into the map's total at that
   thread's next miss; `cache_hits()` adds the calling thread's unfolded hits. Only the unit tests read it.
3. **`b_gate`'s fast test inlined.** `b_gate` is `always_inline` and only tests `b_active`, `suppress_depth == 0` and
   `g_b_degraded`; everything else is `b_gate_slow` (out of line, the old body; its drop counts are inlined into it). A unit
   test checks that both answer the same, with the same state changes, in all 576 combinations of their inputs. Under GCC 12
   (arm64 container) no out-of-line `b_gate` is left in the library.
4. **The fourth item: no arena scope where nothing is rebuilt** (section 5.1, cost 2). The generator opens `ArenaScope` only
   in a `vkCmd*` with an argument plan that uses the arena (`codegen/mirror.py` `ARENA_KINDS`): 141 of the 228 generated
   commands lose a thread_local lookup, an init guard and a mark / rewind. A hook that allocates from the arena while called
   from a `vkCmd*` must open its own scope (runtime.h says so; none does today, checked over the generated file).

Tried and dropped: an inlined bump fast path in `Arena::alloc` (section 5.2's suggestion). With AppleClang it made
`vkCmdPipelineBarrier2` 5 to 7 ns slower and helped nothing measurably; not kept. A `count_drop` inlined at every call site
made every generated command larger and the B-live path slower (vkCmdBindPipeline 7.6 -> 10.2 ns): `add` is out of line.

What changed in the benchmark: a fifth mode, `xfer` (the command buffer records the xfer variant, as under `exec=owner`:
an xfer-class command outside a render scope is recorded a second time on each device, four command buffers in all); a
threaded section (`--only threads`, `--threads 1,2,4,8`, `--thread-draws N`): the 10,000-draw frame recorded on N threads at
once, each into its own command buffer found through the **real** `CbMap`, the fake command buffers each on their own cache
line; and the synthetic frame now issues copies, clears, dispatches and barriers before the render scope whose draws they
belong to (they were inside dynamic rendering, where Vulkan does not allow them and where the variant would not record them).
The counts per frame are unchanged. "Before" is the base tree (4b68fbe) with this benchmark; both builds ran back to back on
the same machine. Raw outputs:
`/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/dcost/out/`
(`{mac,arm64,amd64}-{before,after}.{md,csv}`, `*-compare.md`; scratch, not part of the tree).

### 10.1 Several threads recording at once (ms per 10,000-draw frame, p50 per thread, mean over threads)

This is what ruling 30 was about. Before, the shared counters made recording slower with every thread added: at 8 threads a
frame took 26 to 36 times as long as on one. After, it stays within about 1.5 times the one-thread figure (the rest is the
machine: other agents' jobs and, in the container, the VM).

Mac (M3 Ultra, AppleClang):

| threads | mirror before | after | absent before | after | degraded before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0.622 | 0.611 | 0.483 | 0.546 | 0.479 | 0.540 | 0.684 | 0.606 |
| 2 | 2.263 | 0.790 | 2.533 | 0.665 | 3.462 | 0.535 | 1.806 | 0.658 |
| 4 | 9.937 | 0.726 | 12.708 | 0.673 | 10.760 | 0.753 | 9.519 | 0.690 |
| 8 | 22.350 | 0.713 | 25.512 | 0.728 | 27.106 | 0.653 | 24.080 | 0.846 |

Linux arm64 container (GCC 12):

| threads | mirror before | after | absent before | after | degraded before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0.808 | 0.710 | 0.596 | 0.573 | 0.596 | 0.581 | 0.809 | 0.705 |
| 2 | 2.669 | 0.712 | 2.545 | 0.573 | 2.682 | 0.579 | 1.564 | 0.711 |
| 4 | 8.204 | 0.713 | 9.628 | 0.574 | 12.514 | 0.576 | 9.188 | 0.720 |
| 8 | 21.282 | 0.908 | 25.355 | 0.949 | 25.151 | 0.656 | 21.307 | 0.767 |

x86_64, QEMU emulation (absolute figures meaningless, about 15 times slower; the shape is the point):

| threads | mirror before | after | absent before | after | degraded before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 12.412 | 10.353 | 8.863 | 9.001 | 8.769 | 9.072 | 12.404 | 10.533 |
| 2 | 18.997 | 14.027 | 17.367 | 11.923 | 16.773 | 12.997 | 20.344 | 13.695 |
| 4 | 23.889 | 13.623 | 25.079 | 13.205 | 25.596 | 13.610 | 25.413 | 14.043 |
| 8 | 45.994 | 14.407 | 40.681 | 13.220 | 47.081 | 13.803 | 44.883 | 14.608 |

### 10.2 One thread: per command (ns, p50) and per frame (ms, p50)

Mac:

| command | mirror before | after | absent before | after | xfer before | after |
|---|---:|---:|---:|---:|---:|---:|
| vkCmdDraw | 6.8 | 5.2 | 5.9 | 5.4 | 6.9 | 6.1 |
| vkCmdDrawIndexed | 6.8 | 4.8 | 5.7 | 6.1 | 6.8 | 5.3 |
| vkCmdBindDescriptorSets | 31.3 | 29.2 | 17.8 | 19.6 | 32.3 | 30.5 |
| vkCmdPushConstants | 7.5 | 6.2 | 6.2 | 6.4 | 7.6 | 6.1 |
| vkCmdBindPipeline | 7.7 | 6.2 | 6.2 | 6.5 | 8.5 | 6.2 |
| vkCmdBindVertexBuffers | 21.5 | 21.8 | 12.8 | 14.8 | 21.9 | 21.8 |
| vkCmdBindIndexBuffer | 7.7 | 5.5 | 6.2 | 5.8 | 8.5 | 6.2 |
| vkCmdSetViewport | 6.8 | 5.3 | 5.4 | 6.9 | 6.8 | 5.2 |
| vkCmdSetScissor | 7.0 | 5.2 | 6.1 | 5.8 | 7.9 | 5.3 |
| vkCmdBeginRendering | 62.8 | 61.7 | 33.2 | 31.9 | 63.9 | 61.1 |
| vkCmdEndRendering | 7.1 | 5.0 | 5.6 | 5.5 | 7.8 | 5.6 |
| vkCmdPipelineBarrier2 | 31.2 | 32.0 | 16.6 | 18.2 | 33.8 | 33.5 |
| vkCmdCopyBuffer | 16.4 | 13.5 | 11.1 | 10.7 | 20.6 | 17.7 |
| vkCmdCopyImage | 9.4 | 8.0 | 7.1 | 8.0 | 13.5 | 12.2 |
| vkCmdClearColorImage | 7.6 | 6.8 | 6.2 | 7.3 | 11.2 | 9.9 |
| vkCmdDispatch | 6.7 | 5.3 | 6.5 | 5.8 | 6.8 | 5.3 |

| draws | pass before | after | mirror before | after | absent before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 2000 | 0.016 | 0.016 | 0.115 | 0.092 | 0.086 | 0.088 | 0.115 | 0.104 |
| 10000 | 0.079 | 0.079 | 0.572 | 0.509 | 0.418 | 0.448 | 0.580 | 0.514 |
| 30000 | 0.232 | 0.208 | 1.742 | 1.545 | 1.273 | 1.311 | 1.733 | 1.541 |

Linux arm64 container:

| command | mirror before | after | absent before | after | xfer before | after |
|---|---:|---:|---:|---:|---:|---:|
| vkCmdDraw | 11.1 | 8.1 | 8.0 | 6.2 | 11.2 | 8.1 |
| vkCmdDrawIndexed | 11.0 | 8.1 | 7.3 | 6.1 | 10.1 | 7.3 |
| vkCmdBindDescriptorSets | 26.8 | 23.0 | 17.5 | 18.2 | 26.5 | 26.2 |
| vkCmdPushConstants | 12.6 | 9.5 | 9.2 | 6.9 | 12.5 | 9.4 |
| vkCmdBindPipeline | 12.7 | 9.5 | 9.2 | 7.0 | 12.4 | 9.5 |
| vkCmdBindVertexBuffers | 23.0 | 23.2 | 14.0 | 15.1 | 23.4 | 24.6 |
| vkCmdBindIndexBuffer | 12.6 | 9.5 | 9.1 | 7.0 | 12.6 | 9.5 |
| vkCmdSetViewport | 10.8 | 8.1 | 7.8 | 8.7 | 10.9 | 8.1 |
| vkCmdSetScissor | 10.8 | 8.1 | 7.8 | 6.5 | 11.8 | 8.8 |
| vkCmdBeginRendering | 50.8 | 55.2 | 29.6 | 28.0 | 51.3 | 51.3 |
| vkCmdEndRendering | 8.8 | 6.1 | 6.9 | 5.8 | 9.4 | 6.1 |
| vkCmdPipelineBarrier2 | 32.4 | 34.7 | 19.0 | 20.2 | 37.5 | 38.2 |
| vkCmdCopyBuffer | 17.6 | 13.6 | 12.3 | 8.9 | 22.6 | 18.7 |
| vkCmdCopyImage | 13.5 | 11.3 | 10.4 | 8.1 | 18.5 | 15.9 |
| vkCmdClearColorImage | 12.9 | 9.3 | 11.3 | 7.3 | 16.2 | 15.0 |
| vkCmdDispatch | 11.1 | 8.1 | 8.0 | 6.1 | 11.2 | 8.1 |

| draws | pass before | after | mirror before | after | absent before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 2000 | 0.018 | 0.018 | 0.134 | 0.117 | 0.097 | 0.088 | 0.134 | 0.127 |
| 10000 | 0.091 | 0.097 | 0.672 | 0.671 | 0.530 | 0.477 | 0.691 | 0.656 |
| 30000 | 0.274 | 0.290 | 2.038 | 2.005 | 1.424 | 1.582 | 2.060 | 1.982 |

x86_64 under emulation, ratios only (60 batches per figure):

| draws | pass before | after | mirror before | after | absent before | after | xfer before | after |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 2000 | 0.188 | 0.154 | 2.176 | 1.888 | 1.526 | 1.584 | 2.182 | 1.752 |
| 10000 | 0.957 | 0.778 | 10.481 | 8.395 | 7.144 | 7.263 | 10.323 | 9.646 |

Reading it:

- **B live (`mirror`, `xfer`)**: simple commands are 1.3 to 2.2 ns cheaper on the Mac and about 3 ns cheaper in the container
  (no arena scope, the gate inlined); commands that rebuild arrays are unchanged within noise. The 10,000-draw frame is 11
  percent faster on the Mac, unchanged in the container (its frame figures move by 10 percent between runs).
- **B absent / degraded on one thread** is the one figure that got worse: a dropped command now pays a call, a thread_local
  lookup and a probe instead of an uncontended atomic add. Simple commands are within a nanosecond of before (the arena
  scope they no longer open pays for it); commands with array arguments are 1 to 2 ns slower on the Mac and on arm64 (bind descriptor
  sets, bind vertex buffers, barrier), up to 70 ns under x86_64 emulation, where every dynamic-TLS access is a `__tls_get_addr` call
  that QEMU makes expensive. Frame: Mac 0.418 -> 0.448 ms, arm64 1.42 -> 1.58 ms at 30,000 draws, emulated x86_64 flat. It is
  the price of the multi-thread figures above, and it is paid only while B is not recording.
- **The xfer variant costs the layer little.** Per xfer-class command outside a render scope, the second recording on each
  device adds 4 to 5 ns on the Mac and in the container (copy buffer 13.5 -> 17.7 ns on the Mac, 13.6 -> 18.7 in the
  container; barrier and clear similar): the arguments are already unwrapped, so it is one more call of the driver function
  per device plus `xfer_cb`. In the synthetic frame (650 such commands at 10,000 draws) that is within noise of `mirror`.
  What it does not show, because the benchmark has no driver and no hand-written code: the drivers recording those commands
  twice more, and the `vkBeginCommandBuffer` / `vkEndCommandBuffer` of the two extra command buffers (`xfer_cb`, `end_xfer`)
  per application command buffer. Those are the xfer variant's real cost and need the RX 9070 XT run of section 7, item 2.

### 10.3 Building blocks (ns)

Mac:

| piece | before ns | after ns |
|---|---:|---:|
| ArenaScope ctor+dtor | 3.36 | 1.89 |
| b_gate (B live) | 0.43 | 0.42 |
| count_drop (atomic add) | 1.94 | 1.67 |
| CbMap::find, cache hit (1 thread) | 2.07 | 2.24 |
| CbMap::find, cache hit (2 threads at once) | 18.03 | 2.14 |
| CbMap::find, cache hit (4 threads at once) | 87.19 | 2.23 |
| CbMap::find, cache hit (8 threads at once) | 472.66 | 2.20 |
| count_drop, same id (2 threads at once) | 16.57 | 1.67 |
| count_drop, same id (4 threads at once) | 53.40 | 1.59 |
| count_drop, same id (8 threads at once) | 302.28 | 1.68 |

Linux arm64 container:

| piece | before ns | after ns |
|---|---:|---:|
| ArenaScope ctor+dtor | 3.44 | 3.92 |
| b_gate (B live) | 0.46 | 0.61 |
| count_drop (atomic add) | 2.07 | 2.21 |
| CbMap::find, cache hit (1 thread) | 2.99 | 2.78 |
| CbMap::find, cache hit (2 threads at once) | 14.90 | 2.86 |
| CbMap::find, cache hit (4 threads at once) | 80.21 | 2.63 |
| CbMap::find, cache hit (8 threads at once) | 212.19 | 2.87 |
| count_drop, same id (2 threads at once) | 7.34 | 2.77 |
| count_drop, same id (4 threads at once) | 48.03 | 3.13 |
| count_drop, same id (8 threads at once) | 272.78 | 2.31 |

x86_64 under emulation (ratios only):

| piece | before ns | after ns |
|---|---:|---:|
| ArenaScope ctor+dtor | 64.38 | 63.09 |
| b_gate (B live) | 3.16 | 4.85 |
| count_drop (atomic add) | 1.23 | 43.84 |
| CbMap::find, cache hit (1 thread) | 45.37 | 55.50 |
| CbMap::find, cache hit (2 threads at once) | 97.28 | 45.79 |
| CbMap::find, cache hit (4 threads at once) | 149.63 | 43.02 |
| CbMap::find, cache hit (8 threads at once) | 559.83 | 45.38 |
| count_drop, same id (2 threads at once) | 14.94 | 34.05 |
| count_drop, same id (4 threads at once) | 50.99 | 32.37 |
| count_drop, same id (8 threads at once) | 117.39 | 31.26 |

The one to note is the single-thread `count_drop`, 1.2 -> 44 ns: under emulation an uncontended atomic is cheap and
`__tls_get_addr` is not, so treat the x86_64 single-thread drop cost as unmeasured until the benchmark runs natively on the
target (section 7, item 1).

### 10.4 Top three per command now

The three costs of section 5.1 after this work: (1) thread_local access through the dynamic TLS model, now once per
command for the 141 commands without an arena scope (`BSanctioned`'s counter on B's half) and twice for the others;
(2) `UnwrapCtx` and the per-device loop's fixed setup; (3) for array and struct arguments, `Arena::alloc` and the deep copy
(section 5.2, unchanged). Next cheap steps, not taken here: one TLS lookup per command for the arena and `t_b_sanctioned`
together (section 5.1, cost 1), which needs `BSanctioned`'s users in the hand-written code moved with it; and, on x86_64,
measuring the initial-exec TLS model on the Steam runtime before adopting it.

## 11. The dependency recon's own cost (Stage 2b P5, 2026-11-18)

Mode `recon` of `wdb_record_bench` (`--modes pass,mirror,absent,recon`): mirror with an access log on the command buffer, so
A's pass also runs the generated `dep::rec_*` hooks (the real `src/layer/mirror/dep_record.cpp`; the target is built with
`WDB_STUBS_REAL_DEP`) and the 1-in-64 command clock. `recon - mirror` is the recon's record cost; `events/cmd` is what one
command adds to the log. After each synthetic frame table a "recon tracker" line times the other half: one frame's log applied
at submit and the frame closed at present by a `dep::Tracker` that has the World's images, views and buffers registered (the
same log every frame). Both runs on the M3 Ultra, single recording thread, while other benches ran on the machine (one
run each; the container's per-command p99s are noisy, its BindDescriptorSets row came out below mirror).

Per command, ns (p50 of 300 batches of 1,000; Mac; container in brackets):

| command | mirror | recon | added by the recon | events / cmd |
|---|---:|---:|---:|---:|
| vkCmdDraw | 7.7 | 9.1 | 1.4 (3.2) | 0 |
| vkCmdDrawIndexed | 7.8 | 9.1 | 1.3 (2.7) | 0 |
| vkCmdBindDescriptorSets | 33.0 | 37.6 | 4.5 (-) | 0 |
| vkCmdPushConstants | 8.1 | 9.4 | 1.2 (0.5) | 0 |
| vkCmdBindPipeline | 8.3 | 10.2 | 1.9 (1.9) | 0 |
| vkCmdBindVertexBuffers | 24.2 | 27.8 | 3.7 (9.2) | 0 (repeated reads are deduplicated) |
| vkCmdBindIndexBuffer | 8.3 | 12.9 | 4.5 (5.1) | 0.85 |
| vkCmdSetViewport / Scissor | 8.6 / 7.6 | 8.8 / 7.7 | 0.1 (0.5 / 1.2) | 0 |
| vkCmdBeginRendering (4 colour + depth) | 63.4 | 90.5 | 27.1 (30.8) | 2 |
| vkCmdEndRendering | 8.1 | 13.1 | 5.0 (5.4) | 0 (its writes come from the open scope) |
| vkCmdPipelineBarrier2 (2 image barriers) | 31.7 | 41.5 | 9.9 (9.9) | 2 |
| vkCmdCopyBuffer | 16.8 | 23.9 | 7.1 (8.7) | 2 |
| vkCmdCopyImage | 9.2 | 16.7 | 7.5 (6.5) | 2 |
| vkCmdClearColorImage | 8.3 | 12.8 | 4.5 (4.1) | 1 |
| vkCmdDispatch | 8.1 | 8.7 | 0.6 (2.2) | 0 |

So a command that logs nothing costs 0.1 to 2 ns more (the `CbState::dep` test, the clock counter, a hook that only counts),
and a logged event about 3 to 5 ns (a 32-byte store; dedup probe for reads; a render scope's attachments). The per-command
section's batches of one command hit the "repeated read" cache in a way a real frame does not; the frame rows are the honest
figure:

| synthetic frame | mirror ms | recon ms | added ms | added ns / cmd | tracker: apply + close ms (ns / event) |
|---|---:|---:|---:|---:|---:|
| 2,000 draws, 6,978 commands, ~620 events | 0.128 (0.135) | 0.141 (0.159) | 0.013 (0.024) | 1.9 (3.4) | 0.016 (0.010): 25.5 (16.2) |
| 10,000 draws, 34,810 commands, ~2,900 events | 0.620 (0.668) | 0.714 (0.796) | 0.094 (0.128) | 2.7 (3.7) | 0.081 (0.060): 27.9 (20.5) |
| 30,000 draws, 104,270 commands, ~8,300 events | 1.845 (2.095) | 2.139 (2.439) | 0.294 (0.344) | 2.8 (3.3) | 0.229 (0.193): 27.7 (23.0) |

At 10,000 draws the recon costs the recording threads about 0.1 ms and the submit / present threads about 0.08 ms per frame:
0.5 % and 0.5 % of a 16.7 ms frame, against the critique's gate of 3 % (`dep_rec_us + dep_us`). The tracker's 20 to 30 ns per
event is below the spec's estimate (40 to 80 ns). Not measured here: the real `cb_state()` lookup the hooks share with the
mirror (outside the hooks), several recording threads at once (the hooks write only the command buffer's own log), the
segment-list growth of a buffer-heavy title, and x86_64. In-run figures come from the `AFR_DEP` lines themselves
(`dep_rec_us`, `dep_us`; vkd3d-proton's gears on lavapipe: 5 us per frame, `background/vkd3d-on-wdb.md` section 8). Raw outputs:
`/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/brecon/brecon-bench-{mac,arm64}.md`.

## 12. 2026-11-18: Real x86_64 (Ryzen 7 9800X3D)

Lane `hw-cost`. The same benchmark, built natively on the project owner's PC, in place of the emulated x86_64 runs of section 10
(ruling 30 names x86_64 as the target). Everything in this section is a measurement; the drivers are still not in it.

### 12.1 How the tables were taken

- Machine: AMD Ryzen 7 9800X3D (8 cores, 16 threads, 5.27 GHz maximum), Linux 7.3.0 (CachyOS), GCC 16.2, CMake `Release`
  (`-O3 -DNDEBUG`), `-DWDB_BUILD_BENCH=ON`, target `wdb_record_bench`. The cpufreq governor was `powersave` and was left alone (the
  machine is the owner's and is shared); the clock was not pinned, so the minimum over runs is what is reported.
- Pinning: `taskset -c 6,7` for the single-thread sections (`--only cmd,frame,micro`), `taskset -c 0-7` (one hardware thread of
  each core) for the threaded section. Eight threads need eight cores, so that table shares them with whatever else runs.
- Each table is the **minimum over the runs of each run's p50** (the benchmark's own p50 of 300 batches, or of the frames).
  **Spread** = (median over the runs - minimum) / minimum, so 10 percent means a typical run was 10 percent above the best.
- Modes: `pass,mirror,absent,degraded,xfer,recon` (`xfer` is the four-command-buffer recording of `exec=owner`; `recon` is mirror
  with the dependency recon's access log). No GPU lock was taken: the benchmark touches no GPU.
- First set: 13 runs, 08:03 to 08:07 UTC. Second set (the one below): 25 runs, 08:07 to 08:12 UTC. Before every run the script waited
  for at most two runnable tasks on the machine for two seconds; 23 of the 25 runs started under that gate (runs 14 and 15 did not:
  5 and 28 runnable tasks, other engineers' compiles; their results are included, so they are what the 5 percent frame spreads
  below are made of). Load average ran 4 to 12 over the period (compile jobs), the benchmark ran on cores the scheduler shared with
  them whenever the gate failed. The first set agrees with the second to within 1 percent on every frame figure.
- Spread over 10 percent in several rows of the first set caused the re-run with 25 runs. After it every **frame and threaded table is within
  5 percent**. In the per-command table five rows stay above 10 percent (shown); the figure is two-valued
  from run to run (for `vkCmdDraw` mirror, 6.1 ns in 4 of 25 runs and 7.7 ns in most of the rest; the `pass` row moves the same
  way, 1.35 against 1.70 ns), which looks like the clock or the placement of code in the process rather than load, but was not
  traced further. For those rows read the minimum as the best case and the
  median as 20 to 25 percent above it. Four building blocks are also above 10 percent (shown), all under 4 ns.
- `pace_sim` was built (it is a model of the pacer; it measures no time on the machine, so it has no table here).
- A defect in the benchmark was fixed for this run: in the threaded section (`--only threads`) the `recon` mode never armed the
  access log (`arm_state` does not, only the single-thread `arm` does), so the row was plain mirror. Each thread now has its own
  `dep::DepLog` (`tests/bench/record_cost.cpp`, `section_threads`). Sections 10 and 11 have no threaded `recon` figure, and
  the single-thread `recon` rows were right.

### 12.2 Per command

Nanoseconds per command, one thread. The last three columns are differences of the minima.

| command | pass | mirror | absent | degraded | xfer | recon | mirror-pass | recon-mirror | xfer-mirror | worst spread |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| vkCmdDraw | 1.4 | 6.1 | 6.9 | 6.8 | 6.1 | 7.7 | 4.8 | 1.5 | 0.0 | 27% |
| vkCmdDrawIndexed | 1.3 | 5.6 | 6.3 | 6.3 | 5.8 | 7.6 | 4.2 | 2.1 | 0.2 | 27% |
| vkCmdBindDescriptorSets | 1.6 | 14.8 | 11.7 | 11.7 | 14.8 | 17.6 | 13.3 | 2.7 | 0.0 | 12% |
| vkCmdPushConstants | 1.3 | 5.8 | 6.7 | 6.5 | 5.9 | 6.4 | 4.4 | 0.7 | 0.2 | 5% |
| vkCmdBindPipeline | 1.2 | 5.8 | 6.4 | 6.3 | 6.0 | 8.2 | 4.6 | 2.5 | 0.2 | 3% |
| vkCmdBindVertexBuffers | 1.2 | 12.5 | 10.5 | 10.5 | 12.7 | 23.7 | 11.3 | 11.3 | 0.2 | 15% |
| vkCmdBindIndexBuffer | 1.3 | 6.0 | 6.9 | 6.9 | 6.1 | 14.9 | 4.6 | 9.0 | 0.2 | 4% |
| vkCmdSetViewport | 1.4 | 5.0 | 5.6 | 5.6 | 5.2 | 5.8 | 3.6 | 0.8 | 0.2 | 0% |
| vkCmdSetScissor | 1.4 | 5.4 | 5.6 | 5.6 | 5.6 | 6.0 | 4.0 | 0.6 | 0.2 | 0% |
| vkCmdBeginRendering | 1.4 | 36.0 | 22.2 | 22.2 | 35.9 | 76.8 | 34.6 | 40.8 | -0.1 | 3% |
| vkCmdEndRendering | 1.4 | 5.0 | 5.6 | 5.6 | 5.2 | 8.4 | 3.6 | 3.4 | 0.2 | 0% |
| vkCmdPipelineBarrier2 | 1.5 | 21.0 | 13.2 | 13.2 | 22.5 | 30.1 | 19.5 | 9.1 | 1.5 | 1% |
| vkCmdCopyBuffer | 1.3 | 9.0 | 8.6 | 8.6 | 13.1 | 17.3 | 7.7 | 8.3 | 4.1 | 2% |
| vkCmdCopyImage | 1.4 | 7.5 | 7.9 | 7.9 | 11.3 | 17.5 | 6.1 | 9.9 | 3.8 | 2% |
| vkCmdClearColorImage | 1.4 | 6.3 | 7.3 | 7.3 | 10.4 | 11.5 | 5.0 | 5.2 | 4.1 | 3% |
| vkCmdDispatch | 1.3 | 5.2 | 5.8 | 5.8 | 5.8 | 7.5 | 3.9 | 2.3 | 0.6 | 22% |

Reading: simple commands (draw, push constants, bind pipeline, viewport) cost the layer 4 to 5 ns over the bare call; descriptor-set binds
13 ns; `vkCmdBeginRendering` 35 ns; a barrier 20 ns; `xfer` adds 4 ns to the three xfer-class commands and nothing to the rest;
the recon adds 1 to 3 ns to a command that logs nothing and 8 to 11 ns to one that logs two events, 41 ns to `vkCmdBeginRendering`.

### 12.3 Per synthetic frame

Milliseconds per frame, one recording thread, recording only (minimum over 25 runs of p50).

| draws (commands) | pass | mirror | absent | degraded | xfer | recon | mirror ns/cmd | worst spread |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 2000 (6978) | 0.011 | 0.079 | 0.079 | 0.079 | 0.079 | 0.101 | 11.3 | 3% |
| 10000 (34810) | 0.053 | 0.395 | 0.390 | 0.388 | 0.396 | 0.498 | 11.3 | 5% |
| 30000 (104270) | 0.158 | 1.181 | 1.175 | 1.175 | 1.188 | 1.486 | 11.3 | 5% |


### 12.4 Several recording threads

Every thread records the whole frame into its own command buffer found through the real `CbMap` (that lookup is why one thread here is 0.445 ms and in the table above 0.395 ms: about 1.4 ns per command).

#### 10,000-draw frame (34,810 commands) on every thread

ms per frame per thread (minimum over 25 runs of the mean-of-threads p50); worst thread in brackets.

| threads | pass | mirror | absent | degraded | xfer | recon | worst spread |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0.052 (0.052) | 0.445 (0.445) | 0.437 (0.437) | 0.443 (0.443) | 0.447 (0.447) | 0.550 (0.550) | 2% |
| 2 | 0.051 (0.052) | 0.445 (0.446) | 0.438 (0.440) | 0.443 (0.443) | 0.449 (0.451) | 0.552 (0.552) | 2% |
| 4 | 0.052 (0.052) | 0.448 (0.452) | 0.443 (0.447) | 0.446 (0.447) | 0.452 (0.453) | 0.555 (0.559) | 1% |
| 8 | 0.052 (0.052) | 0.453 (0.455) | 0.447 (0.452) | 0.450 (0.456) | 0.455 (0.461) | 0.564 (0.570) | 2% |

#### 1,437-draw frame (about 5,000 commands) on every thread; four threads = about 20,000 commands per frame

ms per frame per thread (minimum over 25 runs of the mean-of-threads p50); worst thread in brackets.

| threads | pass | mirror | absent | degraded | xfer | recon | worst spread |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0.008 (0.008) | 0.063 (0.063) | 0.062 (0.062) | 0.062 (0.062) | 0.064 (0.064) | 0.078 (0.078) | 2% |
| 2 | 0.008 (0.008) | 0.063 (0.063) | 0.062 (0.062) | 0.063 (0.063) | 0.064 (0.064) | 0.079 (0.079) | 2% |
| 4 | 0.008 (0.008) | 0.064 (0.064) | 0.063 (0.063) | 0.063 (0.064) | 0.064 (0.064) | 0.080 (0.080) | 1% |
| 8 | 0.008 (0.008) | 0.064 (0.064) | 0.063 (0.064) | 0.064 (0.064) | 0.064 (0.065) | 0.080 (0.081) | 1% |

### 12.5 Building blocks (ns)

| item | ns | spread |
|---|---:|---:|
| empty loop body | 0.19 | 1% |
| fake driver call (noinline, one store) | 0.77 | 0% |
| ArenaScope ctor+dtor | 0.77 | 9% |
| ArenaScope + one 64-byte arena alloc | 1.53 | 0% |
| UnwrapCtx construct | 1.24 | 0% |
| unwrap_h, one handle | 0.58 | 31% |
| b_gate (B live) | 0.29 | 0% |
| BSanctioned ctor+dtor | 0.57 | 0% |
| dtab(md, 1) | 0.22 | 0% |
| count_drop (atomic add) | 1.91 | 0% |
| CbMap::find, cache hit (1 thread) | 0.68 | 3% |
| CbMap::find, cache hit (2 threads at once) | 0.58 | 14% |
| CbMap::find, cache hit (4 threads at once) | 0.57 | 6% |
| CbMap::find, cache hit (8 threads at once) | 0.59 | 4% |
| count_drop, same id (2 threads at once) | 2.00 | 5% |
| count_drop, same id (4 threads at once) | 2.33 | 22% |
| count_drop, same id (8 threads at once) | 3.59 | 49% |

### 12.6 Reading it

**What a game recording 20,000 commands per frame on four threads (5,000 each) pays.** From the 1,437-draw rows of 12.4 (the layer's
own recording work only; the drivers' work on both devices is on top and is the larger part):

| mode | per thread, wall ms | all four threads, CPU ms | share of a 16.7 ms frame, per thread | added over pass-through, CPU ms |
|---|---:|---:|---:|---:|
| pass-through | 0.008 | 0.032 | 0.05 % | |
| mirror (B live) | 0.064 | 0.256 | 0.4 % | 0.224 |
| absent / degraded | 0.063 | 0.252 | 0.4 % | 0.220 |
| xfer (`exec=owner`, four command buffers) | 0.064 | 0.256 | 0.4 % | 0.224 |
| mirror with the recon | 0.080 | 0.320 | 0.5 % | 0.288 |

On one thread the same 20,000 commands would take 0.23 ms (11.3 ns per command, 12.8 with the real `CbMap`), 1.4 percent of a 16.7 ms
frame, 3.3 percent of a 6.9 ms (144 Hz) frame. Per thread it is under 1 percent of either. These are the synthetic mix's costs
(section 2.2: about 3.5 commands per draw, mostly cheap ones); a mix heavy in descriptor binds and barriers costs more per
command (column `mirror` of 12.2: 15 to 36 ns for those, 5 to 6 ns for the cheap ones).

**Confirmed by the real numbers**

- *Cost is linear in commands and parallel across threads.* 11.3 ns per command at 2,000, 10,000 and 30,000 draws (no knee). Ruling 30's
  fix holds on the target: one thread 0.445 ms, eight threads 0.453 ms for the 10,000-draw frame (1.8 percent), recon 0.550 and 0.564 ms.
  Nothing is shared on the record path that scales with threads.
- *The layer's work is small against the frame*: 0.4 ms for a 10,000-draw (34,810 command) frame on one thread, against 0.053 ms for
  the bare pass-through. On this machine it is 30 percent below the M3 Ultra figure (0.58 ms) and half the arm64 container's (0.88 ms).
- *The xfer variant costs the layer almost nothing.* Frame within 0.3 percent of mirror (0.396 against 0.395 ms), 4 ns extra per
  xfer-class command (copy buffer 9.0 -> 13.1 ns, clear 6.3 -> 10.4), none for the others. Its real cost (two more command buffers
  begun and ended per application command buffer, the drivers recording the copies twice more) is still outside what this measures.
- *Fixed per-command setup dominates*: a draw is 4 to 5 ns over the bare call and the building blocks add up to it
  (`UnwrapCtx` 1.2 ns, the arena-scope-free gate 0.3 ns, `BSanctioned` 0.6 ns, `dtab` 0.2 ns, two fake driver calls at 0.8 ns).
- *The recon is cheap, as section 11 said*: 0.1 ms per 10,000-draw frame (0.498 against 0.395 ms), 25 percent of the layer's own
  record time, 0.6 percent of a 16.7 ms frame. Per command the recon's cost sits on the commands that log (`vkCmdBeginRendering` 41 ns,
  `vkCmdBindVertexBuffers` 11 ns, the copies 8 to 10 ns); a command that logs nothing pays 0.6 to 2 ns.

**Changed by the real numbers**

- *The "TLS is worse on x86_64" expectation (sections 1 and 7, item 1) did not come true.* The emulated figures
  (ArenaScope 63 ns, single-thread `count_drop` 44 ns) were `__tls_get_addr` made expensive by QEMU. Natively `ArenaScope` ctor and dtor is
  0.77 ns, `BSanctioned` 0.57 ns, a `CbMap` hit 0.6 to 0.7 ns whatever the thread count, and an uncontended `count_drop` atomic add
  1.9 ns. Thread-local access through the dynamic model in a shared library is not a measurable cost on this machine and kernel, and the
  "initial-exec TLS" step proposed in 10.4 has nothing to gain here (it might on the Steam runtime's libc; not tested).
- *"Absent / degraded saves half" is no longer true.* Sections 1 and 4 (and 10) found B-absent costing 67 to 75 percent of mirror on arm64
  (0.42 of 0.58 ms). On x86_64 absent equals mirror in the whole frame (0.390 against 0.395 ms; 0.437 against 0.445 ms threaded):
  cheap commands are 0.5 to 0.8 ns slower when B is absent (a draw 6.9 against 6.1 ns: the dropped command still pays the out-of-line
  slow gate and the thread-local drop count that 10.2 flagged), commands with array arguments are 3 to 14 ns cheaper
  (barrier 13.2 against 21.0, `vkCmdBeginRendering` 22.2 against 36.0), and the two cancel in the frame. Reducing B's share does not
  reduce the layer's own recording cost on this CPU: only B's driver work goes away. The 10.2 note that the absent path got worse
  on one thread is confirmed per command, but it is not visible per frame.
- *Contended counter cost is still visible but is no longer on the path.* `count_drop` on one id from eight threads: 3.6 ns (the unsplit
  atomic, kept in the benchmark as a reference; before ruling 30 the record path paid this on every dropped command). It stays
  flat, not the 300 ns of the Mac before the fix.
- *The recon's per-command cost is larger than on the Mac for a few commands in relative terms* (`vkCmdBindIndexBuffer` +9 ns, 6.0 -> 14.9;
  Mac +4.5 ns), because the base is cheaper; in the frame it adds the same fraction (about 25 percent against 15 percent on the Mac,
  0.1 ms in both).

**Not changed, not measured**

- The drivers' share, the hand-written paths (`vkBeginCommandBuffer`, `vkQueueSubmit`, descriptor updates), a real game's mix
  and the machine's behaviour under a game's own cache pressure (the 96 MB L3 of this part holds the whole benchmark; a game's
  working set will not stay as warm) are as in section 2.3. Treat these figures as lower bounds.
- The first-run spread of `vkCmdDraw` and its neighbours in 12.2 is unexplained (two levels, 6.1 and 7.7 ns).

### 12.7 Re-running here

From `wdb/` on the machine (the same as section 8, plus pinning and the minimum over runs):

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_BENCH=ON && ninja -C build wdb_record_bench pace_sim
for i in $(seq 1 25); do
  taskset -c 6,7 build/wdb_record_bench --only cmd,frame,micro --csv a$i.csv > a$i.md
  taskset -c 0-7 build/wdb_record_bench --only threads --csv b$i.csv > b$i.md
  taskset -c 0-7 build/wdb_record_bench --only threads --thread-draws 1437 --csv c$i.csv > c$i.md
done
```

then take the minimum of each figure over the runs. A full set takes about three seconds. Raw CSVs of this section:
`/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/hwcost/{r2,r3}/` (scratch,
not part of the tree; `r2` is the 13-run first set, `r3` the 25-run set tabled here).
