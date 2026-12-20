# P7: the frame pacer (ARCH D7) and the two-device software ICD (ARCH D9)

Build spec, Stage 2b, 2026-11-17. Two independent packages in one file: **Part A** (pacer) and **Part B** (twin ICD).
Neither depends on the other; they share only the lavapipe bench at the end (Part A's bench steps also run under
Part B's `--twin` mode).

Read with: `design2b/ARCH.md` (D2, D7, D9, F10-F14), `wdb/docs/AFR.md` (A1-A12, F1-F9, addenda), `wdb/docs/DESIGN.md`
invariants 1-22, `research/pacing-and-prior-art.md` sections 9-11. Code references name functions; line numbers in the
snapshot `wt/kit/wdb` are approximate.

Verdicts:

- **Part A**: a header-only pure pacer `src/layer/mirror/afr_pace.h` plus about 120 lines of glue in `afr.cpp`, one
  3-line hook in `sync.cpp submit_impl`, and a list of calls the present thread (deferred-present package, ARCH D2)
  makes. About 1.5 days including the unit tests and bench steps.
- **Part B: GO.** A 300-line C prototype was built and run today in the bench's own Docker image. Under it the
  unmodified Stage 2a layer selects B by the normal two-card rule (`MIRROR_ICD selected=0:1 b_bdf=0000:02:00.0
  match=ok`), decides `topology=TwoCard vm_isolated=yes vm_basis=two_devices b_exec=full` without
  `WDB_TEST_SAME_DEVICE` or `WDB_TEST_B_EXEC`, passes the full mirror smoke list (13 pass), the three AFR scenarios
  under `exec=owner` with every B-owned frame's pixels checked (15/15, 15/15, 15/15, and 30/30 with pattern `b`),
  `exec=both` with `WDB_AFR_VERIFY=1` (`verify_ok=15 verify_mismatch=0`), the B-stall degrade and `WDB_GPU_B=<bdf>`
  selection. Turning it into a test target and bench mode is one day.

---

# Part A. The pacer (ARCH D7)

## A1. What it is, what it is not

The pacer decides, for each frame the layer's present thread is about to present on A, **when** the real
`vkQueuePresentKHR` may be issued. It never reorders, never drops, never delays anything except that one call, and it
never holds a frame longer than one target interval. It is pure: timestamps in, a release time out; it reads no clock,
calls no Vulkan, takes no lock of its own, allocates nothing after construction and uses no libm (the layer must not link
libm, `check-abi.sh`).

It does not: feed back into the application's frame starts (research 9.4, the delay-only completion gate: not built in
Stage 2b, decided later from the `anim_err` statistic it exports), sleep (the present thread sleeps), or hold an A-owned
frame that D2 presents inline (see A3.6 and Objection 1).

## A2. Timestamps and who records them

All times are `mono_ns()` (`common/log.h`, `CLOCK_MONOTONIC`, nanoseconds). The pacer receives them; it never reads the
clock. Frame numbers are `AfrDev::frame` of the presented frame.

