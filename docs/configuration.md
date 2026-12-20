# Configuration

**Where it lives:**
- **Daemon:** `/etc/meat3/config.json`. Set `MEAT3_CONFIG` to use another path.
- **Desktop app:** its own settings are in `~/.config/meat3/` (see [usage.md](usage.md)).

**When changes take effect:** restart the daemon after editing, with
`sudo systemctl restart meat3d`. The OSD and Wendy's Double Baconator settings are the exception: the
desktop app (and `meat3-tui` for the OSD, `meat3-baconator set` for Wendy's Double Baconator) change those live.

**How your file combines with the defaults:**
- A key you leave out keeps its default.
- A key you set that holds an object, such as `"osd"` or `"web"`, is merged one level deep with the
  default. So `{"l3_reserve": {"background_mb": 18}}` keeps `enabled: true`.
- `guards` is a list, so setting it replaces the whole list. Use `guard_overrides` to change a single
  guard.

## Reference

### General

| Key | Default | |
|---|---|---|
| `poll_interval_s` | `1.0` | Seconds between sensor polls |
| `nvidia_shunt_factor` | `{}` | Board power correction for shunt-modded NVIDIA cards, by PCI address or `"*"`. Real power = reported × factor. Example: `{"0000:01:00.0": 1.5}` for an R004 on top of an R002 |
| `pin_warn_a` | `8.0` | 12V-2x6 pin current shown amber (A) |
| `pin_crit_a` | `9.0` | 12V-2x6 pin current shown red (A) |

### OSD

| Key | Default | |
|---|---|---|
| `osd.enabled` | `false` | Whether the OSD is showing |
| `osd.hotkey` | `["KEY_RIGHTCTRL", "KEY_F12"]` | evdev key names, 1–4 keys, ending in a non-modifier |
| `osd.items` | `[]` | Sensor ids, in display order |

### CPU

| Key | Default | |
|---|---|---|
| `amd_smu_controls` | `true` | Curve Optimizer and PBO controls through `ryzen_smu` |
| `l3_per_app.enabled` | `true` | L3 use per program (resctrl monitoring) |
| `l3_per_app.top` | `8` | How many of the busiest programs get their own monitoring group |
| `l3_per_app.game_patterns` | `["*.exe"]` | Process names counted as games, as well as Steam titles |
| `l3_reserve.enabled` | `true` | Reserve L3 for the running game |
| `l3_reserve.background_mb` | `12` | L3 that other programs may use while a game runs. Rounded to whole cache ways; at most half the cache |
| `cpu_topdown.enabled` | `true` | Per-core IPC and pipeline stalls |
| `cpu_topdown.per_app` | `"game"` | Per-program counters: `"off"`, `"game"` or `"all"` |
| `cpu_topdown.max_threads` | `16` | Most threads counted per program |
| `cpu_topdown.min_thread_pct` | `1.0` | Only count threads using at least this % of a core |
| `cpu_topdown.max_switches` | `20000` | Skip threads that switch more often than this per second |

### AMD GPU VRM (RDNA4)

See [rdna4.md](rdna4.md) before changing these.

| Key | Default | |
|---|---|---|
| `amdgpu_vrm.enabled` | `true` | Read VRM telemetry over PMBus |
| `amdgpu_vrm.allow_writes` | `false` | Allow the VRM controls |
| `amdgpu_vrm.max_offset_mv` | `50` | Voltage offset limit, ± mV |
| `amdgpu_vrm.max_current_scale` | `1.5` | Highest current reporting scale |
| `amdgpu_vrm.mps_offset_lsb_mv` | unset | MPS voltage offset step size, once verified (5 or 6.25) |
| `amdgpu_vrm.experimental_mps_writes` | `false` | Allow the current scale on MPS controllers |

### Wendy's Double Baconator

Settings for the alternate-frame-rendering Vulkan layer. Change them in the desktop app or with `meat3-baconator set`
(`meat3-tui` only shows them); the daemon checks them and writes `/tmp/meat3/wdb.conf`, which a game started with
`WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%` reads when it starts. A running game keeps the settings
it started with. Each change needs the Experimental notice accepted. A value in the file that is not valid
is ignored and its default used.

| Key | Default | |
|---|---|---|
| `baconator.enabled` | `false` | The master switch "Wendy's Double Baconator: On / Off" ([baconator.md, The switch](baconator.md#the-switch)). Changed with `meat3-baconator on / off`, the tab's switch or the tray (`baconator_switch`), not with `baconator_set`. Off writes `WDB_MODE=off` and `WDB_LIVE=off` into `wdb.conf` |
| `baconator.scan_always` | `false` | The administrator's switch: look for running games even when the layer is not installed system-wide (a layer installed in your home directory). Not needed after a normal install. Before the master switch this was `baconator.enabled`; meat3d moves an older value here once |
| `baconator.mode` | `"afr"` | `"recon"`, `"mirror"` or `"afr"` |
| `baconator.gpu_a`, `baconator.gpu_b` | `""` | PCI address of the card, such as `"0000:03:00.0"`; empty chooses automatically |
| `baconator.pattern` | `"ab"` | Which card renders which frame: 1–32 of the letters `a` and `b`, repeated |
| `baconator.exec` | `"owner"` | `"owner"`: each frame runs on one card. `"both"`: every frame runs on both cards (no speed-up; for checking a game) |
| `baconator.hud` | `"log"` | `"off"`, `"log"`, `"compact"` or `"full"`. `"log"` draws nothing but writes the statistics meat³ reads |
| `baconator.hud_pos` | `"top-right"` | `"top-right"`, `"top-left"`, `"bottom-left"` or `"bottom-right"` |
| `baconator.games` | `[]` | Process names the layer works in, at most 32, such as `["Cyberpunk2077.exe"]`. Empty: every program started with the launch options |
| `baconator.same_device` | `false` | Test with one card: A and B are two devices on the same GPU |
| `baconator.hold_clocks` | `false` | Hold GPU clocks while active: while the switch is On, meat3d sets each card of the pair (AMD, amdgpu) to the performance level `high` and restores what was there afterwards; what it changed is kept in `/run/meat3/clock_hold.json` for a restore after a crash ([baconator.md](baconator.md#hold-gpu-clocks)) |
| `baconator.log_level` | `"info"` | `"error"`, `"warn"`, `"info"` or `"debug"`. Below `"info"` the layer writes no statistics |
| `baconator.depth` | `"auto"` | `"auto"`, `"0"`, `"1"`, `"2"` or `"3"` (a number is accepted too): frames the game's present may run ahead of the real present, `WDB_AFR_DEPTH`. `"auto"` writes nothing, so the layer chooses (2 with `exec` `"owner"`, 0 with `"both"`) |
| `baconator.pace` | `"auto"` | `"auto"` or `"off"`: `WDB_AFR_PACE`, holding a ready frame back to even out the frame times |
| `baconator.latency` | `"off"` | `"off"`, `"low"` or `"ultra"`: `WDB_AFR_LATENCY`, starting frames later so they are younger when shown; costs frame-rate headroom |
| `baconator.latency_site` | `"auto"` | `"auto"`, `"present"`, `"token"` or `"none"`: `WDB_AFR_LATENCY_SITE`, where that delay acts. `"present"` is only for games that start each frame on the thread that presents; `"token"` acts at the game's wait on its frame-end timeline semaphore, whichever thread waits; `"auto"` uses that site only when the layer finds such a timeline with confidence |
| `baconator.pace_policy` | `"release"` | `"release"` or `"image"`: `WDB_AFR_PACE_POLICY`, what the pacer evens out: release times, or the times the images are complete (drivers that serialise one card's queues; use with depth 3). Written only when not `"release"` |
| `baconator.depsync` | `"auto"` | `"auto"` (the default since ruling 54) or `"off"`: `WDB_AFR_DEPSYNC`, the layer finds the images a frame reads from an earlier frame and copies them between the cards under `exec` `owner` (a game's `dep_profile` is used with or without it); `"off"` copies nothing: faster, wrong pixels for a game that reads such an image. Written only when not `"auto"` |
| `baconator.vsync` | `"app"` | `"app"`, `"off"` or `"on"`: `WDB_VSYNC`, the swapchain's present mode in the `mirror` and `afr` modes. `"app"`: the game's own; `"off"`: no frame-rate cap (IMMEDIATE, else MAILBOX), may tear; `"on"`: capped at the display's refresh rate (FIFO). Written only when not `"app"`; also per game in `baconator.profiles` |
| `baconator.history` | `"sync"` | `"sync"`, `"own"` or `"own_pairs"`: `WDB_AFR_HISTORY`, what the cards do with history images under `exec` `owner`. `"sync"`: copied to the card that draws the next frame (exact picture); `"own"`: an image both cards redraw every frame is copied once, then each card keeps the one it drew two frames earlier (no copy; the picture may shimmer, ghost or double on movement, by game); `"own_pairs"`: what `"own"` does, and also for a ping-pong pair (two images of one size and format drawn in turn, the usual temporal anti-aliasing history): copied once, then each card copies the half it drew into the other half on its own card (no copy between the cards; two interleaved accumulations: moving objects may show double edges or shimmer, fine detail may flicker). Written only when not `"sync"`; also per game in `baconator.profiles` |
| `baconator.audit` | `"0"` | `"0"` or a frame count `"1"`-`"1000000"` (a number is accepted too): `WDB_AFR_AUDIT`, every n-th frame runs on both cards and is compared. Written only when not `"0"` |
| `baconator.present_queue` | `"auto"` | `"auto"`, `"app"` or `"own"`: `WDB_AFR_PRESENT_QUEUE`, the queue of card A that makes the real present |
| `baconator.report` | `"0"` | `"0"`, `"1"` or `"2"` (a number is accepted too): `WDB_AFR_REPORT`, the measuring run that logs which data a frame leaves for the next one |
| `baconator.extra` | `[]` | Further layer tuning settings, at most 32, as `"WDB_NAME=value"` strings. Only these are accepted, each with the values the layer takes and never a path: `WDB_HIDE`, `WDB_PROBE`, `WDB_HOSTSHARE`, `WDB_VERIFY`, `WDB_VERIFY_SAMPLE`, `WDB_RECON`, `WDB_RECON_CMDS`, `WDB_RECON_FRAMES`, `WDB_RECON_CMDBUF`, `WDB_RECON_SUBMIT_FRAMES`, `WDB_MIRROR_STRICT`, `WDB_WAIT_LIMIT_MS`, `WDB_B_LAG_MS`, `WDB_B_FAIL`, `WDB_AFR_HANDOVER`, `WDB_AFR_VERIFY`, `WDB_AFR_TRANSPORT` (`auto`, `dmabuf`, `hostptr`, `memcpy`), `WDB_AFR_XFER` (`on`, `off`), `WDB_AFR_SCREEN` (`0`, `1`, `on`, `off`: on-screen frame timing, measurement only), `WDB_DIRTY`, `WDB_BUDGET_PCT`, `WDB_HIDE_REBAR`, `WDB_HUD_SCALE`, `WDB_HUD_PERIOD_MS`, `WDB_SPARSE` (`mirror`, `hide`: `hide` keeps sparse resources hidden, the behaviour before ruling 61; a Direct3D 12 game then cannot reach feature level 12_0). The log's place and size (`WDB_LOG`, `WDB_LOG_DIR`, `WDB_LOG_MAX_MB`) and the layer's test switches (`WDB_TEST_*`) are not: any member of the `meat3` group can change these settings and every user's game reads them |
| `baconator.profiles` | `{}` | Per-game profiles: `{"<Steam app id or program name>": {"name": "...", "processes": ["Game.exe"], "enabled": true, "mode": "mirror", ...}}`, at most 64. A profile holds only the settings it overrides (`mode` — also `"off"` —, `pattern`, `exec`, `hud`, `depth`, `pace`, `pace_policy`, `latency`, `latency_site`, `present_queue`, `report`, `depsync`, `audit`, with the values above, and `dep_profile`: the game's dependency profile as text, at most 262144 bytes and 4096 lines of printable characters in the rule grammar of wdb/docs/stage2b/P6-depsync-audit.md section 4, written to `wdb-dep-<hash>.txt` next to `wdb.conf` and named by `WDB_AFR_PROFILE` in the game's block); the rest come from the settings above. `processes` (1–8 names, under Proton the game's `.exe`) are what the layer matches. Changed with `meat3-baconator profile set` or the tab's Games list (`baconator_profile_set` / `_del`), not with `baconator_set`; an invalid profile in a hand-edited file is left out whole |

### Applying settings at boot

`apply_on_start` maps control ids to values. The daemon applies them when it starts:

```json
"apply_on_start": {"cpu0.smu.co_core0": -20, "cpu0.smu.co_core1": -15}
```

`meat3-cotune --save-boot` and `meat3-gputune --save-boot` write this for you.

**Crash protection:** if the machine goes down within 5 minutes of the values being applied, the
next daemon start skips them and logs why. It uses the marker file
`/var/lib/meat3/boot_apply.pending`.

**Finding control ids:** save a profile on the Overclock tab and look in
`~/.config/meat3/profiles/<name>.json`, which maps control ids to values. Sensor ids, which the
guards use, are listed by `sudo meat3d --once`.

### What the file holds

Only the keys you set. meat³ merges them over its built-in defaults at start, and anything it saves
itself (the OSD, the Experimental tab) is written back as the difference from those defaults, so a new
built-in guard still arrives with the next update. A full `guards` list that an older version wrote
into the file is dropped at load when it equals the defaults of the running version.

### Guards

`guards` is a list of rules the daemon checks every poll:

```json
{"name": "GPU hotspot overtemp", "sensor": "nv*.t.hotspot", "above": 100, "count": 3,
 "control": "nv*.oc.power_limit", "value": 300, "enabled": true}
```

| Field | |
|---|---|
| `sensor` | Sensor id pattern, shell-style (`*`, `?`, `[0-9]`) |
| `above`, `count` | Trips when a matching sensor is above `above` for `count` polls in a row |
| `control`, `value` | Control id pattern and the value to set. `"min"` or `"max"` uses the control's own limit |
| `enabled` | `false` turns the guard off |

When a guard trips, it acts once. It can trip again only after the sensor has dropped back below the
limit.

The default guards are listed in [overclocking.md](overclocking.md#safety-guards).

To change one guard by name without copying the whole list:

```json
"guard_overrides": {"AMD real power (VRM) over limit": {"above": 420, "enabled": true}}
```

### Web UI

The `web` keys are listed in [web.md](web.md#settings).

## Example

```json
{
  "nvidia_shunt_factor": {"0000:01:00.0": 1.5},
  "osd": {"hotkey": ["KEY_LEFTALT", "KEY_O"]},
  "l3_reserve": {"background_mb": 18},
  "guard_overrides": {"GPU hotspot overtemp": {"above": 95}},
  "web": {"listen": "127.0.0.1"}
}
```
