# Stage 0 reconnaissance report

Template. Fill from the returned run directory (`summary.txt`, `recon/recon.txt`, probe outputs, layer logs and the
`log2summary.py` Markdown). Placeholders are in angle brackets.

- Kit version: <VERSION file>
- Run directory: <stage0-host-timestamp>
- Date / tester: <date>, <who>

## 1. Hardware and software

| Item | Value |
|---|---|
| Board / BIOS | <board_vendor board_name, bios_version> |
| CPU / RAM | <model, cores>, <GiB> |
| Kernel / cmdline | <uname -r>, <relevant cmdline flags> |
| Distro | <os-release> |
| GPU A (boot_vga) | <name, PCI BDF, VRAM, GTT> |
| GPU B | <name, PCI BDF, VRAM, GTT> |
| Link A / B (current vs max) | <speed x width>, <speed x width> |
| Resizable BAR (A / B) | <size>, <size> (lspci privileged: <yes/no>) |
| Upstream topology | <both under root complex? shared switch?> |
| IOMMU groups / ACS | <groups of A and B, ACS on bridges> |
| Mesa / RADV / loader | <versions> |
| Steam runtime / Proton | <sniper version>, <Proton version> |
| Kernel config | P2PDMA <y/n>, HSA_AMD_P2P <y/n>, DMABUF_MOVE_NOTIFY <y/n>, USERFAULTFD <y/n>, MEM_SOFT_DIRTY <y/n>, PTE_MARKER_UFFD_WP <y/n>; vm.unprivileged_userfaultfd = <0/1/2> |

## 2. API path confirmation

- Darktide renders through: <DX12 via vkd3d-proton | other> (evidence: <Proton log, instance/device extensions, app name/engine>)
- Vulkan API version requested / device features of note: <...>
- Present path: <swapchain count, format, colour space, extent, present mode, image count, composite alpha>
- Display (summary.txt "Display" block and log2summary "Display refresh and present pacing"): <session type; desktop mode
  and refresh; VRR on/off/capable; surface present modes offered; measured present Hz (median, p99 interval) with its
  present mode; refresh_ns or "unavailable">
- Processes that load the layer: <Darktide.exe, launcher?>

## 3. Layer load, host and pressure-vessel

| Check | Result | Evidence |
|---|---|---|
| install.sh and manifest | <ok/fail> | <summary.txt row> |
| vkcheck on host | <ok/fail> | <loader debug line, recon log name> |
| vkcheck in pressure-vessel | <ok/fail> | <loader debug line, recon log written to run dir?> |
| $HOME shared into pressure-vessel | <yes/no> | <vkcheck_pv note> |
| Layer loaded in the game | <yes/no> | <layer-Darktide.exe-*.log with `process filter: ACTIVE`> |

## 4. Probe verdicts

| Probe | Verdict | Key numbers / notes |
|---|---|---|
| p2p_bench (B to A) | <PASS/FAIL> | <modes a/b/c: GB/s and ms per 2560x1440 rgba8 (14.7 MB) / rgba16f (29.5 MB) frame, link used; reference: 5120x1440 rgba8 (29.5 MB) / rgba16f (59.0 MB)> |
| bda_probe (cross-device BDA replay) | <PASS/FAIL> | <per-scenario verdicts devlocal/rebar/hostvis (devlocal required; SKIP allowed for the others), mismatches> |
| hostshare (host dma-buf sharing) | <PASS/FAIL> | <sizes OK, BDA import> |
| uffd_probe host | <WP sync / WP async / soft-dirty: usable?> | <overhead ms> |
| uffd_probe pressure-vessel | <same> | <differences from host> |

## 5. Submit and present interleaving

(from `log2summary.py`)

- Present thread: <tid/name>; submitting threads: <...>
- Queues in use: <Q0 gfx, Q1 compute?, Q2 transfer?>; submits per frame per queue: <p50 min..max>
- Semaphore graph between game-queue submits and the present: <producer -> consumer, binary/timeline, values>
- Frames in flight (outstanding at acquire): <p50 / max>; swapchain min_images: <n>
- Acquire-to-present latency: <p50 / p95 us>
- Submits writing the swapchain image or swapchain-sized images: <which queue, which submit in the frame (first/last), kinds>
- Extensions and features (HIDE classification): <list of UNKNOWN/HIDE items the game enabled>
- Run 2 (WDB_HIDE=policy,sparse): game started? <yes/no>; vkd3d errors: <list>; HIDE_VIOLATIONs: <list>
- Optional command trace (frames 600-603): <observations>

## 6. Recommended frame-ownership heuristic

<How to decide which frames belong to GPU B and which submit marks the end of a frame: e.g. "frame = interval between
presents; the submit that writes swapchain image and signals the semaphore waited by the present is the frame's final
submit". Include the fallback when the signal is not seen.>

## 7. Go / no-go gate

### GPU load: native vs render scale >= 150 % (runs 1 and 1b)

Same scene, route and duration in both runs. FPS and frame times from MangoHud, GPU busy from `gpu_log.sh` (GPU A).

| Run | Setting (scale % / preset, V-Sync, cap) | Avg FPS | 1 % low FPS | Frame time p99 (ms) | GPU busy % (median, p10) | CPU-bound? |
|---|---|---|---|---|---|---|
| 1 native 2560x1440 | <...> | <...> | <...> | <...> | <...> | <y/n> |
| 1b >= 150 % (or max scale + highest preset) | <...> | <...> | <...> | <...> | <...> | <y/n> |

If GPU busy stays below about 90 % at native while the FPS at >= 150 % is about the same, the game is CPU-bound at
native: a second GPU adds nothing there, and AFR headroom exists only at the high-scale setting (where the GPU becomes
the limit). A frame-rate cap or V-Sync that both runs hit makes this comparison meaningless; check `settings.txt`.

| Criterion | Measured | Threshold | Pass |
|---|---|---|---|
| GPU-bound: MangoHud `gpu_load` on GPU A during hub / Psykhanium (native, and at >= 150 % from the table above) | <native median %, p10 %; 1b median %, p10 %> | <e.g. >= 90 % median, at native or at the high-scale setting> | <y/n; at which setting> |
| B to A transfer: P2P link available, or PCIe link width | <P2P yes/no; B link x<N>> | P2P, or link >= x8 | <y/n> |
| Per-frame copy cost vs frame time | <ms vs ms> | <copy < x% of frame time> | <y/n> |
| BDA capture/replay, host sharing and dirty tracking viable | <...> | <required set> | <y/n> |
| vkd3d-proton runs with the hidden list | <yes/no> | yes | <y/n> |

Decision: <GO | NO-GO | GO with conditions: ...>

## 8. Open questions

- <...>
