# Wendy's Double Baconator in meat³: design and build spec

How the WDB Vulkan layer (`wdb/`) becomes a feature of meat³. In meat³ the feature is called **Wendy's Double
Baconator**; code names use `baconator` (module names, config section, protocol commands, sensor ids, the CLI). The
layer keeps its own names (`VK_LAYER_WDB_afr`, `WDB_*` knobs). Dated 2026-11-17. The layer side is `docs/AFR.md`.

**Status: as built, 2026-11-17.** This page was written as the design and has been brought into line with the code
after the review fixes. Where it names a file, that file is the authority: `meat3/core/baconator.py` (settings,
scanner), `meat3/backends/baconator.py` (backend), `meat3/daemon/meat3d.py` (the daemon commands, `/tmp/meat3`),
`meat3/osd/baconator.py` and `meat3/baconator.py` (session file, CLI), `packaging/baconator.sh` and `install.sh`
(installer). The meat3 side has been built and tested on a Mac with fake `/proc` trees and the mock daemon only; it
has not yet been run against a daemon on the test machine, although the layer it reads has (see `STATUS.md`).

## 1. Who does what

A game loads the layer when its environment has `WDB_ENABLE=1`; the layer reads its settings once, at start, from
`WDB_*` variables and from the `key=value` file named by `WDB_CONFIG` (the environment wins). It writes a log file
and nothing else. meat³ therefore splits the work like this:

