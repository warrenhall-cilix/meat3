# afr_gamelike: a game-like workload for tuning AFR

`wdb_smoke --windowed --scenario afr_gamelike` (explicit only, windowed only, UNORM swapchains; default 2560x1440, `--width` /
`--height` override, `--frames` presents, `--present-mode` default `immediate`). Source: `tools/wdb_smoke/sc_afr_gamelike.cpp`,
expectations and layout in `tools/wdb_smoke/gamelike_logic.h` (unit tests: `tests/test_gamelike_logic.cpp`), shaders
`tools/common/shaders/smoke_gl.vert`, `smoke_gl.frag`, `smoke_gl_pass.frag` (built like the other smoke shaders:
`tools/common/shaders/build_smoke.sh`, headers committed).

It lets the layer be tuned and checked on a pair of cards without a real game: each cost scales on its own, and each frame
is self-checking.

## What a frame does

One primary command buffer per frame, two frames in flight:

| Step | Work | Knob |
|---|---|---|
| 0 | the CPU's "simulation": a busy spin | `--gl-cpu-ms` (default 0) |
| 0 | the frame's draw data (rectangle + colour per draw) written into this slot of a mapped ring; with `--gl-ring on` copied to a device-local storage buffer at the start of the frame | `--gl-ring on\|off` (default on) |
| 0 | every N frames the CPU fills a staging buffer and the frame copies it to a streaming texture (1024 x 256*MiB RGBA8, not sampled: cost only) | `--gl-upload-mb` (default 4, 0 = none), `--gl-upload-every` (default 4), `--gl-upload-queue main\|second` (default main; second: the copy is its own command buffer on a second queue of the graphics family, signalling a semaphore the frame waits for; main when the device has no such queue) |
| 0b | more cross-frame images (for the cost of dependency synchronisation, AFR.md 17.8): each is read (one texel copied to a buffer: a read the recon sees) at the frame's start and then cleared by a render pass: 1 = a depth history (D32, frame size), 2 = + motion vectors (R16G16_SFLOAT, frame size), 3 = + an exposure value (R32_SFLOAT, 1x1). Not part of the expected pixels | `--gl-hist-extra 0..3` (default 0) |
| 1 | depth pre-pass (D32): the centred quad inside an occlusion query, then the tiles | |
| 2 | G-buffer (RGBA8): clear, the centred quad, then the small tiles, one `vkCmdDraw` each; with 2-8 threads recorded into secondary command buffers (dynamic rendering, `SECONDARY_COMMAND_BUFFERS` contents) | `--gl-draws` (default 3000), `--gl-threads` (default 1) |
| 3 | lighting: full-screen passes, lit = G-buffer texel for texel, a fragment loop as the GPU cost | `--gl-passes` (default 1), `--gl-iters` (fixed loop count), `--gl-iters-b` (fixed loop count of the frames device B owns under `WDB_AFR_PATTERN`: a mismatched pair run balanced under exec=owner; mirror mode records A's value for both), `--gl-gpu-ms` (target GPU ms per frame: the loop count adapts from the timestamp pair, needs `--gl-queries on`) |
| 4 | temporal accumulation: `hist[k%2] = hist[(k+1)%2] + step`: reads LAST frame's history target | `--gl-history on\|off` (default on) |
| 5 | post: swapchain = lit + `hist[k%2]` | |
| 6 | where the G-buffer and the lighting target rest between frames: `sampled` leaves them in SHADER_READ_ONLY_OPTIMAL (their last read's layout; the next frame's first barrier is SHADER_READ_ONLY -> COLOR_ATTACHMENT); `attachment` moves each back to COLOR_ATTACHMENT_OPTIMAL right after its last read (lighting for the G-buffer, post for the lighting target), so the next frame's first barrier is COLOR_ATTACHMENT -> COLOR_ATTACHMENT. Both use `Ctx::transition`'s generic masks (MEMORY_WRITE -> MEMORY_READ \| MEMORY_WRITE). Pixels are the same. `attachment` is the form ruling 56's proof can show is never read across frames (AFR.md 17.9) | `--gl-rt-layout sampled\|attachment` (default sampled) |
| 6b | how the lighting target and the history being written are bound: `dontcare` (load operation DONT_CARE, as before) or `load` (LOAD: their old contents are kept and the full-screen pass draws over every texel, as Direct3D 12 and OpenGL engines bind a target without a clear; the layer sees a read of last frame's contents, the picture does not depend on it). Pixels are the same. The learning run's bench (AFR.md 17.14, bench step 29) uses `load` | `--gl-load dontcare\|load` (default dontcare) |
| 4b | `--gl-history single` (ruling 66): one history image updated in place each frame, `H = (reset ? 0 : H) + step` drawn into a scratch target and copied back, restarting over two frames (`k % 32 < 2`) so that under alternate frames both devices restart it; both devices write it in their own frames. Expected H: `max(k % 32, 1)` steps; the scenario also prints `AFR_EXPECT_OWN scenario=afr_gamelike frame=<k> px0=<8 hex> pxc=<8 hex>`, the pixels when each of two alternating devices reads the history it wrote two frames earlier (`k % 32 / 2 + 1` steps; `WDB_AFR_HISTORY=own`, AFR.md 17.15) | `--gl-history on\|off\|single` |
| 4c | `--gl-history pairs` (ruling 68.10): the ping-pong history of `on` (`hist[k % 2]` from `hist[(k + 1) % 2]`), restarting over two frames (`k % 32 < 2`) as `single`, so that under alternate frames each device restarts its own accumulation. Expected H: `max(k % 32, 1)` steps; `AFR_EXPECT_OWN` gives the pixels when each device copies the half it wrote into the other half on its own card (`WDB_AFR_HISTORY=own_pairs`, AFR.md 17.19): `k % 32 / 2 + 1` steps. `--gl-expect own` makes the application's self-check judge every frame against that picture (`GlOwnJudge`): `AFR_EXPECT` until the first frame that differs, then between `AFR_EXPECT_OWN` and `AFR_EXPECT` (each channel) until the next restart, then `AFR_EXPECT_OWN` exactly; `AFR_SELFCHECK_OWN scenario=afr_gamelike frames=<n> sync_frames=<n> between_frames=<n> own_frames=<n> first_own_frame=<k> own_from=<k> bad=<n> first_bad=<k> bad_frames=<k,...>` (the first eight wrong frames). A missed same-card copy or a copy from the other card after the history went own breaks the last rule | `--gl-history pairs`, `--gl-expect sync\|own` |
| 0d | `--gl-mips on` (ruling 65): two images of 4 mip levels; each frame first blits last frame's base level of the first (whole target) and last level of the second (right half) into the lighting's second input, then writes every level of both with a render-pass clear (each level its own value; transfer commands would be replayed on the device that does not own the frame). Texel (0,0) adds the first's base level, the centre texel the second's last level (`gamelike_logic.h` `gl_mip_read`); the other levels are never read. Not with `--gl-static` | `--gl-mips on\|off` (default off) |
| 0c | `--gl-static on` (ruling 66): an image rendered once, in frame 0's command buffer (a render-pass clear to (4, 8, 12)), added by the lighting pass in every frame: an image written once that must still reach the other device | `--gl-static on\|off` (default off) |
| - | a timestamp pair around the command buffer and the occlusion query, both read when the slot is reused (at least one frame later) | `--gl-queries on\|off` (default on) |

## Self-check

The image of frame k is a function of k (`gamelike_logic.h`): px0 = L0(k) + H(k), pxc = Lc(k) + H(k), where L0 / Lc are a
quarter of afr_draw's clear / quad colours, H(k) = (k % 32 + 1) * (3, 2, 5) the history, and no tile touches texel (0,0) or
the centre texel. Lines, as in `sc_afr_dep.cpp`:

```
AFR_FORMAT scenario=afr_gamelike format=<name> order=<bgra|rgba> srgb=0 extent=<w>x<h> inflight=2
AFR_EXPECT scenario=afr_gamelike frame=<k> px0=<8 hex> pxc=<8 hex>
AFR_SELFCHECK scenario=afr_gamelike frames=<n> bad=<n> first_bad=<k>
AFR_GAMELIKE frames=<n> extent=<w>x<h> present_mode=<m> draws=<n> passes=<n> threads=<n> history=<0|1> upload_mb=<n>
  upload_every=<n> cpu_ms=<f> gpu_ms_target=<f> queries=<0|1> iters=<n> fps=<f> ft_us_avg=<n> ft_us_p50=<n> ft_us_p90=<n>
  ft_us_p99=<n> ft_us_max=<n> rec_us_avg=<n> busy_us_avg=<n> gpu_us_avg=<n> gpu_us_p50=<n> occl_bad=<n> hist_extra=<n>
  rt_layout=<sampled|attachment> load=<dontcare|load> history_mode=<off|pingpong|single> static=<0|1> mips=<0|1>
```

`ft_*`: the application's present-to-present intervals; `rec_us`: CPU time to record a frame (threads included);
`busy_us`: the `--gl-cpu-ms` spin; `gpu_us`: the timestamp pair (0 with `--gl-queries off`); `iters`: the loop count reached
(feed it back as `--gl-iters` for runs with queries off); `occl_bad`: occlusion results that disagree with the quad's pixel
count (precise queries) or are zero (imprecise).

The application's readback (texel (0,0) and the centre texel copied to a host buffer every frame) is on unless
`WDB_SMOKE_SELFCHECK=0`. Under `exec=owner` it is a host read, so the layer runs the frame on both devices (docs/AFR.md
A6): for an AFR measurement turn it off and check the layer's `AFR_FRAME` against `AFR_EXPECT` (`WDB_LOG_LEVEL=debug`).

With `--gl-history on` and `exec=owner` without dependency synchronisation, every frame whose owner did not render the
previous frame shows H one step short (the other device's history writes never reached it): a deterministic wrong pixel.
Measured on the RTX 5080 (one card as both devices, pattern ab): frame 1 px0 `442810ff` against `492a13ff` expected, 30 of
30 B frames wrong; exec=both with `WDB_AFR_VERIFY=1`: 30 of 30 verified, the application's readback right. The same with `--gl-upload-queue second --gl-upload-every 2`: exec=both 30 of 30 verified, mirror and no layer self-check
clean, exec=owner 30 of 30 B frames wrong (the history), no handover failure.

## What routes a frame to both devices (keep these off when measuring exec=owner)

- the application's readback (`WDB_SMOKE_SELFCHECK=0` drops it);
- timestamps (`--gl-queries off`; the layer keeps timestamp work on both devices);
- on lavapipe only, any buffer the GPU writes (its only memory type is host-visible, so the write is readback class): the
  device-local draw copy (`--gl-ring off`) and the upload's texture (`--gl-upload-mb 0`). On the RTX 5080 none of these
  routes a frame to both (AFR_STATS `cbs_both=0` with the ring, the upload and secondaries on).

`AFR_STATS cbs_both` says whether a run really split the work.

## Bench: scripts/test-afr-lavapipe.sh step 22 (128x72, 30 frames)

22.1 no layer (history on, threads 2, upload, two passes; and history off, queries off); 22.2 mirror; 22.3 exec=both +
verify (AFR_FRAME against AFR_EXPECT; the application's readback is off there: on lavapipe under `WDB_TEST_MEM=shadow_cached`
it read zeros with exec=both, an open finding, while on the RTX 5080 it reads the right words); 22.4 exec=owner ab without
dependency synchronisation (`WDB_AFR_DEPSYNC=off`, given since auto became the default, ruling 54): B frames must be WRONG (15 of 15 on lavapipe); 22.5 the same with a `WDB_AFR_PROFILE`
(`image format=R8G8B8A8_UNORM usage_has=color_attachment,sampled policy=transfer`): B frames must be right. (The step was
numbered 19 on its branch; 19-21 were taken in the join, and 22.5 runs since the layer has the P6 profile.)

## Content modes (`--content`, ruling 58)

wdb_smoke's frames are flat colours and a quad, which any coder packs to almost nothing. For honest numbers on packed transfers
(`WDB_AFR_XFER_PACK`, `docs/AFR.md` section 21) the afr draw scenarios (`afr_draw`, `afr_fullsize`, `afr_gpuload`, `afr_deep`
and the others that draw through `run_afr`) take `--content noise|gradient|scene` (default `none`): the frame is then one
full-screen pass of `tools/common/shaders/smoke_content.frag` in place of the quad (after afr_gpuload's load pass), so B renders
it as A does and the handover carries it.

| Mode | What | Bytes sent / raw, B8G8R8A8 (reference coder on the CPU twin's frame 7; 2560x1440 and 3840x2160) |
|---|---|---|
| `noise` | every texel's red, green and blue hashed from (x, y, frame): the worst case | coder 0.781 (every block at full width, plus the headers); step 1 alone 0.750, which `auto` falls back to |
| `gradient` | a smooth horizontal / vertical / diagonal gradient with a 1/16-step hashed dither, scrolling 3 pixels per frame | 0.256 / 0.230 |
| `scene` | five octaves of value noise (160 to 10 pixel features), flat-shaded blocks with hard edges on a 96x72 grid, and 0..7 grain; the camera moves 2 pixels right and 1 down per frame | 0.548 / 0.550 |

The transport's self-test and bench use the CPU generator `src/common/content_gen.h` (the same three kinds, not the same
bytes: its scene codes to 0.561, its gradient to 0.224 at 2560x1440). The scene is the nearest thing to a game frame that can be made without a game; it is not a game, and how real games pack stays
unknown until a game runs with the knob on (`TWO_CARD_DAY.md` row 21). All integer arithmetic: every device writes the same
bytes, which the scenario's self-check (no layer) and `AFR_EXPECT` (`smoke_logic.h` `content_rgb`, the CPU twin) check. UNORM
swapchains only (an SRGB swapchain skips). afr_gamelike has no content mode: its history images are its own accumulation (a
constant plus the quad) and pack far better than a game's would; read its packed numbers as an upper bound.

## Measuring on the real machine

A script like the one the first measurement used (`flock ~/wdb-test/.gpu.lock`, the private manifest, `WDB_GPU_A`,
`WDB_TEST_SAME_DEVICE=1`): for each load point run pass-through (`WDB_ENABLE=0`), mirror (`WDB_MODE=mirror
WDB_TEST_B_EXEC=full`), afr exec=both and afr exec=owner pattern ab, 300 frames at 2560x1440, `--gl-history off
--gl-queries off WDB_SMOKE_SELFCHECK=0`, and read AFR_GAMELIKE plus the layer's final AFR_STATS / AFR_PACE / AFR_LAT.
Load points used (loop counts calibrated with `--gl-gpu-ms` on the RTX 5080 at 2560x1440, pass-through):

| Load point | Arguments |
|---|---|
| CPU-bound | `--gl-cpu-ms 8 --gl-iters 0` |
| balanced | `--gl-cpu-ms 4 --gl-iters 1474` (about 4 ms GPU) |
| GPU-bound | `--gl-cpu-ms 0 --gl-iters 6255` (about 12 ms GPU) |

### RTX 5080, one card as both devices, 2560x1440, immediate, 3000 draws, 4 MiB upload every 4 frames (2026-11-18)

History off, queries off, application readback off; every run passed and every afr run had `cbs_both=0`. Frame times are the
application's present-to-present intervals in ms (p50 / p90 / p99); "rec" is its recording time per frame. Run directories:
`~/wdb-test/gamelike/out/m2/<load>-<mode>/`.

| Load | Mode | fps | ft p50 / p90 / p99 | rec us | handover p50 / p99 ms | AFR_PACE | AFR_LAT render a / b ms |
|---|---|---|---|---|---|---|---|
| CPU | pass-through | 122.7 | 8.1 / 8.2 / 8.3 | 121 | | | |
| CPU | mirror | 116.9 | 8.3 / 9.2 / 9.5 | 255 | | | |
| CPU | afr both | 99.7 | 9.7 / 11.8 / 14.9 | 706 | 1.0 / 2.4 | (none: exec=both) | |
| CPU | afr owner | 116.5 | 8.3 / 9.2 / 9.5 | 265 | 0.6 / 0.6 | w_cpu_bound=142 held=0 | - / 0.6 |
| balanced | pass-through | 239.2 | 4.1 / 4.3 / 5.1 | 120 | | | |
| balanced | mirror | 141.4 | 7.6 / 10.4 / 11.3 | 264 | | | |
| balanced | afr both | 120.0 | 10.9 / 11.7 / 13.9 | 261 | 8.2 / 9.7 | | |
| balanced | afr owner | 206.2 | 4.3 / 5.5 / 8.7 | 262 | 4.1 / 4.4 | w_cpu_bound=142 held=0 | - / 3.5 |
| GPU | pass-through | 82.1 | 11.4 / 13.3 / 13.4 | 181 | | | |
| GPU | mirror | 43.3 | 23.1 / 24.9 / 25.5 | 389 | | | |
| GPU | afr both | 41.8 | 43.8 / 46.9 / 49.0 | 314 | 48.4 / 48.4 | | |
| GPU | afr owner | 80.8 | 11.7 / 15.2 / 24.7 | 369 | 32.8 / 32.8 | held=149 late=1 runts=9 hold p50 0.25 ms | 23.8 / 24.0 |

Reading it (one card plays both devices, so A and B share one GPU: AFR cannot be faster than pass-through here; the table is
what the layer costs per mode):

- CPU-bound: owner costs 5 % (122.7 -> 116.5 fps), mirror the same; exec=both 19 %, with recording time six times
  pass-through's (706 us).
- Balanced: owner costs 14 % (239 -> 206 fps) and its p99 doubles (5.1 -> 8.7 ms); mirror and exec=both run every frame's GPU
  work twice on the one card (141 and 120 fps).
- GPU-bound: owner holds pass-through's rate (82.1 -> 80.8 fps) but its p99 is 24.7 ms against 13.4 (the pacer held 149 of
  150 B frames, 9 runts); exec=both halves the rate and the handover waits 46 ms on average (both devices' work on one GPU).
- Mirror drops calls on B in every load point (`MIRROR_STATS drops_total=1504 drop_missing_on_B=904
  drop_scope_suppressed=600` over 300 frames, the same with and without load): not investigated here, worth a look before
  the two-card runs.