| Name | Meaning | Recorded by | When |
|---|---|---|---|
| `t_boundary` | the application's `vkQueuePresentKHR` for frame n entered the layer | deferred-present package, `hw_vkQueuePresentKHR` | first thing in the AFR branch, every present (inline or deferred) |
| `t_kick` | first submit of frame n that the layer forwarded (every submit reaches both devices, F3, so this is the owner's first submit) | this package: `afr::note_kick` in `sync.cpp submit_impl`; read with `afr::take_kick` | first submit after the previous present; 0 if the frame had no submit |
| `t_ready` | frame n's image is complete as far as the present thread can tell: **B-owned**: the CPU wait on B's copy-out fence returned success, plus, on the `memcpy` transport rung, the host copy finished. **A-owned frame queued behind others**: the present thread's non-blocking check of the record's A-side fence succeeded (see A5.3), else the time it dequeued the record (`ready_known=false`) | present thread | before `pace_decide` |
| `t_release` | the present thread (or, for inline frames, the application thread) is about to call A's `vkQueuePresentKHR` | present thread / inline path | immediately before the call, after `aq_mutex` is taken |

`t_kick` fallback inside the pacer: when `t_kick == 0` it uses the previous frame's `t_boundary` (A2 of AFR.md: a submit
belongs to the frame being built, so frame n's work cannot start before present n-1).

## A3. The algorithm

### A3.1 Estimators (updated in `on_release`, never in `decide`)

Per owner d in {A, B}:

```
kick'      = t_kick != 0 ? t_kick : prev_boundary_of_this_frame      // the t_boundary of frame n-1
start      = max(kick', last_ready[d])                               // the card was busy with its previous frame
service    = t_ready - start            (only if ready_known and t_ready > start)
if samples[d] == 0:          S[d] = service
else:
    service = min(service, outlier_mult * S[d])                      // 3x clamp: one stall cannot blow up I
    S[d]    = S[d] + (service - S[d]) / 2^ema_shift                  // signed 64-bit arithmetic, weight 1/8
samples[d] = min(samples[d] + 1, 0xFFFF)
last_ready[d] = t_ready                 (whenever ready_known, even if no sample was taken)
```

Target interval:

```
I = (samples[A] >= warmup ? max(S[A], S[B]) : S[B]) / 2              // see Objection 2
I = min(I, max_interval_ns)                                          // 100 ms: the absolute hold cap
```

Application cadence (updated in `on_boundary`, every present on the device, inline or deferred):

```
c_app = EMA(t_boundary(n) - t_boundary(n-1)), weight 1/8, first sample taken as is; c_samples++
gpu_bound = force_gpu_bound || (c_samples >= warmup && c_app * 1000 < gpu_bound_pm * I)     // gpu_bound_pm = 1100
```

The research's `depth >= 1` term is dropped (Objection 3).

### A3.2 Release rule (`decide`)

Inputs: the frame (`FrameIn`), whether the next queued frame is already ready (`next_ready`). The first rule that
applies wins; `why` records it.

| # | Condition | Release at | `why` |
|---|---|---|---|
| 1 | mode is `off` (knob, or AFR turned off on the device) | `t_ready` | `off` |
| 2 | the pattern is not a strict alternation (`ab` or `ba`) | `t_ready` | `pattern` |
| 3 | no previous release since the last reset, or `samples[B] < warmup` (8) | `t_ready` | `warmup` |
| 4 | `t_ready > prev_release + late_mult * I` (late_mult 2) | `t_ready` | `late` |
| 5 | not `gpu_bound` | `t_ready` | `cpu_bound` |
| 6 | `next_ready` | `t_ready` | `next_ready` |
| 7 | otherwise | `max(t_ready, min(prev_release + I * alpha_pm / 1000, t_ready + I))` with `alpha_pm = 900` | `metered` |

Bounds that every decision satisfies (unit-tested as properties):

- `release_at >= t_ready` (never early),
- `release_at <= t_ready + I <= t_ready + max_interval_ns` (never longer than one interval, never longer than 100 ms),
- a re-decision for the same frame never moves `release_at` later: `decide` keeps the pending frame's earliest
  `release_at` and returns `min(previous, new)`; `why` becomes the new reason only when it moved the time earlier.

The actual release is `max(now, release_at)`: if the present thread reaches the frame after `release_at` it presents at
once. Order is the queue's (F12): the pacer only ever delays the head of the queue.

### A3.3 Release bookkeeping (`on_release`)

```
if prev_release set:
    d = t_release - prev_release
    ft_all.record(d); (owner == B ? ft_b : ft_a).record(d); win_ft.record(d)
    if prev_d set: alt_num += |d - prev_d|; alt_den += d; win_alt_num/den likewise
    if I > 0 and 4*d < I: runts++
    if prev_boundary_rel set: anim_err.record(| (t_boundary - prev_boundary_rel) - d |)
    prev_d = d
hold = t_release > t_ready ? t_release - t_ready : 0 ; hold_hist.record(hold); win_hold.record(hold); hold_sum += hold
if why == metered and release_at > t_ready: held++
by_why[why]++ ; releases++ ; releases_a or releases_b ++
if why == late: late++
update estimators (A3.1) when ready_known
prev_release = t_release ; prev_boundary_rel = t_boundary ; pending decision cleared
```

`on_inline` is `on_release` with `why = inline`, `ready_known = false` and `t_ready = t_release`: it moves
`prev_release` (the next B frame is metered against it) and records intervals, but takes no service sample and counts no
hold.

### A3.4 Flush

`flush()` makes the pending decision "release now": the present thread calls it when it must drain (swapchain destroy or
`oldSwapchain` replacement, `vkDeviceWaitIdle`, device destroy, AFR turned off, B degraded with records queued, shutdown).
The frame is then released with `why = flush`.

### A3.5 Resets

| Event | Call | Effect |
|---|---|---|
| drain finished for `vkDeviceWaitIdle` / `vkQueueWaitIdle` on the present queue | `reset(Reset::Soft)` | forgets `prev_release`, `prev_d`, `prev_boundary_rel`, the c_app chain's previous boundary and `last_ready[*]`; keeps `S[*]`, `samples[*]`, `c_app`. No interval spans the idle period. |
| a swapchain with proxies is destroyed or replaced (after its drain); a new swapchain gets proxies | `reset(Reset::Hard)` | Soft plus `S[*] = 0`, `samples[*] = 0`, `c_app = 0`, `c_samples = 0`: warm-up again (8 B frames) |
| AFR turned off on the device (`afr::turn_off`, any reason, B degrade included) | `set_off()` | Hard reset and mode `off` for good (F7: AFR never comes back) |

`resets_soft` and `resets_hard` count them.

### A3.6 Which frames are metered

Only frames the present thread presents: every B-owned frame, and every A-owned frame that D2 queued behind records
already in the queue. An A-owned frame that D2 presents inline from the application's thread is recorded (`on_inline`)
and never held: holding it would block the application's queue thread (research, "Do not" 1) and its ready time is not
known there. Whether this suffices is a two-card measurement (`inline_a`, `ft_a_*` against `ft_b_*`, `alt_pm`);
Objection 1 says what to build if it does not.

### A3.7 Parameters (compile-time defaults in `pace::Params`; not knobs)

`alpha_pm 900`, `ema_shift 3`, `outlier_mult 3`, `warmup 8`, `late_mult 2`, `gpu_bound_pm 1100`,
`max_interval_ns 100'000'000`. Reason they are not knobs: the two-card day measures them through the statistics and a
rebuild is minutes; knobs would multiply the bench matrix. The only knobs are A6's.

## A4. Data structures: `src/layer/mirror/afr_pace.h` (new, header-only, pure)

Includes only `<atomic> <cstdint> <optional> <string_view>`. Namespace `wdb::mirror::afr::pace`. Must compile with
GCC 10.3 C++20 and `-Wall -Wextra -Wpedantic -Wshadow -Wconversion` (cast explicitly), and AppleClang (unit tests on
macOS).

```cpp
enum class Mode : uint8_t { Auto, Off };
std::optional<Mode> parse_mode(std::string_view s);   // "auto" | "off"; anything else nullopt
const char* to_string(Mode m);                       // "auto" | "off"

enum class Why : uint8_t { Metered, Off, Pattern, Warmup, Late, CpuBound, NextReady, Flush, Inline, kCount };
const char* to_string(Why w);  // "metered" "off" "pattern" "warmup" "late" "cpu_bound" "next_ready" "flush" "inline"

enum class Reset : uint8_t { Soft, Hard };

struct Params {
    uint32_t alpha_pm = 900, ema_shift = 3, outlier_mult = 3, warmup = 8, late_mult = 2, gpu_bound_pm = 1100;
    uint64_t max_interval_ns = 100'000'000;
    bool force_gpu_bound = false;  // WDB_TEST_PACE_FORCE (benches only)
};

struct FrameIn {
    uint64_t frame = 0;
    uint8_t owner = 0;          // 0 = A, 1 = B
    uint64_t t_boundary = 0;
    uint64_t t_kick = 0;        // 0 = unknown
    uint64_t t_ready = 0;
    bool ready_known = false;
};

struct Decision {
    uint64_t release_at = 0;
    uint64_t interval_ns = 0;   // I at decision time (0 during warm-up)
    Why why = Why::Off;
};

// Fixed linear histogram for frame-scale durations: 400 buckets of 250 us (0..100 ms) plus one overflow bucket.
// Single writer (calls are serialised by AfrDev::pace_mu), lock-free readers (log_stats); relaxed atomics; a reader may
// see a sample half-recorded, which only ever skews a percentile by one sample.
class IntervalHist {
public:
    static constexpr uint32_t kBuckets = 401;
    static constexpr uint64_t kBucketNs = 250'000;
    void record(uint64_t ns);
    uint64_t count() const;
    uint64_t max_ns() const;
    uint64_t sum_ns() const;
    uint64_t percentile_ns(uint32_t pct) const;  // upper edge of the bucket holding rank ceil(n*pct/100), clamped to max; 0 when empty
    void clear();                                 // window histograms: exchange(0) bucket by bucket
};

struct PaceStats {              // everything AFR_PACE prints; written under pace_mu, read lock-free
    std::atomic<uint64_t> releases{0}, releases_a{0}, releases_b{0}, held{0}, late{0}, runts{0};
    std::atomic<uint64_t> by_why[static_cast<size_t>(Why::kCount)]{};
    std::atomic<uint64_t> hold_sum_ns{0}, alt_num_ns{0}, alt_den_ns{0};
    std::atomic<uint64_t> resets_soft{0}, resets_hard{0};
    IntervalHist ft_all, ft_a, ft_b, hold, anim_err;           // cumulative
    IntervalHist win_ft, win_hold;                             // since the previous AFR_PACE line
    std::atomic<uint64_t> win_alt_num_ns{0}, win_alt_den_ns{0}, win_releases{0};
    // gauges, refreshed by every decide/on_release
    std::atomic<uint64_t> g_interval_ns{0}, g_svc_a_ns{0}, g_svc_b_ns{0}, g_c_app_ns{0};
    std::atomic<uint32_t> g_samples_a{0}, g_samples_b{0};
    std::atomic<uint8_t> g_gpu_bound{0}, g_last_why{0};
};

class Pacer {
public:
    Pacer(Mode m, bool alternating, Params p = {});
    void on_boundary(uint64_t t_boundary);
    Decision decide(const FrameIn& f, bool next_ready);
    void flush();                                              // pending decision -> release now, why=flush
    void on_release(const FrameIn& f, uint64_t t_release, Why why);
    void on_inline(const FrameIn& f, uint64_t t_release);
    void reset(Reset r);
    void set_off();
    Mode mode() const;
    PaceStats& stats();
    const PaceStats& stats() const;
private:
    // Plain fields (serialised by the caller): Params p_; Mode mode_; bool alternating_;
    // int64_t S_[2]; uint32_t samples_[2]; uint64_t last_ready_[2]; uint64_t c_app_; uint32_t c_samples_;
    // uint64_t prev_boundary_ (for c_app), prev_frame_boundary_ (kick fallback), prev_release_ (0 = none),
    // prev_d_ (0 = none), prev_boundary_rel_; bool pending_; uint64_t pending_frame_, pending_release_at_; Why pending_why_;
    PaceStats st_;
};
```

`PaceStats` is about 3.2 KB per histogram, 7 histograms, ~23 KB per device; `Pacer` is heap-allocated once at
`afr::device_created` (F9: nothing in the present path allocates).

## A5. Integration

### A5.1 Ownership and locking

- `AfrDev` gains: `std::atomic<uint64_t> kick_ns{0}`, `std::mutex pace_mu`, `pace::Pacer* pacer = nullptr` (owned,
  deleted in `afr::device_free`).
- Every `Pacer` method is called with `AfrDev::pace_mu` held, and only through the `afr::pace_*` wrappers below.
  `pace_mu` is a **leaf lock**: nothing else is locked while it is held, and it is never held across a wait, a sleep, a
  Vulkan call or a log call that may block (the DEBUG `AFR_PACE_FRAME` line is formatted from a copy after unlock). It is
  taken from the application's thread (`pace_boundary`, `pace_inline`) and the present thread; hold times are
  sub-microsecond.
- `log_stats` reads `PaceStats` without the lock (atomics). The window histograms are cleared by the reader
  (`clear()`), the only reader-side write.

### A5.2 Functions to add (`afr.h` declarations, `afr.cpp` definitions)

```cpp
// sync.cpp submit_impl, after `route` is computed, when route != Route::Mirror (F1: nothing under Mirror):
void note_kick(MDev& md);            // if kick_ns == 0: CAS 0 -> mono_ns()  (one relaxed load per submit otherwise)
// Deferred-present package, building the record of a present (inline or deferred): the frame's kick, reset to 0.
uint64_t take_kick(MDev& md);        // kick_ns.exchange(0)
bool pace_enabled(const MDev& md);   // md.afr && md.afr->pacer
void pace_boundary(MDev& md, uint64_t t_boundary);
pace::Decision pace_decide(MDev& md, const pace::FrameIn& f, bool next_ready);
void pace_released(MDev& md, const pace::FrameIn& f, uint64_t t_release, pace::Why why);   // + DEBUG AFR_PACE_FRAME
void pace_inline(MDev& md, const pace::FrameIn& f, uint64_t t_release);                     // + DEBUG AFR_PACE_FRAME
void pace_flush(MDev& md);
void pace_reset(MDev& md, pace::Reset r);
```

All are no-ops (or return `{f.t_ready, 0, Why::Off}`) when `md.afr == nullptr` or `md.afr->pacer == nullptr`.

Changes to existing functions:

- `afr::parse_options`: `Options::pace` (`pace::Mode`, from `WDB_AFR_PACE`, default `auto`; malformed: one WARN, keep
  default) and `Options::pace_force` (`WDB_TEST_PACE_FORCE`, bool, default false). Both keys go into the known-key table
  of `src/common/config.cpp` (otherwise `unknown environment variable` warnings) with one-line descriptions.
- `afr::device_created`: when AFR is on and `opt.exec == Exec::Owner`, `md.afr->pacer = new pace::Pacer(opt.pace,
  alternating, params)` with `alternating = (opt.pattern.len == 2 && (opt.pattern.bits == 0b10 || opt.pattern.bits ==
  0b01))` and `params.force_gpu_bound = opt.pace_force`; then one INFO line `AFR_PACE_INIT` (A7). No pacer under
  `exec=both`, in mirror mode, or when AFR starts off.
- `afr::turn_off`: after the successful compare-exchange, `pace_mu` + `pacer->set_off()` (before the `AFR_OFF` log
  call; leaf lock, no log under it).
- `afr::log_stats`: after the `AFR_STATS` line, when `a->pacer`, one `AFR_PACE` line (A7). `AFR_STATS` itself is not
  changed (F14).
- `common/log.cpp cap_exempt`: `AFR_PACE ` and `AFR_PACE_INIT ` continue past the log cap (next to `AFR_STATS `).
- `afr::device_free`: `delete a->pacer`.

### A5.3 What the present thread must do (interface required from the deferred-present package, ARCH D2)

The present thread is the only caller of `pace_decide` / `pace_released` / `pace_flush`. Its per-record loop, as far as
the pacer is concerned:

```
rec   = head of the queue
...   wait for B's copy-out fence (B-owned), bounded and sliced (F13); on the memcpy rung do the host copy
f     = {rec.frame, rec.owner, rec.t_boundary, rec.t_kick, t_ready, ready_known}
nr    = next_ready(rec)                                     // non-blocking, see below
d     = pace_decide(md, f, nr)
while mono_ns() < d.release_at:
    cv.wait_until(queue_lock, d.release_at)                 // the queue's own condition variable
    if flush requested (drain, destroy, AFR off, shutdown):  pace_flush(md); break
    if a record was pushed:  d = pace_decide(md, f, next_ready(rec))   // can only move earlier
take aq_mutex(present queue)
t_release = mono_ns(); copy-in submit (B-owned), real vkQueuePresentKHR
release aq_mutex
pace_released(md, f, t_release, d.why or Why::Flush if flushed)
```

- `next_ready(rec)`: there is a record after `rec`, and it is ready: B-owned -> `GetFenceStatus` on its B copy-out fence
  is `VK_SUCCESS` (a B call: gated on `b_usable()`, through `dtab(&md, 1)` in `BSanctioned`; no queue, so no
  `bq_mutex`); A-owned -> its A-side fence (below) is signalled, or `true` when it has none.
- `t_ready` for an A-owned record queued behind others: D2 consumes the application's present semaphores on A with a
  small wait-only submit inside the application's call (F11). That submit must carry a fence anyway (to know when its
  command buffer / layer semaphore can be reused); the present thread's `t_ready` for the record is the time
  `GetFenceStatus` on it first returned success (polled at dequeue; `ready_known = true`). If the package does not give
  that submit a fence, `t_ready` = dequeue time and `ready_known = false` (no A service sample: the pacer then runs on
  `S_B` alone, which is the expected steady state anyway, Objection 2).