| Part | Runs as | Does |
|---|---|---|
| Installer / package | root, at install | Builds or ships `libVkLayer_wdb_afr.so` and installs it with its manifest **system-wide**. The manifest has `enable_environment`, so the layer stays inert until a process sets `WDB_ENABLE=1`. |
| `meat3d` | root | Owns the settings (section `baconator` of `/etc/meat3/config.json`), validates changes, renders them to **`/tmp/meat3/wdb.conf`** (root-owned, visible inside Steam's container, replaced atomically), reports the GPU inventory and pairing, finds running games that have the layer loaded and reads their statistics from the layer's log. |
| GUI / TUI / CLI | the user | Show status, change settings through the daemon, show the Steam launch options, and (GUI, CLI) write the user's session file for "in every listed game". |
| Web UI | service user | Read-only: the statistics appear as ordinary sensors. No new web code. |

The daemon never writes under `$HOME`, never sets anyone's environment and never edits Steam's configuration. The
launch line is fixed, so changing a setting in meat³ takes effect at the next game start without touching Steam:

```
WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%
```

The feature is experimental: every change needs the Experimental notice accepted (`experimental.accepted`), and the
GUI tab shows a placeholder until it is.

## 2. Settings (`baconator` section of the daemon config)

| Key | Default | Values | Layer knob |
|---|---|---|---|
| `mode` | `"afr"` | `recon` \| `mirror` \| `afr` | `WDB_MODE` |
| `gpu_a`, `gpu_b` | `""` | `""` (automatic) or a PCI address `dddd:bb:dd.f` of a GPU in the inventory | `WDB_GPU_A`, `WDB_GPU_B` |
| `pattern` | `"ab"` | 1-32 of `a`/`b` | `WDB_AFR_PATTERN` |
| `exec` | `"owner"` | `owner` \| `both` | `WDB_AFR_EXEC` |
| `hud` | `"log"` | `off` \| `log` \| `compact` \| `full` | `WDB_HUD` (omitted when `off`) |
| `hud_pos` | `"top-right"` | `top-right` \| `top-left` \| `bottom-left` \| `bottom-right` | `WDB_HUD_POS` |
| `games` | `[]` | up to 32 process names, each `[A-Za-z0-9._ +-]{1,64}` | `WDB_PROCESS` (omitted when empty) |
| `same_device` | `false` | bool; testing with one card: A and B are two devices on the same GPU | `WDB_TEST_SAME_DEVICE=1` and `WDB_TEST_B_EXEC=full` |
| `log_level` | `"info"` | `error` \| `warn` \| `info` \| `debug` | `WDB_LOG_LEVEL` |
| `depth` | `"auto"` | `auto` \| `0` \| `1` \| `2` \| `3` (a number is accepted) | `WDB_AFR_DEPTH` (omitted when `auto`: the layer's default, 2 with `exec=owner`, 0 with `both`) |
| `pace` | `"auto"` | `auto` \| `off` | `WDB_AFR_PACE` (omitted when `auto`) |
| `pace_policy` | `"release"` | `release` \| `image` | `WDB_AFR_PACE_POLICY` (omitted when `release`; wave 3, pacing study section 12) |
| `latency` | `"off"` | `off` \| `low` \| `ultra` | `WDB_AFR_LATENCY` (omitted when `off`) |
| `latency_site` | `"auto"` | `auto` \| `present` \| `token` \| `none` | `WDB_AFR_LATENCY_SITE` (omitted when `auto`) |
| `present_queue` | `"auto"` | `auto` \| `app` \| `own` | `WDB_AFR_PRESENT_QUEUE` (omitted when `auto`) |
| `report` | `"0"` | `0` \| `1` \| `2` (a number is accepted) | `WDB_AFR_REPORT` (omitted when `0`) |
| `depsync` | `"auto"` | `off` \| `auto` | `WDB_AFR_DEPSYNC` (omitted when `auto`, the layer's default since ruling 54; P6 dependency synchronisation) |
| `audit` | `"0"` | `0` or a frame count 1-1000000 (a number is accepted; kept as text) | `WDB_AFR_AUDIT` (omitted when `0`) |
| `vsync` | `"app"` | `app` \| `off` \| `on` | `WDB_VSYNC` (omitted when `app`, the layer's default; ruling 55: the swapchain's present mode in mirror and afr mode). A meat3d older than this setting has no `vsync` in `baconator_get`'s `settings` and refuses it in `baconator_set`: the GUI then hides its Vsync combo and the profile dialog leaves the key out |
| `history` | `"sync"` | `sync` \| `own` | `WDB_AFR_HISTORY` (omitted when `sync`, the layer's default; ruling 66: under alternate frames `own` lets each card keep the history it wrote itself instead of copying it). A meat3d older than this setting has no `history` in `baconator_get`'s `settings` and refuses it in `baconator_set`: the GUI then hides the combo and leaves it out of the profile dialog |
| `extra` | `[]` | up to 32 strings `WDB_NAME=value`, each name on the allowlist below with the value rule of that knob, no name twice, no control characters, at most 256 characters per value | written as given (value stripped of surrounding space) |

**`extra` is an allowlist of named tuning knobs, not any `WDB_` name.** Any member of the `meat3` group can change
settings and every user's game reads the file, so a knob that names a file or directory, sets the log's size or exists
only for the layer's own tests must not be reachable. `EXTRA_KNOBS` in `meat3/core/baconator.py` maps each permitted
name to a full-match pattern for its value (the test suite checks every name is still known to the layer's
`known_knobs()` in `wdb/src/common/config.cpp`):

| Knob | Value rule |
|---|---|
| `WDB_HIDE`, `WDB_PROBE`, `WDB_HOSTSHARE` | up to 256 of `A-Za-z0-9_.:,+-` (may be empty) |
| `WDB_VERIFY`, `WDB_RECON`, `WDB_MIRROR_STRICT`, `WDB_AFR_VERIFY`, `WDB_HIDE_REBAR`, `WDB_RECON_CMDS` | `0 1 true false yes no on off` |
| `WDB_WAIT_LIMIT_MS`, `WDB_B_LAG_MS`, `WDB_HUD_PERIOD_MS`, `WDB_RECON_SUBMIT_FRAMES` | 1-9 digits |
| `WDB_B_FAIL` | `degrade` \| `lost` |
| `WDB_AFR_HANDOVER` | `host` |
| `WDB_AFR_TRANSPORT` | `auto` \| `dmabuf` \| `hostptr` \| `memcpy` |
| `WDB_AFR_XFER` | `on` \| `off` |
| `WDB_AFR_SCREEN` | `0` \| `1` \| `on` \| `off` (screen timing, AFR.md section 19) |
| `WDB_AFR_PACE_POLICY` | `release` \| `image` |
| `WDB_DIRTY` | `auto` \| `uffd_async` \| `uffd_sync` \| `fullcopy` \| `soft_dirty` |
| `WDB_BUDGET_PCT` | 1-100 |
| `WDB_VERIFY_SAMPLE` | 1-256 |
| `WDB_HUD_SCALE` | `auto` \| 1-4 |
| `WDB_RECON_FRAMES` | `N` or `N-M` (up to 12 digits each) |
| `WDB_RECON_CMDBUF` | `interesting` \| `all` \| `off` |

The six Stage 2b settings above are knobs `render_conf` writes itself, so they are in `OWN_KNOBS`, not here, and a
setting at the layer's default writes no line: a file of default settings is what it was before Stage 2b. The layer
takes them from a file whose owner it cannot name (inside a user namespace that does not map root) because they are on
its `unmapped_file_may_set` list, which `tests/test_baconator.py` compares with `OWN_KNOBS` and `EXTRA_KNOBS`.
`WDB_AFR_AUDIT` (a count) and `WDB_AFR_PROFILE` (a path) are not reachable: the layer does not have them yet, and a path
is never accepted. `WDB_AFR_RESULTS` is not listed either (a safety valve for the layer's own tests).

No value may contain a slash, so none can point the layer at a path. Refused outright: the knobs the table above
already writes, `WDB_ENABLE`, `WDB_DISABLE`, `WDB_CONFIG` (set only from the environment), and everything not in the
list, among them `WDB_LOG`, `WDB_LOG_DIR`, `WDB_LOG_MAX_MB`, `WDB_TEST_SYSFS_ROOT` and the other `WDB_TEST_*`
switches. The values are compared case-insensitively and stored stripped of surrounding space. A hand-edited config
section with an invalid value is replaced by the default for that key at load (`normalise`), and the daemon prints
what it replaced at start.

`hud` defaults to `log` because the `HUD_LAYER` / `HUD_STATS` lines are telemetry the daemon reads and the HUD's
sampler thread is what re-reads the file for the HUD keys in a running game.

`/tmp/meat3/wdb.conf` is rendered by a pure function (`render_conf(settings) -> str`): a `#` header line saying who
wrote it and where to change it, then one `KEY=value` per line in the order of the table. It is written at daemon
start, after every accepted change, and re-created at a poll when it is no longer intact, with the same directory
check and write-temp / chmod 0644 / `os.replace` steps as `State.write_osd`.

**`/tmp/meat3` (reclaimed and checked).** Steam's container sees the host's `/tmp` but not `/run`, so the file lives
there, and every user's game reads it: whoever owns the directory decides everyone's layer settings. Therefore:
`packaging/meat3.tmpfiles` creates `/tmp/meat3` at boot as `0755 root root` and never ages it. `_safe_tmp_dir` in
`meat3d.py` accepts an existing directory only when it is a real directory (not a link), owned by the daemon's uid
and not writable by group or others; otherwise it renames it aside to `/tmp/meat3.unsafe-<time>-<random>` (kept for
inspection, root may rename anything in sticky `/tmp`), makes a fresh one and logs the move. If it cannot, it writes
nothing. At every poll the daemon re-checks the directory, and `wdb.conf` itself (`_wdb_conf_intact`: a regular file,
owned by root, not writable by others) once it has written it; on any failure it re-checks the directory and writes
the file again. `meat3-baconator doctor` makes the same ownership check from the user's side (`owner_problem`).

### 2.1 Per-game profiles (`baconator.profiles`)

`profiles` maps a key (the Steam app id when the game is a Steam game, else the program name; `[0-9]{1,12}` or
`[A-Za-z0-9._ +-]{1,64}`) to a profile, at most 64. A profile holds only what it overrides; every setting it does not
hold comes from the global settings above, which are therefore the default for every game.

| Field | Values | Layer knob in the game's block |
|---|---|---|
| `name` | up to 80 printable characters (the Steam name) | none (display only) |
| `processes` | 1-8 process names as `games` takes them; under Proton the Windows `.exe` (the GUI offers the `.exe` names found in the install folder, and one can be typed) | the block header `[process <names>]`, and `WDB_PROCESS=<names>` when the profile is on |
| `enabled` | bool, default `true` | `false`: `WDB_MODE=off` and `WDB_HUD=0` |
| `mode` | `off` \| `recon` \| `mirror` \| `afr` | `WDB_MODE` (`off` as `enabled=false`) |
| `pattern`, `exec`, `hud`, `depth`, `pace`, `pace_policy`, `latency`, `latency_site`, `present_queue`, `report`, `depsync`, `audit`, `vsync`, `history` | as the global settings | `WDB_AFR_PATTERN`, `WDB_AFR_EXEC`, `WDB_HUD` (`off` written `0`), `WDB_AFR_DEPTH` (`auto` written empty: the layer's default), `WDB_AFR_PACE`, `WDB_AFR_LATENCY`, `WDB_AFR_LATENCY_SITE`, `WDB_AFR_PRESENT_QUEUE`, `WDB_AFR_REPORT`, `WDB_AFR_DEPSYNC`, `WDB_AFR_AUDIT`, `WDB_VSYNC` (`app` written too: it overrides a global `off` or `on` for that game) |

Validation is `validate_profile` / `normalise_profiles` in `meat3/core/baconator.py`; a stored profile that does not
validate (hand-edited config) is left out whole and named at daemon start. `render_conf` appends, after the global
lines, one block per profile sorted by key, each `# profile <key>`, `[process <names>]`, its lines, and one `[all]` at
the end; with no profiles the file is exactly as before. The layer's config parser (wdb/README.md "Config file
sections") applies a block only in a process its names match, with the matching `WDB_PROCESS` uses, so precedence is
environment > the game's block > the global lines > the layer's default; later blocks win, so the profile that applies
to a process is the last matching one in key order (`match_profile`).

**The dependency profile** (`dep_profile`, per game only) is the text of a `WDB_AFR_PROFILE` file. `WDB_AFR_PROFILE` takes
a path and a config line is one line, so the daemon writes the text to `<dir of wdb.conf>/wdb-dep-<16 hex of
sha256(key NUL text)>.txt` (0644, temp file and rename, before wdb.conf names it; files no block names are removed at
the next write) and the game's block gets `WDB_AFR_PROFILE=<that path>`: `render_conf(settings, dep_dir)`,
`dep_profile_path`, `dep_profile_files`, `meat3d.State._write_dep_profiles`. A changed text is a new file, so a game running
now keeps reading the one it opened. Validation is `parse_dep_profile`: at most 262144 bytes and 4096 lines, printable
characters (tab and newline allowed), `version 1` first, then `image` rules (at least one selector among `name`, `sig`,
`ord`, `format`, `extent`, `mips`, `layers`, `samples`, `usage_has`, `recon`, and a `policy`; `when` optional), at most one
`default` (needs `policy`), `buffer` lines (anything; the layer ignores them), and `recon` lines (`sig`, `ord`, `class`
required; `name`, `bytes` optional); values per P6 section 4.1. The layer skips a line it cannot read with a warning;
meat3 refuses the whole text and names the line, so a typo is seen when it is typed. The text carries no `WDB_` line
that could reach the config file: it is never written into it, only its path is.

**Knobs the layer may not have yet.** `WDB_AFR_PACE_POLICY`, `WDB_AFR_DEPSYNC`, `WDB_AFR_AUDIT` and `WDB_AFR_PROFILE` arrive
in the layer with their own branches (the pacing, P6 synchronisation and P6 audit lanes of 2026-11-18); `latency_site=token`
needs the P8 token site. Until a layer that has a name merges, `PENDING_LAYER_KNOBS` in `meat3/core/baconator.py` lists it,
the unmapped-owner allowlist in `wdb/src/common/config.cpp` (`BEGIN`/`END unmapped-file knobs`) does not, and the test
`test_the_layer_takes_from_an_unmapped_owners_file_exactly_the_knobs_meat3_writes` demands exactly that: the allowlist is
meat3's written knobs minus the pending ones, and a name on both lists fails. The merge that adds a name to the allowlist
removes it from the pending set. Since the wave 3 join all four are on the allowlist and the pending set is empty;
`WDB_AFR_PACE_POLICY` is no longer an `extra` knob (meat3 writes it from `pace_policy`).

A profile that is on writes `WDB_PROCESS` with its own names, so a global `games` list that leaves the game out does
not filter it. A profile that is off writes `WDB_MODE=off`: the layer knows no such mode, installs no recon intercepts
and runs as a pass-through (`recon: WDB_MODE=off, recon intercepts not installed (pass-through)`), and `WDB_HUD=0`
keeps the HUD from starting. **A layer built before config file sections** reads `[process ...]` as a malformed line and
would apply every block's lines to every game: install the layer from the same tree as meat3 before using profiles.

The scanner computes the matched profile for each game started with the daemon's file (`games[].profile`, the key or
`""`) and the `baconator.profile` sensor is 1 when the newest game has one (its hint names it).

### 2.2 The master switch (`baconator.enabled`)

"Wendy's Double Baconator: On / Off" (user guide: docs/baconator.md "The switch"). One boolean in the user's settings,
default Off, changed only by `baconator_switch` (PROTOCOL.md). `render_conf` (meat3/core/baconator.py) writes:

- **Off:** `WDB_MODE=off`, `WDB_LIVE=off`, `WDB_PROCESS=<games>` and nothing else (no `[process]` blocks, so no profile
  can turn it back on). The layer runs as a pass-through in games started while it is Off; a running game reading
  `WDB_LIVE=off` drops to one GPU within about a second (the layer's half, branch w4-toggle-layer).
- **On:** the file as before, with `WDB_LIVE=on` after `WDB_MODE`. A game dropped by `WDB_LIVE=off` stays on one GPU
  until restarted unless its `AFR_STATS` says `live=on` again; meat3 reads that field into the game's `live`.

`WDB_LIVE` is on `PENDING_LAYER_KNOBS` until the layer's config.cpp knows it (known-knob table and the unmapped-file
allowlist); a layer without it warns "unknown config key" and ignores the line. The administrator's install-time switch
that `baconator.enabled` used to be is `baconator.scan_always`; meat3d migrates it once at start (`migrate_switch`).
Each running game in `baconator_get` carries `with_it` / `why` (`game_switch_state`), the body a `switch` object
(`switch_line`). The front ends: the tab's large toggle and state line, the tray entry, the TUI's `b`, and
`meat3-baconator on | off | toggle`; the first switch-on with a games list also writes the session file and tries
`systemctl --user set-environment` / `dbus-update-activation-environment` (meat3/osd/baconator.py `apply_to_session`,
`session_state`, `session_advice`).

## 3. Protocol

| Request | Response |
|---|---|
| `{"cmd":"baconator_get"}` | `{"ok":true, "accepted":bool, "can_write":bool, "settings":{...}, "config_file":"/tmp/meat3/wdb.conf", "launch_options":"WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%", "layer":{"installed":bool,"library":"<path or empty>","manifest":"<path or empty>","version":"<string or empty>"}, "gpus":[{"pci","name","vendor","device","driver","boot_vga":bool,"integrated":bool}], "pair":{"a":"<pci>","b":"<pci>","ok":bool,"reason":"<text>"}, "games":[G...], "profiles":{...}}`. Read-only. `G` has `"profile"`: the key of the profile that applies to it, or `""`. |
| `{"cmd":"baconator_set","settings":{"<key>":v,...}}` | `{"ok":bool,"msg":"..."}` plus the `baconator_get` body on success. Whitelisted keys of section 2 only, each validated; all-or-nothing. Needs write permission and the Experimental notice accepted. Writes the user's config, re-renders `wdb.conf`, prints one audit line. |
| `{"cmd":"baconator_profile_list"}` | `{"ok":true,"profiles":{"<key>":{...}}}` (section 2.1). Read-only; `baconator_get` carries the same map as `profiles`. |
| `{"cmd":"baconator_profile_set","key":"<key>","profile":{"<field>":v,...}}` | As `baconator_set`. The fields given are merged over the stored profile (a new one needs `processes`); a setting given as `null` or `""` goes back to the global one. All-or-nothing; at most 64 profiles. Needs write permission and the notice. |
| `{"cmd":"baconator_profile_del","key":"<key>"}` | As `baconator_set`; refused for a key that has no profile. |

`pair`: the two GPUs the layer will use with the current settings (`pair()` in `meat3/core/baconator.py`).
Automatic choice of A follows the layer's own rule (`choose_gpu_a` in `wdb/src/layer/mirror/policy.cpp`, logged as
`MIRROR_GPU_SELECT`; `choose_a()` here predicts it from the PCI inventory): A = `gpu_a`, else the only discrete (not
integrated) GPU of any vendor; with several discrete GPUs (ruling 53) the one with the most connected display
connectors (`connectors` per inventory card, counted as the layer does), among equals the `boot_vga` one, else the lowest
PCI address; with none the `boot_vga` device, else the first. The boot display device is often the CPU's integrated GPU while games
run on the discrete card, which is why a discrete GPU wins. `pair` also carries `a_how` (`knob`, `only_discrete`,
`connected_display`, `boot_vga_discrete`, `first_discrete`, `boot_vga`, `first`), `a_candidates` (the discrete GPUs' addresses) and
`a_ambiguous` (several discrete candidates, `gpu_a` automatic and no display decided it). B = `gpu_b`, else (with `same_device`) A itself, else the first other GPU with the same PCI vendor and device
id as A. `ok` is true when both exist and are identical, or when `same_device` is set and A exists. `reason` is one of
these sentences, `<model>` being the name with `AMD` and `Radeon` removed:

| Case | `ok` | `reason` |
|---|---|---|
| two identical cards | true | `Two <model> found` |
| `same_device` | true | `Test with one card: A and B are two devices on the same <model>` |
| one GPU in the machine | false | `Only one GPU: alternate-frame rendering needs a second, identical card` |
| several GPUs, no twin of A | false | `Only one <model>: alternate-frame rendering needs a second, identical card` |
| B differs from A | false | `GPU B is a different model from GPU A` |
| `gpu_a` or `gpu_b` not present | false | `GPU A (<pci>) is not in this machine` (likewise B) |
| `gpu_a` equals `gpu_b` | false | `GPU A and GPU B are the same card: pick another for B, or use Test with one card` |
| only integrated GPUs (`gpu_a` automatic, no `same_device`) | false | `Only an integrated AMD GPU found: alternate-frame rendering needs two discrete cards` (`AMD` only when A is an AMD device) |
| no GPU | false | `No GPU found` |

The GPU inventory is the GPU backends' cards (their names) plus a sysfs fallback for display-class devices no backend
claimed (`sysfs_gpus`, bounded to 512 entries); integrated AMD parts are recognised by device id (`_AMD_IGPU_IDS`),
the same list `packaging/baconator.sh` uses.

Access: `baconator_get` is answered to every client that can reach the socket (`can_write` says whether the caller may
change anything); `baconator_set` needs membership of the `meat3` group and `experimental.accepted`, and refuses
with a message otherwise. A successful set also prints one audit line (`baconator_set <patch> (uid N)`) to the
daemon's journal. Failure to write `wdb.conf` is not an error of the set: the settings are saved and the message says
the file could not be written.

`G` (one per running process that has the layer loaded): `{"pid":int, "exe":"<name>", "steam_appid":"<id or
empty>", "mode":"recon|mirror|afr", "afr":"on|off|-", "off_reason":"<text>", "b_state":"healthy|degraded|lost|-",
"frame":int, "fps_a":float, "fps_b":float, "handovers":int, "handover_fail":int, "handover_ms_p50":float,
"handover_ms_p99":float, "skipped_pct":float, "verify_mismatch":int, "since_s":float}` and the Stage 2b fields below,
appended (names never change). Fields the log has not produced yet are `null`.

| Field | From | Reduction |
|---|---|---|
| `depth`, `transport`, `pt`, `late_results` | `AFR_INIT`, `AFR_STATS` (`depth`, `transport` = the rung in use, `pt`, `late_results`) | last value; `transport` must be a lower-case word, `depth` at most 16 |
| `queued_avg` | `AFR_STATS depth_hist=a/b/c/d` | mean queue size weighted 1, 2, 3, 4 over the counts added since the previous line (the first line: since the start) |
| `mb_frame`, `mb_s` | `AFR_STATS handover_bytes`, `handovers` | bytes per handover / 10^6; bytes added since the previous line over the lines' time (lines under 50 ms apart are merged) |
| `both_pct` | `AFR_STATS cbs_both`, `a_cbs_exec`, `a_cbs_skipped` | 100 * cbs_both / (a_cbs_exec + a_cbs_skipped): every command buffer reaches A, executed or skipped |
| `pace_hold_ms`, `pace_uneven_pct`, `pace_ft_ms_p50`, `pace_ft_ms_p99` | `AFR_PACE` of the device with the most `releases` | `win_hold_us_p99`, `win_alt_pm` / 10, `win_ft_us_p50`, `win_ft_us_p99` (the cumulative names when a layer writes no `win_*`); a line with `win_releases=0` changes nothing |
| `age_p50_ms`, `age_p99_ms`, `age_added_ms` | `AFR_LAT` `win_k2rel_us_p50`, `win_k2rel_us_p99`, `win_added_us_p50` | / 1000; a line with `win_frames=0` changes nothing |
| `age_render_ms`, `age_queue_ms`, `age_xfer_ms`, `age_hold_ms`, `age_other_ms` | `AFR_LAT` `<part>_a_us_avg`, `<part>_b_us_avg` | mean of the owners that report it, weighted by `rec_a`, `rec_b`; / 1000 |
| `both_top`, `both_top_pct` | `AFR_RESULTS` every `both_<reason>` field | the reason with the highest count and its share of the sum (`""` and 0 when the sum is 0); a future reason is picked up by its name |
| `dep_mb_frame` | `AFR_DEP_TOTAL obs_p50` | / 10^6 (observed dependency bytes of the median frame) |
| `pace_policy` | `AFR_PACE_INIT policy=` | last value, a lower-case word |
| `img_uneven_pct` | `AFR_PACE` (busiest device) `img_alt_pm`, `img_n` | `img_alt_pm` / 10, only when `img_n` > 0 (cumulative: also read from a line with an empty window) |
| `gate_site`, `gate_delayed_pct` | `AFR_GATE` (device with most `decisions`) `site`, `gated`, `decisions` | the site word; 100 * `gated` / `decisions` (`None` when `decisions` is 0, or `gated` > `decisions`) |
| `sync_mb_frame`, `sync_ms_frame` | `AFR_DEP_SYNC_TOTAL` (device with most `syncs`) `bytes`, `syncs`, `us_avg` | `bytes` / `syncs` / 10^6 (0 when `syncs` is 0); `us_avg` / 1000. The line is written once, at the device's destroy |
| `gpu_a_index`, `gpu_a_bdf`, `gpu_a_name`, `gpu_a_how` | `MIRROR_GPU_SELECT a`, `bdf` (`-` is `""`), `name` (control characters replaced, 64 characters), `how` | as written, once per instance |
| `hud_nvml` | `HUD_SOURCE src=nvml state=` `reason=` | `"ok"`, or `"<state>:<reason>"` (reason of letters, digits, `_.-` only); other `src=` values and the `nvml_<query>` lines are not read |

Tags read: `AFR_PACE`, `AFR_LAT`, `AFR_RESULTS`, `AFR_DEP_TOTAL`, and from wave 3 `AFR_PACE_INIT` (the `policy=` field only),
`AFR_GATE`, `AFR_DEP_SYNC_TOTAL`, `MIRROR_GPU_SELECT` and `HUD_SOURCE` (`src=nvml` only). `AFR_LAT_FRAME`, `AFR_PACE_FRAME`,
`AFR_DEP_SYNC` (the per-frame debug line), `AFR_DEP`, `AFR_DEP_TOP` and the other `*_INIT` lines are not read. A field a
layer does not write stays `null`; an unknown field on a line is ignored.

## 4. Finding games and reading their statistics (daemon)

`meat3/core/baconator.py` holds the pure parts (settings whitelist and validation, `render_conf`, the pairing rule,
the log-line parser, the per-game state reducer) and a scanner class that takes `proc_root` so tests can point it at
a fake tree.

Scanner, once per poll, bounded work (the limits are class constants of `Scanner`):

1. List the numeric entries of `/proc`, newest pids first. Identity is pid + start time from `stat`, so a reused pid
   is a new process, + the executable's path from `readlink` of `/proc/<pid>/exe`, with the kernel's ` (deleted)`
   suffix removed so a game whose binary was updated on disk is not reset. For a pid not seen before, read `environ`
   (at most 256 KiB); without `WDB_ENABLE=1`, or with `WDB_DISABLE=1`, remember it as "not ours" and never look
   again. At most 64 new pids are examined per poll (`MAX_NEW`), and a user who already has 16 followed processes
   (`MAX_PER_USER`, candidates and games together, counted by the owner of `/proc/<pid>`) gets no more looked at
   until some end. The daemon's own pid is skipped. An exec keeps pid and start time: an exec of another program
   changes the path, so the process is examined afresh. An exec of the same program does not; it is caught in
   step 4 instead. Never `stat` the `exe` link: that asks the executable's own filesystem, and one process run from
   a hung NFS or FUSE mount would block the scan; `readlink` and every other read here stay inside procfs. The cost
   is one `readlink` per pid per poll.
2. For a candidate, confirm `maps` contains `libVkLayer_wdb_afr` (the variable is inherited by children that never
   create a Vulkan instance). A candidate's `maps` is re-read after 1, 2, 4, 8 s and then every 8 s, not at every
   poll; at most 16 MiB of one file and 32 MiB of `maps` per poll in all. A candidate that has not mapped the layer
   30 s after it was found (`RECHECK_S`) is written off as not ours. At most 32 games are followed at once.
3. Work out whether the layer's own process filter will leave the process alone: `WDB_PROCESS` in the process's
   environment, else (when its `WDB_CONFIG` is the daemon's file) the `games` list of the settings, matched
   against the basenames of the executable and of every `argv` entry, case-insensitively, as the layer does. A
   filtered-out process is marked inactive, not shown and not read; a layer that says `process filter: INACTIVE`
   in its log marks it the same way. The Windows program's name is shown for Wine and Proton processes.
4. Find its log: the fd whose link target ends in `/layer-<something>.log` (at most 4096 fd entries looked at; when
   several match, the one whose name ends in the process's innermost `NSpid` wins, since a child inherits its
   parent's log). Retry after 2, 4, 8 ... 60 s, not at every poll. The link text is a path inside the game's
   container and may name another file on the host, so the file is never opened by that name. Instead
   `/proc/<pid>/fd/<n>` is pinned with `O_PATH` (which opens no device), its link is checked again on the pinned
   descriptor, it must be a regular file owned by the process's real or effective uid, and only then is it
   re-opened read-only and non-blocking through the pinned descriptor and checked once more (same device and
   inode). A fifo, a device, a directory, a file of another user or a swapped fd is refused. Without `O_PATH`
   (not Linux) the same checks are made with `stat`. On every later poll, `readlink` the game's `fd/<n>` again:
   when it is gone or names another file, the game exec'd (the layer opens its log close-on-exec, so the new image
   does not inherit it and opens its own) or the number was reused, and the process is examined afresh as in
   step 1. A layer built before the log was made close-on-exec leaves the old descriptor in the new image; there a
   re-exec of the same program keeps the old log and its numbers until the process exits.
5. Tail it: keep the offset; read at most 256 KiB per poll; when further behind than that, skip to 64 KiB before
   the end and resynchronise on a newline; a file that shrank is read again from the top; a partial line longer
   than 8 KiB is dropped. Never write, never follow a path taken from the file.
6. Parse only lines whose message starts with `AFR_INIT `, `AFR_OFF `, `AFR_STATS `, `AFR_PACE `, `AFR_LAT `, `AFR_RESULTS `, `AFR_DEP_TOTAL `, `MIRROR_STATS `,
   `MIRROR_TOPOLOGY `, `MIRROR_B_DEGRADED `, `MIRROR_B_LOST `, `MIRROR_FALLBACK ` or `HUD_LAYER ` (line grammar:
   `<monotonic ns> T<tid>/<thread> <LEVEL> <message>`; fields are `key=value`, values may be quoted). Unknown keys
   are ignored; a malformed line is skipped. Rates (`fps_a`, `fps_b`) come from the difference of two `AFR_STATS`
   lines (`frames_a`, `frames_b` over the lines' timestamps). An `AFR_OFF` reason code is turned into a sentence
   (`OFF_REASONS`). Text taken from another user's process (program name, reasons) is stripped of control
   characters before it reaches a terminal or a window.
7. Forget a game when its pid is gone, closing its descriptor.

A reading error on one process never stops the others or the poll, and an exception in the poll itself is printed and
the previous list kept.

`meat3/backends/baconator.py`: a `Backend` (`kind = "misc"`, `name = "Wendy's Double Baconator"`) that owns the
scanner. `detect()` returns one instance when the layer is installed system-wide (section 6 paths: library and manifest both
present) or when the config has `baconator.enabled` true; otherwise `[]`, so machines without it see nothing new.

**The scan runs in its own thread** (`baconator-scan`, a daemon thread). A read of another user's `/proc/<pid>` can
block for as long as that user likes (memory backed by their own FUSE mount), and that must stall only the scanner,
never the daemon's poll, its sensors and its safety guards. `sensors()` asks for a scan and waits at most 0.5 s
(`SCAN_WAIT_S`) for it; if the previous scan is still running it does not wait at all, and the last list is reported.
`baconator_get` uses `games_snapshot()`, the list of the last finished scan, and never scans itself. The scanner is told
the `games` list at start and at every config reload, for the filter check above. Sensors (ids
`baconator.*`, for the game most recently started; every row stays present with `value=None` when no game runs):
games running, AFR on (0/1), frames per second on A and on B, handover time p50 and p99 (ms), failed handovers,
share of render command buffers the non-owner skipped (%), device B degraded (0/1); then the Stage 2b rows (appended,
the first nine keep their ids and places): `transport` (3 dmabuf, 2 hostptr, 1 memcpy; the hint names it), `depth`, `queued`,
`pace_hold`, `pace_uneven`, `lat_age_p50`, `lat_age_p99`, `lat_render`, `lat_queue`, `lat_xfer`, `lat_hold`, `lat_other`,
`handover_mb_frame`, `handover_mb_s`, `both_pct`, `both_top_pct` (the hint names the reason) and `dep_mb_frame`; wave 3:
`sync_mb_frame`, `sync_ms_frame`, `gate_site` (0 none, 1 present, 2 token), `gate_delayed`, `img_uneven` and `gpu_a` (the
index; the hint names the card and the rule that chose it). Each
row has value `None` until the line it comes from has been seen. The daemon's `baconator_get`
takes the game list from this backend instance.

## 5. Front ends

**Pure helper `meat3/osd/baconator.py`** (Qt-free, modelled on `meat3/osd/mangohud.py`): `launch_options(config_file)
-> str`, `env_file() -> Path` (`~/.config/environment.d/90-meat3-baconator.conf`, under `XDG_CONFIG_HOME` when set), `global_enabled() -> bool`,
`set_global(enabled, config_file) -> Path` writing `WDB_ENABLE=1` and `WDB_CONFIG=<path>` or deleting the file, with
the same path validation and atomic write. `set_global(True, ...)` is refused by the callers while `games` is empty:
without a process list the layer would load into every Vulkan program of the session.

**GUI** `meat3/gui/baconator.py`, class `BaconatorPage`, tab title "Wendy's Double Baconator", placed after OSD and
before Experimental; a stacked widget whose first page says the Experimental notice must be accepted first (the
gate of `gui/experimental.py`). The page polls `baconator_get` every 2 s while shown. Groups, top to bottom:

1. *Status*: layer installed or not (with the install hint from section 6), the GPUs found, the pairing sentence.
2. *Settings*: mode, frame pattern, execution policy,
   HUD mode and position, games (one line, comma separated), "Test with one card" checkbox, log level. Edits apply
   through `baconator_set`; a rejected change shows the daemon's message and restores the field. The profile dialog gains
   the same wave 3 settings, an Audit field and a **Dependency profile** text box (checked on Save with
   `parse_dep_profile`; the problem line is shown and the dialog stays open).
3. *Start a game with it*: the launch options in a selectable monospace label, and an "In every listed game"
   checkbox (session file; needs a re-login, as the OSD tab says for MangoHud).
4. *Running now*: a table of `games` (program, mode, AFR state and reason, frames per second A / B, handover ms,
   failed handovers, device B state, frame age p50 / p99 ms, unevenness %), empty-state text when nothing runs. The
   other Stage 2b figures are the tooltip of the program cell (`detail_lines` of the CLI module).

   Under *Settings* an **Advanced** button (collapsed by default; its text says "(changed)" while a member is not at its
   default) opens: card A and card B (choices from the inventory plus "Automatic", which names the card the layer will pick), the
   pacer's policy, dependency sync, the audit count (a text field), deferred present depth, frame pacing, frame-start delay, where it is applied, the queue of the real
   present, the measuring run, and "Other knobs" (the `extra` list, comma separated).

**TUI**: a fifth view with the same status, pairing, launch options and running-games table, read-only. Under a game's
row `status_lines` adds up to a few grey lines with the figures that do not fit the table (transport, depth, queue, MB per
frame and second, pacer hold, share on both cards and its main reason, recon bytes, and the frame-age split); a figure
the layer has not logged is left out.

**CLI** `meat3/baconator.py`, launcher `meat3-baconator` (written by `install.sh` to `/usr/local/bin`; global option
`--socket PATH`, or `MEAT3_SOCKET`, default `/run/meat3/meat3.sock`). Stdlib only. As built:

| Command | Does |
|---|---|
| `status [--json]` | The layer, GPUs, pairing, settings, launch options and running games, as the GUI shows them; `--json` prints the daemon's reply. |
| `launch` | Prints the launch options. Falls back to the fixed line when the daemon is down, because the line never changes. |
| `set key=value ...` | Sends `baconator_set`; lists are comma separated (`games=A.exe,B.exe`; `extra=WDB_DIRTY=auto,WDB_VERIFY=1`, where a comma inside a value stays part of it). Prints what it saved and that it takes effect at the next game start; exit 1 with the daemon's message when refused, 2 for an unparseable argument. |
| `session on\|off` | Writes or removes `~/.config/environment.d/90-meat3-baconator.conf`. `on` is refused while `games` is empty. `off` needs no daemon. After a `set` that empties `games`, the session file is removed with a message (`drop_if_unlisted`, shared with the GUI). |
| `doctor` | Eight checks, in order, each printed `ok`, `warn` or `problem` with a hint, exit 1 when any is a problem (a `warn` is not): the daemon answers `baconator_get`; the manifest is found in a loader search path; the library named by the manifest exists and is an ELF for this machine (x86-64 or aarch64); GPUs in the inventory; which card the layer takes as GPU A and why (`warn` when several discrete GPUs compete and `gpu_a` is automatic); pairing verdict; the settings file is readable; the settings file and its directory belong to root and cannot be written by others. |

## 6. Installing the layer

System paths (the layer is inert without `WDB_ENABLE=1`):

| | Library | Manifest |
|---|---|---|
| `packaging/install.sh` | `/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so` | `/etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json` |
| Arch package | `/usr/lib/meat3/wdb/libVkLayer_wdb_afr.so` | `/usr/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json` |

The manifest is `wdb/layer/VkLayer_wdb_afr.json.in` with `@WDB_LIBRARY_PATH@` replaced by the absolute library path.

The library must load inside the Steam Linux Runtime, whose glibc is 2.31: a library built against the host's
newer glibc does not load there. Build order of preference:

1. **Container build** (`wdb/scripts/build-sniper.sh`, needs docker or podman): the Steam Runtime sniper SDK,
   checked by `wdb/scripts/check-abi.sh`. This is the supported artefact and what releases ship.
2. **Prebuilt from the release** matching the installed version, when no container tool is present.
3. **Native build** (cmake, ninja, a C++20 compiler) as the last resort, with a clear warning that it works for
   native Vulkan programs and Proton outside the container only.

As built (`packaging/baconator.sh`, sourced by `install.sh`; a failure is reported and the rest of the install
carries on; with `--baconator`, a failed layer build makes `install.sh` exit non-zero at the end):

- `install.sh` takes `--baconator` (install now) and `--no-baconator` (neither install nor update; an installed layer
  is left alone). Without either: if the layer is already installed it is updated; otherwise it is installed **only
  when two or more discrete AMD GPUs are present**. Discrete means PCI vendor `0x1002`, display class, and not an
  integrated part: the installer carries the same list of APU device ids as the daemon (`BCN_AMD_IGPU_IDS` against
  `_AMD_IGPU_IDS`), so a Ryzen with its iGPU enabled and one Radeon card does not count as two. This is the
  situation of the first test machine, which shows one discrete card and one integrated GPU.
- The three rungs of the build run in the order above. The prebuilt rung needs x86-64 and a checkout exactly on a
  release tag, and checks the kit's SHA-256. The native rung warns, builds, and checks the result against the ABI
  rules; a library that breaks them is not installed. With podman a shim named `docker` is put on `PATH` for
  `build-sniper.sh`; if the user cannot reach the container engine the build runs under `sudo`, and the output is
  handed back to the checkout's owner.
- `STAMP` next to the library records the git tree id of `wdb/` and how it was built. Without `--baconator`, `install.sh` and `update.sh`
  rebuild only when `wdb/` changed; with `--baconator` the layer is always rebuilt. `--uninstall` removes library, manifest and the directory.
- The release workflow builds the layer in the sniper container, runs the ABI check and attaches the kit tarball;
  the Arch package (`packaging/arch/PKGBUILD`) carries the prebuilt library when one was built beforehand, and
  its `arch` is then `x86_64` instead of `any`.

## 7. Mock daemon, tests, docs

- `meat3/core/mockd.py` answers `baconator_get` / `baconator_set` with in-memory state: two mock RX 9070 XT in the
  inventory, a pairing verdict, and one simulated running game whose counters advance with time (so the GUI and TUI
  can be developed and smoke-tested without hardware). `baconator_set` applies the same validation as the daemon
  (shared pure code).
- Stdlib `unittest` (these run in CI): `tests/test_baconator.py` for validation, `render_conf`, the pairing rule,
  the log parser and reducer (fed with real line formats from `wdb/docs/AFR.md` section 7 and
  `wdb/docs/MIRROR_LOG_FORMAT.md`), the scanner against a fake `/proc` tree (including a hostile one: fifo instead
  of a log, a symlinked fd, a huge log, garbage lines), the daemon dispatch (permission, notice gate, all-or-nothing
  set), the pure launch / session helper under a redirected `XDG_CONFIG_HOME`, and the CLI against the mock.
- `tests/test_gui_smoke.py`: a "Wendy's Double Baconator tab" section and `baconator-dark.png` /
  `baconator-liquid.png`; update the pinned mock counts if the mock gains a device.
- Docs: `docs/baconator.md` (what it is, what it needs, install, settings, starting a game, reading the status,
  limits, troubleshooting), rows in `README.md`, `docs/usage.md`, `docs/configuration.md`, `docs/install.md`,
  `PROTOCOL.md`.

## 8. Work packages

| WP | Scope | Files it owns |
|---|---|---|
| C1 | Core, daemon, backend, mock, protocol | `meat3/core/baconator.py`, `meat3/backends/baconator.py`, `meat3/core/config.py`, `meat3/daemon/meat3d.py`, `meat3/core/mockd.py`, `PROTOCOL.md`, `docs/configuration.md`, `tests/test_baconator.py` |
| C2 | GUI tab and the pure launch / session helper | `meat3/osd/baconator.py`, `meat3/gui/baconator.py`, `meat3/gui/app.py`, `tests/test_gui_smoke.py`, `tests/test_baconator_launch.py`, `docs/screenshots/baconator-*.png` |
| C3 | TUI view and the CLI | `meat3/tui.py`, `meat3/baconator.py`, `tests/test_baconator_cli.py`, TUI tests |
| C4 | Installer, package, updater, release workflow, user docs | `packaging/*`, `.github/workflows/release.yml`, `docs/baconator.md`, `docs/install.md`, `docs/usage.md`, `README.md` |

## 9. The switch: WDB_MODE=off and WDB_LIVE (the layer's half)

The owner asked for "a way to toggle it on/off in meat3". The layer gives meat3 two knobs, both on the daemon-file allowlist
(`src/common/config.cpp`, BEGIN / END unmapped-file knobs) and both valid in the environment, in the daemon-written file and
inside a `[process <name>]` section (they are ordinary `Config` lookups):

- `WDB_MODE=off`: for games started while the switch is off. Decided at the first `vkCreateInstance`: the layer is loaded
  but passes everything through exactly as an inactive process filter does: no device B, no recon, no threads, no HUD. One
  INFO line: `WDB_OFF mode=off: the layer passes everything through (WDB_PROCESS matched='<name>')`.
- `WDB_LIVE=on|off` (default on): the master switch for games that are already running. In mirror and afr mode, when
  `WDB_CONFIG` names a file in the environment, a small thread `wdb-live` stats the file every 250 ms and re-reads it on a
  change under the same trust rule as at start (`read_config_file`; the environment still wins over the file). It is its
  own thread, not the HUD sampler: the sampler exists only with the HUD on (H1), runs at the HUD's period (up to 5 s) and
  at nice 19. The thread touches no Vulkan object; the action happens on the application's own `vkQueuePresentKHR`, after
  the present (a frame boundary), in `mirror/sync.cpp live_apply` (one atomic load while the switch is on):
  - afr: AFR's one-way turn-off, `AFR_OFF dev=D<n> reason=live_off frame=<f>`. Frames already in the deferred queue are
    presented by the present thread as for every other reason (never dropped); every later frame is A's.
    "Off" then means the second GPU is idle: after the turn-off, AFR's route is `mirror` (both devices execute every
    command buffer), so without more B would keep rendering every frame in the background. At the first application
    present at which nothing B owes is outstanding, B is put to rest by the same degrade as mirror mode (the line below,
    with `waited_presents=` the presents since the turn-off): B makes no further driver call for the game
    (`b_calls_after_degrade` stays 0, `b_submits` frozen) and its queues go idle. The conditions are a pure function,
    `live_logic.h b_rest_after_live_off` (unit-tested in `tests/unit/test_live.cpp`), checked in this order: the switch
    is off; AFR is off with reason `live_off`; B is still healthy; no record is in the deferred present queue (a frame B
    rendered may still be queued, its handover, B's copy-out and the transport's slot, still to come; at depth 0 the
    handover completes inside the application's present); no results record is undelivered from B (queries and readback,
    `ResCore` undelivered); no query's result exists on B only (`afr::queries_on_b`, kept by `QueryPoolCore::set_own`: a
    query B ended while it owned the frame is read from B until a later submit or reset moves it; after the turn-off
    every query ends on both devices); no overlapped dependency copy is in flight (`WDB_AFR_DEPSYNC_WAIT=gpu`,
    `afr::dsync::jobs_in_flight`: a job's copy-out or copy-in may still be queued on B; review F1, bench 24.11). The
    CPU-waited dependency copy completes inside the present and needs no condition. This applies to reason `live_off` ONLY: every other AFR turn-off reason
    (`handover`, `b_incomplete`, `xfer_lost`, ...) keeps today's behaviour, B executing the mirrored work. The condition
    is checked only while it can still change: once B is at rest (or for another reason) it costs the atomic loads.
    Measured on the RTX 5080 (one card as both devices, exec=owner, 600 frames, the file flipped off after 1 s): afr_draw,
    afr_deep, afr_dep_occlusion, afr_dep_occlusion_copy and afr_dep_readback at depth 2 and at depth 0 all pass with every
    frame presented; B at rest 0-2 presents after `AFR_OFF`; `b_submits` identical in every `MIRROR_STATS` after it;
    `b_calls_after_degrade=0`; `AFR_RESULTS q_lost=0 rb_lost=0 rb_undelivered=0`. Before this change the same afr_draw run
    went on from `b_submits=372` to 1076 after `AFR_OFF` with `b_state=healthy`. GPU utilisation cannot show it on that
    machine: one card is both A and B (and runs the desktop), so the counters are the evidence.
  - mirror: device B is degraded at once (the D1 degrade, whatever `WDB_B_FAIL` says: the owner asked):
    `MIRROR_B_DEGRADED reason=live_off what=live_switch object=- vk=VK_SUCCESS b_lag_ms=<n> since_write_ms=<n> waited_presents=<n>`
    at INFO (the failure reasons stay ERROR; `waited_presents` is 0 in mirror). Counted in `degrade_events`; the game
    continues on A alone.
- Turning it back on in a running game is NOT done (`live_logic.h turn_on_sound()`): after AFR's turn-off the pacer and
  the frame-start gate are off for good (F7) and the present thread's state is single-owner; after a mirror degrade every
  object created since exists on A only and B has missed submits, memory writes and layout transitions. The candidate
  "re-arm at the next swapchain creation when B never stopped mirroring non-frame work" no longer holds under afr either:
  B is put to rest after a `live_off` turn-off (above), so it misses everything after it, as in mirror; re-arming would
  also need a pacer, gate and present-thread restart that the layer does not have. The layer logs once
  `LIVE_ON_RESTART_NEEDED source=reload file_age_ms=<n> (...)` and reports `live=off_restart_needed`: meat3 shows
  "restart the game to turn it back on".

Log lines (INFO; only ever appended to):

```
LIVE_INIT live=<on|off> source=<env|file|default> watcher=<on|none|pin_failed|start_failed> period_ms=250 file=<path|->
LIVE_OFF requested source=reload file_age_ms=<ms from the file's mtime to the re-read> (...)
LIVE_ON_RESTART_NEEDED source=reload file_age_ms=<n> (...)                    once per process
LIVE_CONFIG reload: ...                                                       WARN: a refused file or a bad value (once per reason)
WDB_OFF mode=off: ...
```

`AFR_STATS` and `MIRROR_STATS` end with `live=<on|off|off_restart_needed>`. Time from the file write to the switch =
`file_age_ms` of `LIVE_OFF requested` plus the monotonic gap to the `AFR_OFF` / `MIRROR_B_DEGRADED` line (both carry
the log's monotonic timestamp): about 150-230 ms on the RTX 5080 (one card as both devices, afr_draw / afr_deep at depth 2
and mirror). A `WDB_LIVE=off` already in the file when the game starts drops each device at its first present.
Benches: `scripts/test-afr-lavapipe.sh` step 21 (21.1-21.3 and 21.5-21.8 also check that B is put to rest: the degrade
line after `AFR_OFF`, `b_state=degraded`, `b_submits` frozen; 21.5 / 21.6 at depth 0; 21.7 / 21.8 with results owed by
B), `scripts/test-mirror-lavapipe.sh` 5.20; unit tests `tests/unit/test_live.cpp` and, for `queries_on_b`,
`tests/unit/test_afr_results.cpp`.