- The hold is the **only** place the present thread sleeps for pacing. It holds the queue lock only inside
  `wait_until` (the standard condition-variable pattern), never `aq_mutex` or `bq_mutex` while holding.
- Flush points the present thread honours (D2 already drains on them): swapchain destroy / `oldSwapchain`, device
  wait-idle, device destroy, AFR off, B degrade with records queued, layer shutdown. After a destroy/recreate drain it
  calls `pace_reset(md, Reset::Hard)`; after a wait-idle drain `pace_reset(md, Reset::Soft)`.
- Inline present path (application thread, D2's "A-owned frame with nothing deferred"): `t_boundary` taken on entry;
  `pace_boundary(md, t_boundary)` for **every** present (inline or queued) on entry; `rec.t_kick = take_kick(md)`;
  after taking `aq_mutex` and immediately before A's `vkQueuePresentKHR`: `t_release = mono_ns()`; after it
  `pace_inline(md, {frame, 0, t_boundary, t_kick, t_release, false}, t_release)`.
- The HUD draw (research 9.6) stays wherever the deferred-present package puts it; the pacer does not care, but the
  HUD's extra submit must be issued after the hold, not before (it is part of the release).

### A5.4 What D7 changes nowhere else

No codegen change, no new Vulkan call, no change to routing, to `AFR_STATS`, to `AFR_INIT`, `AFR_FRAME` or
`MIRROR_*` lines.

## A6. Knobs

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_PACE` | `auto` | `auto`: the release rule of A3.2. `off`: every frame released when ready (`why=off`); statistics still collected, so `off` against `auto` is the A/B comparison on hardware. |
| `WDB_TEST_PACE_FORCE` | `0` | testing: treat the pair as GPU-bound always (A3.1), so lavapipe, whose A and B share CPU cores, actually meters. Never in a kit run. |

Both have rows in `docs/AFR.md` section 3 (docs package) and in `config.cpp`'s known keys.

## A7. Log lines (exact formats)

INFO, once per device at creation, only when the pacer exists:

```
AFR_PACE_INIT dev=D<n> mode=<auto|off> alternating=<0|1> force=<0|1> alpha_pm=900 warmup=8 max_interval_us=100000
```

INFO, next to every `AFR_STATS` line (periodic, forced, destroy), only when the pacer exists:

```
AFR_PACE why=<periodic|forced|destroy> dev=D<n> mode=<auto|off> I_us=<n> svc_a_us=<n> svc_b_us=<n> samples_a=<n>
samples_b=<n> c_app_us=<n> gpu_bound=<0|1> releases=<n> releases_a=<n> releases_b=<n> held=<n> late=<n> runts=<n>
w_metered=<n> w_off=<n> w_pattern=<n> w_warmup=<n> w_late=<n> w_cpu_bound=<n> w_next_ready=<n> w_flush=<n> w_inline=<n>
resets_soft=<n> resets_hard=<n> hold_us_avg=<n> hold_us_p50=<n> hold_us_p99=<n> hold_us_max=<n> ft_us_p50=<n>
ft_us_p95=<n> ft_us_p99=<n> ft_us_max=<n> ft_a_us_p50=<n> ft_a_us_p99=<n> ft_b_us_p50=<n> ft_b_us_p99=<n> alt_pm=<n>
anim_err_us_p50=<n> anim_err_us_p99=<n> win_releases=<n> win_ft_us_p50=<n> win_ft_us_p99=<n> win_alt_pm=<n>
win_hold_us_p99=<n>
```

(one line; wrapped here). `alt_pm = 1000 * alt_num / alt_den` (0 when `alt_den == 0`): 0 is even, 1750 is the 2 ms /
30 ms pattern. `ft_a` are intervals that end in an A-owned release. The `win_*` fields cover the frames since the previous
`AFR_PACE` line of the process and are cleared when printed. Fields are only ever appended.

DEBUG, one per release (present thread and inline path), formatted after `pace_mu` is released:

```
AFR_PACE_FRAME frame=<n> owner=<a|b> why=<why> I_us=<n> ready_us=<n> hold_us=<n> interval_us=<n> lat_us=<n>
```

`ready_us = t_ready - t_boundary` (0 when not known), `hold_us = t_release - t_ready`, `interval_us = t_release -
previous t_release` (0 after a reset), `lat_us = t_release - t_boundary`.

## A8. What stays byte-for-byte the same (F1, F14) and how it is proven

- Mirror mode, `exec=both`, and AFR off at creation: no pacer object, no `AFR_PACE*` lines, `note_kick` not reached
  (`Route::Mirror`), `take_kick`/`pace_*` are no-ops. Proven by the existing bench steps (mirror bench and afr steps
  2-4 unchanged and green) plus one new assertion in each: `grep -c 'AFR_PACE' == 0` in every mirror, `exec=both` and
  record-only log.
- `AFR_STATS`, `AFR_INIT`, `AFR_FRAME`, `AFR_OFF` lines are unchanged: the pacer prints only its own lines.
- `submit_impl` under `Route::Mirror` is unchanged: the `note_kick` call sits behind `route != Route::Mirror`.

## A9. Tests

### A9.1 Unit tests: `tests/unit/test_afr_pace.cpp` (doctest, in `wdb_unit_tests`, pure, any host)

A small trace driver in the test file: `struct Sim` that, given per-frame owner service times, an application cadence
`c`, a frame-latency limit `L` (the application cannot present frame n before frame n-L was released) and a handover
cost `X` for B frames, produces `t_boundary`, `t_kick`, `t_ready` for each frame, calls `on_boundary`, `decide` (with
`next_ready` computed from the simulated queue), releases at `max(sim_now, release_at)` and calls `on_release` /
`on_inline` (A frames inline when the simulated queue is empty, as D2 does). All times integer ns. Seeded LCG for jitter,
deterministic.

| Test | Trace | Assertions |
|---|---|---|
| `parse` | `parse_mode` on "auto", "off", "", "Auto", "x"; `to_string(Why)` for every value | exact strings; nullopt for the last three |
| `bunched pairs` | A and B 32 ms each, B ready 2 ms after A (the AMD 30/2 pattern), GPU-bound, L=3, 200 frames | after frame 20: every release interval in [0.45, 0.55] x 16 ms; `alt_pm < 150` for frames 20-200 (cumulative alt from a stats snapshot at frame 20 subtracted); `held > 0`; pace `off` on the same trace: `alt_pm > 1500` |
| `uneven service` | S_A 20 ms, S_B 26 ms (X = 6 ms), GPU-bound | `I` converges to 13 ms +- 0.5; every hold `<= I`; intervals alternate no worse than 45/55 after warm-up |
| `warm-up` | first 8 B frames | `why == warmup`, `release_at == t_ready`; frame 9 B may meter |
| `late frame` | steady, then one B frame ready 3 x I after the previous release | that frame `why == late`, released at `t_ready`; the next frame's hold `<= I`; `late == 1` |
| `cpu-bound stretch` | GPUs 10 ms, application cadence 40 ms for 100 frames, then 8 ms for 100 | first stretch: no `metered` after warm-up (`cpu_bound`), all holds 0; second: `metered` resumes within 24 frames of the switch |
| `stall` | one B frame takes 500 ms | `why == late` for it; `S_B` after it `<= 1.25 x` its value before (3x clamp, weight 1/8); `I <= max_interval`; within 30 frames `I` is back within 10 % |
| `next ready` | the frame after the head is already ready when `decide` runs | `why == next_ready`, no hold |
| `re-decision` | `decide` twice for one frame, second with `next_ready = true` | second `release_at <= first`; `why` becomes `next_ready`; a second call without change returns the same time |
| `flush` | `decide` (metered, in the future), then `flush()`, then `on_release(..., Why::Flush)` | `by_why[flush] == 1`; no interval recorded across a subsequent `reset(Soft)` |
| `pattern` | `alternating = false` | every decision `why == pattern`, no hold |
| `off` | mode `off`; then `set_off()` on an `auto` pacer mid-trace | all `why == off`, holds 0, statistics still counted; `set_off` also zeroes `samples` |
| `resets` | `reset(Soft)` mid-trace, later `reset(Hard)` | after Soft: `S` and samples kept, the next decision is `warmup` (no previous release), the one after may meter, no interval spans the reset; after Hard: `S == 0`, samples 0, 8 B frames of `warmup`; `resets_soft/hard` counts |
| `inline A` | D2's shape: A frames inline, B frames through the thread | `w_inline == releases_a`; B frames metered against the inline release; `samples_a == 0`; `I == S_B / 2` |
| `bounds property` | 20 000 frames of random traces (service 2-60 ms, cadence 1-80 ms, random stalls 0.5 %, random `next_ready`) | for every decision: `release_at >= t_ready`; `release_at <= t_ready + interval_ns`; `interval_ns <= 100 ms`; release times monotone; re-decisions never later |
| `alt arithmetic` | feed releases with intervals 30, 2, 30, 2 ms ... | `alt_pm == 1750`; ft_a / ft_b split by owner; `runts` counts the 2 ms ones once `I` is 16 ms |
| `histogram` | `IntervalHist` with known samples, overflow (> 100 ms), empty, `clear()` | percentile edges, max clamp, overflow bucket, zero after clear |

### A9.2 lavapipe bench: new step 7 in `scripts/test-afr-lavapipe.sh` (afr env as today; also under Part B's `--twin`)

lavapipe proves ordering and bounds only (research 11); every timing assertion carries slack for a busy CI host.

| Sub | Run | Assertions from the layer log |
|---|---|---|
| 7.1 | each afr scenario, `exec=owner`, pattern `ab`, `WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1`, 60 frames | `AFR_PACE_INIT ... mode=auto alternating=1 force=1`; final `AFR_PACE`: `releases == AFR_STATS frames`, sum of `w_*` == `releases`; every `AFR_PACE_FRAME`: frame numbers strictly increasing, `hold_us <= I_us + 5000`, `hold_us <= 105000`; the scenario passes with today's pixel checks (`AFR_FRAME` px == `AFR_EXPECT`) |
| 7.2 | afr_clear, `WDB_AFR_PACE=off` | every `AFR_PACE_FRAME why` in {off, inline, flush}; `held=0`; pixel checks pass |
| 7.3 | the 6.1 stall (`WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000`) with `WDB_AFR_PACE=auto WDB_TEST_PACE_FORCE=1` | scenario passes inside the step timeout (no hang, F13); `AFR_OFF`; no `AFR_PACE_FRAME ... why=metered` after the `AFR_OFF` line; final `AFR_PACE mode=off` |
| 7.4 | afr_draw, pattern `aab` | `AFR_PACE_INIT ... alternating=0`; every frame `why` in {pattern, inline, flush} |
| 7.5 | (assertions added to existing steps 3, 4 and the mirror bench) | no `AFR_PACE` text in any mirror, `exec=both` or AFR-off log (F14) |

If the deferred-present package adds a swapchain-recreate scenario (`afr_resize` or similar), add: `resets_hard >= 1`
and no `AFR_PACE_FRAME interval_us` above 105000 right after the recreate.

### A9.3 One RX 9070 XT (two devices on one card)

Stage 2 kit, `WDB_MODE=afr WDB_AFR_EXEC=owner WDB_TEST_B_EXEC=full` (as the kit forces today), vkcube and the afr
scenarios windowed on the 165 Hz monitor, then Darktide if the kit runs it, each with `WDB_AFR_PACE=auto` and `=off`,
60 s each. One card cannot show pacing quality (A and B share one graphics engine), so it must show:

1. No hang, no `AFR_OFF reason=handover` caused by pacing, `AFR_PACE` present with `releases` equal to the presents.
2. Bounds: `hold_us_max <= I_us` at the final line (plus 2 ms scheduler slack); `w_late` small (< 1 %).
3. Regime: `gpu_bound` and `w_cpu_bound` agree with the HUD's GPU-busy reading (vkcube at 165 Hz is CPU/vsync bound:
   expect `cpu_bound` dominant; the GPU-heavy afr scenario at high resolution: expect `metered`).
4. `auto` does not make things worse: `ft_us_p99` and `win_ft_us_p99` with `auto` within 10 % of `off`, `alt_pm` with
   `auto` <= `off`.
5. Data for later: `svc_a_us`/`svc_b_us` (S_A is 0 where every A frame went inline: confirms Objection 2's premise),
   `w_inline` share.

### A9.4 Only two cards can show

Whether `alt_pm` reaches <= 150 and `hold_us_p99 <= 0.5 I` in steady GPU-bound play; whether metering B alone is enough
(`ft_a_us_p99` against `ft_b_us_p99`, Objection 1); whether S_A matters for I; whether `anim_err_us_p99 <= 0.25 I`
(else research 9.4's completion gate); whether `alpha 0.9` costs throughput (`releases` per second `auto` vs `off`).

## A10. Build order (each commit keeps every bench green)

1. `afr_pace.h` (all of A4) + `tests/unit/test_afr_pace.cpp` + CMake entry for the test file. No layer change. ctest green.
2. Knobs (`parse_options`, `config.cpp` keys), `AfrDev` fields, `afr::pace_*` / `note_kick` / `take_kick` wrappers,
   pacer construction in `device_created`, `set_off` in `turn_off`, `AFR_PACE_INIT` / `AFR_PACE` lines, `cap_exempt`.
   The `note_kick` call in `submit_impl`. Nothing calls `pace_decide` yet: `AFR_PACE` shows zero releases. Benches green;
   add A9.2 step 7.5 assertions (no `AFR_PACE` outside exec=owner).
3. After the deferred-present package's present thread lands: the calls of A5.3 in its loop and inline path. Bench
   step 7.1-7.4.
4. Kit: `scripts/run_stage2.sh` gains the `WDB_AFR_PACE=auto|off` pair of runs; `tools/log2summary.py` learns the
   `AFR_PACE` fields (docs package or this one, whoever owns the kit at that time).

Commits 1 and 2 do not wait for any other package.

## A11. Interfaces

Offered:

- `afr_pace.h`: `pace::Mode`, `pace::Why`, `pace::Reset`, `pace::Params`, `pace::FrameIn`, `pace::Decision`,
  `pace::Pacer`, `pace::IntervalHist`, `pace::PaceStats`, `pace::parse_mode`.
- `afr.h`: `note_kick`, `take_kick`, `pace_enabled`, `pace_boundary`, `pace_decide`, `pace_released`, `pace_inline`,
  `pace_flush`, `pace_reset`; `Options::pace`, `Options::pace_force`; `AfrDev::pacer`, `AfrDev::pace_mu`,
  `AfrDev::kick_ns`.
- Log lines `AFR_PACE_INIT`, `AFR_PACE`, `AFR_PACE_FRAME`.

Needed:

- From the deferred-present package (D2): the loop and inline-path calls of A5.3; `rec.t_boundary`, `rec.t_kick`,
  `rec.frame`, `rec.owner` in its record; a non-blocking `next_ready` check; a fence on the A-side wait-only submit of a
  deferred A frame (optional, improves S_A); flush/reset calls at its drain points; the hold done on its queue condition
  variable with no layer lock held other than the queue lock inside `wait_until`.
- From the transport package (D3): nothing; on the `memcpy` rung the present thread includes the host copy in
  `t_ready`.
- From the routing package owner of `sync.cpp submit_impl`: the one `note_kick` call (or permission to add it).

## A12. Risks

- **Inline A frames are not metered** (A3.6). If the two-card data shows B-to-A bunching, metering needs A frames on
  the present thread too, with a fence for their ready time. Measured, not guessed (Objection 1).
- `t_ready` of B frames includes the CPU wake-up of the fence wait (micro- to sub-millisecond); harmless at frame scale.
- `c_app` from present-call intervals is distorted when the application blocks inside the layer's present (D2 depth
  bound): those boundaries arrive at release cadence, which reads as GPU-bound; correct conclusion, slightly late.
- `WDB_TEST_PACE_FORCE` left set in a kit run would meter a CPU-bound game: holds stay bounded by I, cost is latency
  only. The kit scripts must not export it (assert in `run_stage2.sh`).
- Multi-swapchain applications: one pacer per device meters the frame as a whole; the per-record decision covers all
  its swapchains. Fine for games; a tool presenting two windows at different rates would be `cpu_bound` (no harm).

---

# Part B. The two-device software ICD (ARCH D9): GO

## B1. Evidence (prototype run today)

Prototype: `design2b/exp/P7/twin/twin_icd.c` (297 lines of C), manifest `design2b/exp/P7/twin/twin_icd.json`, driven by
`design2b/exp/P7/run1.sh` .. `run5.sh` in the bench's own image `wdb-mirror-lavapipe:72f3be6ed2` (Debian trixie
arm64, Mesa 25.0.7 lavapipe, loader 1.4.309), against a copy of the snapshot built in `design2b/exp/P7/build`. Logs are
in `design2b/exp/P7/logs/<label>/`.

| Check | Result |
|---|---|
| `VK_ICD_FILENAMES=twin.json vulkaninfo --summary` | `GPU0 llvmpipe ... [twin 0] deviceUUID ...5430`, `GPU1 ... [twin 1] ...5431`, `pciBus 1` / `2` |
| same with `WDBTWIN_LVP_B=<copy of libvulkan_lvp.so>` (device 1 in a second library copy) | same two devices |
| Layer bring-up, mirror (`run1.sh`, no `WDB_TEST_SAME_DEVICE`) | `MIRROR_ICD path=.../libwdb_twin_icd.so iface=7 selected=0:1 b_bdf=0000:02:00.0 match=ok`; `MIRROR_ICD_DIAG ... select_how=bdf b_how=rule icds_loaded=3`; memtype/heap identical |
| Topology | `topology=TwoCard same_physical=0 vm_isolated=yes vm_basis=two_devices ... b_exec=full ... host_rung=shadow hostptr=yes dmabuf=no/VK_ERROR_OUT_OF_DEVICE_MEMORY lavapipe=1 isolate=off` |
| `MIRROR_BUDGET` | `pct=100 same_device=0` (same-device mode halves it) |
| Mirror smoke list, `WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 WDB_TEST_MEM=shadow_cached,noncoherent` | `SMOKE_RESULT pass=13 fail=0 skip=1` (hostmem skips under `noncoherent`, as on the same-device bench); `b_submits == a_submits`, `drops_total=0` |
| Same, B auto (no `WDB_TEST_B_EXEC`) | pass=13; `b_exec=full` decided by TwoCard |
| Same, second library copy | pass=13 |
| Same, `WDB_TEST_MEM=hostptr` | pass=14 (hostmem included) |
| Same with `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` | pass=13, `vvl_loaded=1 errors=0` on every scenario |
| AFR `exec=owner` `ab`: afr_clear / afr_draw / afr_inflight (xvfb, 30 frames) | pass; `handovers=15 handover_fail=0`; B-owned `AFR_FRAME px0` == `AFR_EXPECT`: 15/15 each |
| AFR pattern `b` | 30/30 |
| AFR `exec=both WDB_AFR_VERIFY=1` afr_draw | `verify_ok=15 verify_mismatch=0` |
| AFR in the second library copy | 15/15 |
| B stall (`WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000`) | pass; `MIRROR_B_DEGRADED reason=handover_timeout`, `AFR_OFF reason=handover frame=1` |
| `WDB_GPU_B=0000:02:00.0` | `b_how=bdf`, AFR 15/15 |

Two crashes were met and fixed on the way, both of which the spec below covers: lavapipe's GIPA returns `NULL` for
physical-device functions when asked with a null instance (use the device's own lavapipe instance), and the loader calls
`vkCreateDebugReportCallbackEXT` on the ICD instance (every instance-handle function must be intercepted, B3.2).
Cost so far: about two hours. Remaining work: a CMake target, the knobs below, fault injection, bench integration: one
day.

## B2. How the layer finds B, and what a twin must therefore present

From `icd.cpp bring_up_icd`, `select_icd`, `select_b`, `compare_identity`, `same_physical_device`:

1. Candidates are the objects **already loaded in the process** that export `vk_icdNegotiateLoaderICDInterfaceVersion`
   and `vk_icdGetInstanceProcAddr` (`dl_iterate_phdr` + `dlopen(RTLD_NOLOAD)`), deduplicated by GIPA. With the twin as
   the only manifest, the loader loads the twin, the twin loads lavapipe (and the optional copy): `icds_loaded=3`. The
   layer creates a private instance on each.
2. `select_icd`: rank 2 for an ICD that enumerates A itself (same PCI address, else deviceUUID), rank 1 for one that only
   shares A's driver (driverID, driverUUID). **The twin must change both devices' deviceUUID**, otherwise plain lavapipe
   (also loaded) enumerates a device with A's UUID and could win. It must keep driverID and driverUUID (`driver_matches`).
3. `select_b`: `WDB_GPU_B` by PCI address; else (not same-device) the first device that is not A with the same
   deviceID and driverVersion. So: two devices, different identity, same IDs and driver version.
4. `compare_identity` must be `ok`: same memory types and heaps (two lavapipe instances report identical ones), same
   limits subset. Names are not compared (the twin appends ` [twin N]` to `deviceName` for readable logs).
5. `same_physical_device`: PCI address when both report `VK_EXT_pci_bus_info`, else deviceUUID. The twin fakes
   `VK_EXT_pci_bus_info` (`0000:01:00.0`, `0000:02:00.0`) so the PCI paths (`WDB_GPU_B`, `bdf` selection, the loader's
   own PCI sort) run too.

Two lavapipe `VkInstance`s in one library already give two independent `vk_physical_device` objects, each with its own
llvmpipe screen; every lavapipe object dispatches through its own Mesa dispatch table, so device- and
physical-device-level function pointers obtained from either instance are correct for objects of either (Mesa
trampolines). A second copy of the library (`WDBTWIN_LVP_B`) is supported and tested, but optional; `dlmopen` is not
needed (Objection 5).

## B3. The twin ICD: design

### B3.1 Files and build

- `tests/twin_icd/twin_icd.c` (C11, from the prototype), `tests/twin_icd/twin_icd.json.in`
  (`{"file_format_version":"1.0.0","ICD":{"library_path":"@WDB_TWIN_ICD_PATH@","api_version":"1.4.305"}}`).
- CMake, inside the existing Linux + `WDB_BUILD_TESTS` block next to the `got_*` DSOs (which already
  `enable_language(C)`): `add_library(wdb_twin_icd SHARED tests/twin_icd/twin_icd.c)`, `C_VISIBILITY_PRESET hidden`,
  include `third_party/Vulkan-Headers/include`, link `${CMAKE_DL_LIBS} Threads::Threads`, output
  `${CMAKE_BINARY_DIR}/twin_icd/libwdb_twin_icd.so`; `configure_file` the manifest to
  `${CMAKE_BINARY_DIR}/twin_icd/wdb_twin_icd.json` with the absolute library path. Add it to the `all` target (cheap)
  so the benches find it after their normal build. Not shipped: not in `package.sh`, not checked by `check-abi.sh`,
  not built by `build-sniper.sh` (tests off).
- The three exported symbols are exactly `vk_icdNegotiateLoaderICDInterfaceVersion`, `vk_icdGetInstanceProcAddr`,
  `vk_icdGetPhysicalDeviceProcAddr` (functions marked `__attribute__((visibility("default")))`).

### B3.2 Behaviour

Objects:

- `TwinInst` (dispatchable: first member `VK_LOADER_DATA`, set with `set_loader_magic_value`): `n` (1 or 2),
  `lib[2]`, `lvp[2]` (lavapipe instances), `pd[2]` (lavapipe physical devices, returned to the caller **unwrapped**),
  `next` (global list under a process mutex, used to map a physical device back to its index and instance).
- Physical devices, devices, queues and command buffers are lavapipe's own objects. The twin never wraps a
  non-dispatchable handle.

Entry points:

| Function | Behaviour |
|---|---|
| `vk_icdNegotiateLoaderICDInterfaceVersion` | load lavapipe on first call; forward; also negotiate the second copy |
| `vk_icdGetInstanceProcAddr(i, name)` | the intercept table below, else lavapipe's GIPA with `i`'s first lavapipe instance (null instance stays null) |
| `vk_icdGetPhysicalDeviceProcAddr(i, name)` | intercept table, else lavapipe's GPDPA with the first lavapipe instance; returning the twin's own for intercepted names is what keeps the layer's identity queries on the twin (the layer asks for this entry point through GIPA when the symbol is absent) |
| `vkCreateInstance` | create one lavapipe instance per device (same create info), enumerate one physical device from each; rollback on failure |
| `vkDestroyInstance` | destroy both, unlink |
| `vkEnumeratePhysicalDevices` / `...Groups(KHR)` | `pd[0..n)`, reversed when `WDBTWIN_SWAP=1`; groups of one, `subsetAllocation=FALSE`; standard `VK_INCOMPLETE` |
| `vkGetPhysicalDeviceProperties`, `...Properties2(KHR)` | forward through that device's own lavapipe instance, then patch: `deviceName += " [twin N]"`; `deviceUUID[14..15] = 'T','0'+N` in `VkPhysicalDeviceIDProperties` and `VkPhysicalDeviceVulkan11Properties`; `VkPhysicalDevicePCIBusInfoPropertiesEXT` = `0000:0(N+1):00.0` when faking PCI |
| `vkEnumerateDeviceExtensionProperties` (no layer name) | lavapipe's list plus `VK_EXT_pci_bus_info` when faking PCI |
| `vkCreateDevice` | strip `VK_EXT_pci_bus_info` from the enabled list (lavapipe would refuse it); record which twin index the device belongs to (fault injection) |
| `vkGetDeviceProcAddr` | lavapipe's, except the fault-injection wrappers (B3.3) for devices of index 1 |
| every instance-handle function: `vkCreate{Xcb,Xlib,Wayland,DisplayPlane}SurfaceKHR`, `vkCreateHeadlessSurfaceEXT`, `vkDestroySurfaceKHR`, `vkCreate/DestroyDebugUtilsMessengerEXT`, `vkSubmitDebugUtilsMessageEXT`, `vkCreate/DestroyDebugReportCallbackEXT`, `vkDebugReportMessageEXT` | forwarded to the first lavapipe instance (Mesa WSI surfaces are not tied to a physical device, so a surface works with both) |

Knobs (prefix `WDBTWIN_`, deliberately not `WDB_`: the layer warns about unknown `WDB_*` variables):

| Variable | Default | Meaning |
|---|---|---|
| `WDBTWIN_LVP` | `libvulkan_lvp.so` | lavapipe library to load |
| `WDBTWIN_LVP_B` | unset | a second copy for device 1 (the bench copies the file to its temp dir) |
| `WDBTWIN_COUNT` | `2` | `1`: one device (tests the layer's `NoSecondDevice` path) |
| `WDBTWIN_PCI` | `1` | `0`: no fake PCI info (deviceUUID-only identity paths) |
| `WDBTWIN_SWAP` | `0` | `1`: enumerate device 1 first, so the application's A is twin 1 and B is twin 0 (nothing may assume index 0 is A) |
| `WDBTWIN_LOSE_AFTER` | unset | fault injection, B3.3 |
| `WDBTWIN_HANG_AFTER` | unset | fault injection, B3.3 |
| `WDBTWIN_TRACE` | unset | `1`: one stderr line per intercepted call |

### B3.3 Fault injection on device 1 (real driver error paths, not layer test knobs)

Counted over all devices created on twin physical device 1 in the process (the layer's B; the application only ever
creates on device 0 unless `WDBTWIN_SWAP`):

- `WDBTWIN_LOSE_AFTER=<n>`: after the n-th `vkQueueSubmit`/`vkQueueSubmit2(KHR)` on such a device, that call and every
  later `vkQueueSubmit*`, `vkWaitForFences`, `vkGetFenceStatus`, `vkWaitSemaphores`, `vkGetSemaphoreCounterValue`,
  `vkQueueWaitIdle`, `vkDeviceWaitIdle` on it return `VK_ERROR_DEVICE_LOST` (the real submit is not made).
- `WDBTWIN_HANG_AFTER=<n>`: after the n-th submit, submits still return `VK_SUCCESS` but are not forwarded; fence waits
  return `VK_TIMEOUT` after their timeout (`VK_NOT_READY` for status queries); `vkQueueWaitIdle`/`vkDeviceWaitIdle`
  sleep 5 s and return `VK_ERROR_DEVICE_LOST` (what a real driver's GPU reset does), so a layer drain cannot hang the
  test.

Implementation: `t_GetDeviceProcAddr(dev, name)` returns a wrapper for the names above when `dev` is in the twin's
device-1 set (recorded in `vkCreateDevice`, removed in a wrapped `vkDestroyDevice`), else lavapipe's pointer. The
wrappers call the real function obtained once through lavapipe's GDPA (one Mesa trampoline per name serves every
device). Both the loader's (A) and the layer's (B) device tables are built through this GDPA, so A is never affected.
This is about 120 lines; it is the second commit of B5 and can be dropped without affecting the first.

What it buys over `WDB_B_FAIL`/`WDB_TEST_B_STALL`: the layer's real handling of a driver-returned `DEVICE_LOST` and
of a fence that never signals, from B's own dispatch table, with records queued in the present thread (D2's "B failing
with records queued").

### B3.4 What the twin topology exercises that same-device mode cannot

- `select_icd` rank 2 by PCI, `select_b`'s two-card rule (`b_how=rule`) and `bdf` (`WDB_GPU_B`), `compare_identity`
  across two physical devices, the `NoSecondDevice` path (`WDBTWIN_COUNT=1`), A not at index 0 (`WDBTWIN_SWAP=1`).
- `decide_topology` -> `TwoCard`, `vm_isolated=yes vm_basis=two_devices`, `decide_b_exec` -> `full` with no force
  knob, the `isolate` no-op path (`TwoCardNoop` with `WDB_TEST_ISOLATE=got`), `MIRROR_BUDGET pct=100 same_device=0`, the
  `memory.cpp` branches that test `topology != SameShared` (BDA allocation handling).
- Every B-side query and object on a different `VkPhysicalDevice` than A's: any place the layer passes A's physical
  device or instance to a B call, or reads A's properties for a B decision, now talks to another object (with the second
  library copy, to other code and other globals).
- D3's `hostptr` rung self-test between two physical devices (the probe already passes across the twin:
  `hostptr=yes ... verified on A and B`).
- Fault injection through a real ICD (B3.3).
- No test knob that only exists for same-device testing (`WDB_TEST_SAME_DEVICE`, `WDB_TEST_B_EXEC=full`) in the run:
  the bench runs what a two-card user runs.

### B3.5 What it still cannot show

- **Separate GPU address spaces**: lavapipe has no GPU virtual memory; device addresses are host pointers in one
  process. `vm_isolated=yes` is decided from "two physical devices", not observed. BDA capture/replay does not exist
  (`bufferDeviceAddressCaptureReplay=false`): the `bda` scenario stays excluded wherever B executes (AFR.md addendum 3).
- **Handle confusion**: lavapipe never checks which device an object belongs to, so an A handle reaching a B call (or
  the reverse) works silently, also with two library copies (identical layout). VVL catches it on A's side only.
- **dma-buf**: lavapipe advertises `VK_EXT_external_memory_dma_buf`, but the export allocation fails in the Docker
  image (`dmabuf=no/VK_ERROR_OUT_OF_DEVICE_MEMORY`, no udmabuf in the Docker Desktop VM). D3's `dmabuf` rung is tested
  on the RX 9070 XT only (dmabuf passes there between two devices on one card).
- **Memory-type layout**: one lavapipe memory type (`DL|HV|HC|HCH`) instead of RADV's seven; ReBAR, uncached upload and
  readback-class distinctions need `WDB_TEST_MEM` tokens as today. Faking RADV's types would mean translating type
  indices in every allocation and requirements query: a week, not done.
- **Timing, parallelism, PCIe cost**: both "devices" run on the same CPU cores; nothing about scaling, pacing quality
  or transfer cost.
- **Queue families**: lavapipe has one family; multi-family routing is exercised on RADV only.

## B4. Bench integration

`--twin` flag (also `WDB_BENCH_TWIN=1`) for `scripts/test-mirror-lavapipe.sh` and `scripts/test-afr-lavapipe.sh`.
Default runs are unchanged. With it:

- `cenv` gains `VK_ICD_FILENAMES=$B/twin_icd/wdb_twin_icd.json` (the benches' `env -i` would otherwise drop it).
- Every `WDB_TEST_SAME_DEVICE=1` and every `WDB_TEST_B_EXEC=full` the benches add for a B that executes is removed
  (`menv`, `afr_env`, step-4 `benv`); `record_only` runs keep `WDB_TEST_B_EXEC=record_only`.
- Extra assertions on every layer log that has a `MIRROR_ICD` line: `MIRROR_ICD ... selected=0:1 b_bdf=0000:02:00.0
  match=ok`, `MIRROR_TOPOLOGY topology=TwoCard same_physical=0`, `b_exec=full` where the run expects full,
  `MIRROR_BUDGET ... same_device=0`.
- New sub-steps, `--twin` only (in the mirror bench, step "twin"):
  - T.1 `WDBTWIN_LVP_B=<copy>`: the full smoke list, B in a second lavapipe copy.
  - T.2 `WDBTWIN_SWAP=1`: the full smoke list; `MIRROR_ICD selected=0:0 b_bdf=0000:01:00.0`.
  - T.3 `WDBTWIN_COUNT=1`: the layer falls back as on a one-GPU machine without same-device: a `NoSecondDevice` line,
    no B, every scenario passes on A.
  - T.4 `WDB_GPU_B=0000:02:00.0`: `b_how=bdf`.
  - T.5 `WDB_TEST_ISOLATE=got`: `MIRROR_ISOLATE ... result=noop reason=two_card`.
  - T.6 (after B3.3) `WDBTWIN_LOSE_AFTER=20` under `WDB_B_FAIL=degrade`: scenarios pass, `MIRROR_B_DEGRADED`, no
    `MIRROR_B_LOST`, `b_calls_after_degrade=0`; in the afr bench also with the present thread's records queued
    (afr_inflight), `AFR_OFF`, no hang.
  - T.7 (after B3.3) `WDBTWIN_HANG_AFTER=20 WDB_WAIT_LIMIT_MS=2000`: as T.6, reason `*_timeout`.
- CI cost: one more full run of each bench (the same image; minutes).

Other packages' benches (D3 transport self-test, D2 deferred present, D8 audit) should be written so that they run under
`--twin` as well; their packages decide which of their steps are meaningful there (D3 `hostptr`: yes; `dmabuf`: skip).

## B5. Build order

1. `tests/twin_icd/*` + CMake target + manifest (prototype code, `WDBTWIN_*` names, `vkGetDeviceProcAddr` pass-through);
   a tiny check in the mirror bench's step 1: `VK_ICD_FILENAMES=<twin> vulkaninfo --summary` lists two `[twin N]`
   devices with different deviceUUIDs. Nothing else changes; benches green.
2. `--twin` in both bench scripts with the assertions of B4 and T.1-T.5. Run both benches with and without `--twin`.
3. Fault injection (B3.3) + T.6, T.7.
4. Part A's step 7 and later packages' steps run under `--twin` too.

## B6. Interfaces

Offered: `libwdb_twin_icd.so` + `wdb_twin_icd.json` in the build tree; `WDBTWIN_*` knobs; the `--twin` bench mode
(`WDB_BENCH_TWIN=1`) other packages' bench steps can rely on.

Needed: nothing from other packages. Uses the existing `WDB_GPU_B`, `WDB_TEST_ISOLATE`, `WDB_B_FAIL`,
`WDB_WAIT_LIMIT_MS` knobs as they are.

## B7. Risks

- Mesa/loader drift: a newer loader may call an instance-handle function the twin does not intercept (the
  `vkCreateDebugReportCallbackEXT` crash was exactly this). Mitigation: the twin's GIPA logs (stderr, once) any
  non-null instance-level name it forwards that takes a `VkInstance` and is not in its table; the list of
  instance-handle commands is short and fixed by the registry.
- Bench image change (Mesa major upgrade) could change lavapipe's dispatch model (unlikely: Mesa's common runtime has
  dispatched by object for years).
- The twin hides nothing from the layer and fakes only identity: a bug that only shows with real separate VRAM or
  separate kernel VMs is still found only on two cards (B3.5).

---

# Objections

1. **D7 "release at max(ready, min(prev + 0.9 I, ready + I))" for every frame cannot hold A-owned frames that D2
   presents inline.** An inline A present happens on the application's queue thread (holding it there would block
   vkd3d-proton's submission thread: research "Do not" 1), and the layer does not know when that frame's GPU work
   finishes. Concrete failure if one tried: blocking in the application's present for up to I per A frame would cap
   the frame rate at the pacer's estimate and serialise A's next submits behind the hold. Specified instead: inline A
   frames are recorded (`why=inline`) and move `prev_release`; B frames and anything queued are metered. If the
   two-card run shows B-to-A bunching (`ft_a_us_p99` far below `ft_b_us_p99`, `alt_pm > 150` in GPU-bound play), the
   follow-up is to defer A frames while metering is active, with a fence-only A submit after the frame for its ready
   time. That is a D2 change, decided on data.
2. **D7 "target interval from the two devices' recent service times": S_A is mostly unobservable under D2.** For inline
   A frames there is no ready time. Specified: `I = max(S_A, S_B)/2` when S_A has 8 samples (from deferred A frames
   whose wait-only submit has a fence), else `S_B/2`. B includes the handover, so it is the slower side in practice and
   `S_B/2` is the research's own estimate in that case.
3. **Research 9.2's `gpu_bound` needs `depth >= 1`**, which the layer cannot measure for inline A frames (they are
   "released" at the call). Dropped; `c_app < 1.1 I` alone plus the `next_ready` bypass cover the same cases (CPU-bound
   means the application presents slower than the pair renders; a growing queue is caught by `next_ready`).
4. **A hard 100 ms cap in addition to "never longer than one interval".** Not a contradiction, a bound D7 lacks: an
   estimator fed by a slow scene could reach I of hundreds of milliseconds; the cap keeps F13's "every wait bounded"
   meaningful well below `WDB_WAIT_LIMIT_MS` (20 s default).
5. **D9's "lavapipe loaded twice needs two copies of the library or dlmopen" is not so.** Two lavapipe `VkInstance`s
   in one library already give two independent physical devices (own screen each) and every Mesa entry point
   dispatches through its object, so one library suffices; the measured prototype passes everything with one library
   and with two copies alike. `dlmopen` is unnecessary (and would bring LLVM's static TLS trouble). Also, D9's
   "separate address spaces" is not something lavapipe can have: the twin exercises the layer's TwoCard *decisions*,
   not real address-space separation (B3.5). The decision itself (build it) stands: GO.
6. **F14 vs new lines**: none needed; noted only because a natural implementation would append `pace=` to `AFR_INIT`
   or pacer fields to `AFR_STATS`, which would change Stage 2a's lines under `exec=both`. The spec puts everything in
   new `AFR_PACE*` lines that exist only under `exec=owner`.
