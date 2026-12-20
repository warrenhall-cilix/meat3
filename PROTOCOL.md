# meat³ daemon protocol

Socket: `/run/meat3/meat3.sock` (stream Unix socket). The daemon runs as root. The socket is mode 0660, owned by group `meat3`; the installer adds the desktop user to that group.

Framing: one JSON object per line, in both directions. Every request gets exactly one response line.

## Requests

| Request | Response |
|---|---|
| `{"cmd":"hello"}` | `{"ok":true,"version":"0.1","host":"...","backends":[{"kind":"gpu","name":"..."}]}` |
| `{"cmd":"snapshot"}` | `{"ok":true,"t":<unix time>,"sensors":[S...],"controls":[C...]}` |
| `{"cmd":"apply","id":"<control id>","value":<v>}` | `{"ok":bool,"msg":"..."}` |
| `{"cmd":"reset_stats"}` | `{"ok":true}` (clears min/max/avg) |
| `{"cmd":"osd_get"}` | `{"ok":true,"enabled":bool,"items":["sensor id",...],"hotkey":"KEY_RIGHTCTRL+KEY_F12"}` |
| `{"cmd":"osd_set","enabled":bool?,"items":[...]?,"hotkey":"RIGHTCTRL+F12" or ["KEY_…",...]?}` | `{"ok":true}`; a new hotkey is live at once (1–4 keys, last one not a modifier) |
| `{"cmd":"osd_toggle"}` | `{"ok":true,"enabled":bool}` |
| `{"cmd":"update_status"}` | `{"ok":true,"installed":"<git describe>","behind":int\|null,"commits":["<hash> <subject>",...],"checking":bool,"running":bool,"log":[lines],"error":"...","can_update":bool}`. Starts a background GitHub check if the last one is over 6 h old. |
| `{"cmd":"update_check"}` | `{"ok":true}`; fetches in the background, poll `update_status` |
| `{"cmd":"update_start"}` | `{"ok":bool,"msg":"..."}`; pulls and reinstalls in a separate systemd unit, which restarts meat3d. Only the owner of the git checkout (or root) may start it. |
| `{"cmd":"experimental_get"}` | `{"ok":true,"accepted":bool,"hard_max_scale":1.5,"amdgpu_vrm":{...},"guards":[{name,sensor,above,count,control,value,enabled}],"user_guards_list":bool,"smufw":{"devices":[{pci,pmfw_hex,vrm_bus_open,installed,pinned,reboot_needed,note}],"hook":bool},"smufw_run":{action,running,rc,log},"can_write":bool}`. Read-only. |
| `{"cmd":"experimental_set","settings":{"<key>":v},"guards":{"<guard name>":{"above":n,"enabled":b}},"reset_guards":bool?}` | `{"ok":bool,...}` (same body as `experimental_get` on success). Whitelisted keys only: `experimental.accepted`, `amdgpu_vrm.{allow_writes,restore_on_stop,experimental_mps_writes,max_tbp_scale,max_tdc_scale,max_offset_mv,mps_offset_lsb_mv}`. Writes the user's config file, re-reads it in the daemon and the backends (no restart). |
| `{"cmd":"smufw_run","action":"pin"|"restore"}` | `{"ok":bool,"msg":"..."}`; runs `meat3-smufw` as root in the background; progress in `experimental_get`'s `smufw_run`. Needs the notice accepted. |
| `{"cmd":"hwinfo_get","section":"<id>","refresh":bool?}` | `{"ok":true,"section":"<id>","t":<unix time>,"root":bool,"tree":N}`; `N` is `{"id","title","note"?,"rows":[[label,value,sens,level],...],"pre"?,"children":[N...]}` (`sens` marks a serial number, UUID, MAC address or other identifier for the client to hide; `level` is `""`, `"warn"` or `"bad"`; a reading that is missing is the text `not available: <reason>`). Read-only, any user who can open the socket. `section` is one of the fixed ids `summary cpu memory board pci storage gpu displays usb network audio inputs system`; anything else is `{"ok":false,"msg":"unknown section"}`. The client never sends a path, command or opcode: the daemon runs fixed readers (sysfs/procfs/SMBIOS; NVMe Get Log Page for log ids 01h/02h/03h only; `smartctl -n standby` and the optional `nvidia-smi`, `iw`, `fwupdmgr` only if installed). Results are kept: static sections until `refresh:true` (and a refresh is honoured at most every 2 s), live ones for 5-30 s. `root` is false when the daemon cannot read root-only data. Older daemons answer `unknown cmd`; the GUI then reads the data itself. See [docs/system.md](docs/system.md). |
| `{"cmd":"baconator_get"}` | `{"ok":true,"accepted":bool,"can_write":bool,"settings":{...},"config_file":"/tmp/meat3/wdb.conf","launch_options":"WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%","layer":{"installed":bool,"library":"...","manifest":"...","version":"..."},"gpus":[{pci,name,vendor,device,driver,boot_vga,integrated}],"pair":{"a":"<pci>","b":"<pci>","ok":bool,"reason":"..."},"games":[G...]}`. Read-only. Wendy's Double Baconator: see below. |
| `{"cmd":"baconator_set","settings":{"<key>":v,...}}` | `{"ok":bool,"msg":"..."}`, plus the `baconator_get` body on success. Keys of the `baconator` section only (see [configuration.md](docs/configuration.md#wendys-double-baconator)), each validated; one bad key and nothing is changed. Needs the notice accepted. Writes the config file and `/tmp/meat3/wdb.conf` (no restart; a game reads it when it starts). |
| `{"cmd":"baconator_switch","on":bool}` | As `baconator_set`. The master switch "Wendy's Double Baconator: On / Off" (`baconator.enabled`, Off after install). Off is always allowed to a writer (no notice needed) and writes `WDB_MODE=off` `WDB_LIVE=off` (no profile blocks) into `/tmp/meat3/wdb.conf`; On needs the notice and writes the configured mode plus `WDB_LIVE=on`. The `baconator_get` body carries `"switch":{"on":bool,"line":"On: 2 games running with it"\|"Off"\|"Off for <game> until it is restarted"}`, and each running game `"with_it":bool` and `"why":"..."` (empty when it runs with it in AFR) and `"live":"on"\|"off"\|null` (the layer's AFR_STATS live=). The body also carries `"clocks":{"active":bool,"line":"...","cards":[{"pci","level","held":bool,"sclk_mhz","busy","note"}]}`: the "Hold GPU clocks while active" option (`baconator.hold_clocks`, set through `baconator_set`; meat3d sets the pair's amdgpu performance level to `high` while the switch is On and restores it, docs/baconator.md "Hold GPU clocks"). |
| `{"cmd":"baconator_profile_list"}` | `{"ok":true,"profiles":{"<key>":{name,processes,enabled,mode?,pattern?,exec?,hud?,depth?,pace?,pace_policy?,latency?,latency_site?,present_queue?,report?,depsync?,audit?,dep_profile?}}}`. Read-only. Per-game profiles, keyed by Steam app id or program name (wdb/docs/MEAT3.md section 2.1); `baconator_get` carries the same map as `profiles`, and each running game `G` its matched `"profile"` key (or `""`). |
| `{"cmd":"baconator_profile_set","key":"<key>","profile":{"<field>":v,...}}` | As `baconator_set`. Merged over the stored profile (a new one needs `processes`); a setting sent as `null` or `""` goes back to the global setting. All-or-nothing; same permission rules as `baconator_set`. |
| `{"cmd":"baconator_profile_del","key":"<key>"}` | As `baconator_set`; refused when the key has no profile. |

`S` is a Sensor dict (see `meat3/core/model.py`) plus `"min"`, `"max"` and `"avg"`. All three are floats or null, kept by the daemon since start or since the last `reset_stats`.

`C` is a Control dict.

`G` is one running process that has the Wendy's Double Baconator layer loaded, newest first:
`{"pid":int,"exe":"<name>","steam_appid":"<id or empty>","mode":"recon|mirror|afr","afr":"on|off|-","off_reason":"<text>","b_state":"healthy|degraded|lost|-","frame":int,"fps_a":float,"fps_b":float,"handovers":int,"handover_fail":int,"handover_ms_p50":float,"handover_ms_p99":float,"skipped_pct":float,"verify_mismatch":int,"since_s":float}`.
Stage 2b fields, appended to `G` (a field the log has not produced is `null`; names are never changed):
`depth` (int), `transport` (`"dmabuf"|"hostptr"|"memcpy"`), `pt` (`"on"|"off"`, the present thread), `late_results` (int),
`queued_avg` (float, frames in the deferred queue since the last statistics line), `mb_frame` and `mb_s` (megabytes,
10^6 bytes, handed over per frame and per second), `both_pct` (share of command buffers run on both devices),
`pace_hold_ms`, `pace_uneven_pct`, `pace_ft_ms_p50`, `pace_ft_ms_p99` (pacer: hold p99, unevenness, release interval),
`age_p50_ms`, `age_p99_ms`, `age_render_ms`, `age_queue_ms`, `age_xfer_ms`, `age_hold_ms`, `age_other_ms`,
`age_added_ms` (frame age and its split), `both_top` (text, the main reason work ran on both devices; `""` when none)
and `both_top_pct`, `dep_mb_frame` (recon). They come from the layer's `AFR_STATS` (appended fields), `AFR_PACE`,
`AFR_LAT`, `AFR_RESULTS` and `AFR_DEP_TOTAL` lines; a layer that does not write a line leaves its fields `null`.
`settings` gains `depth`, `pace`, `latency`, `latency_site`, `present_queue` and `report` (strings; see
[configuration.md](docs/configuration.md#wendys-double-baconator)); wave 3 adds `pace_policy` (`release|image`), `depsync`
(`off|auto`) and `audit` (`"0"` or a frame count as a string), and `latency_site` also takes `token`. A profile takes the
same three and `dep_profile` (text: its limits and grammar are in configuration.md; a bad text is refused with
`dep_profile line N: ...`; `null` or `""` removes it).
Wave 3 fields of `G`, appended (`null` until the log line is seen): `pace_policy` (`"release"|"image"`, `AFR_PACE_INIT`),
`img_uneven_pct` (`AFR_PACE img_alt_pm` / 10, once `img_n` > 0: unevenness of the image-complete intervals),
`gate_site` (`"present"|"token"|"none"`) and `gate_delayed_pct` (100 * `gated` / `decisions`; `AFR_GATE`, busiest device),
`sync_mb_frame` and `sync_ms_frame` (`AFR_DEP_SYNC_TOTAL`: `bytes` / `syncs` / 10^6 and `us_avg` / 1000; 0 when `syncs` is 0),
`gpu_a_index`, `gpu_a_bdf`, `gpu_a_name`, `gpu_a_how` (`MIRROR_GPU_SELECT` `a`, `bdf`, `name`, `how`) and `hud_nvml`
(`"ok"` or `"unavailable:<reason>"`, `HUD_SOURCE src=nvml`). Their sensors are `baconator.sync_mb_frame` (MB),
`sync_ms_frame` (ms), `gate_site` (0 none, 1 present, 2 token), `gate_delayed` (%), `img_uneven` (%) and `gpu_a` (index; the
hint names the card).
The daemon reads these from the layer's log, so a field the log has not produced yet is `null`. `fps_a` and
`fps_b` come from the frame counts of the last two `AFR_STATS` lines. `skipped_pct` is the share of the
game's command buffers that one of the two cards left out (in alternate-frame rendering a render command
buffer runs on the frame's owner only). `since_s` is the age of the process.

`gpus` lists every display device: the GPU backends' cards, and from sysfs any card no backend drives.
`pair` is what the layer will use with the current settings: GPU A is `gpu_a`, else the discrete AMD card
that is the boot display, else the first discrete AMD card; GPU B is `gpu_b`, else the first other card of
the same model. `reason` is a sentence for the user.

The same statistics reach `snapshot` (and so the web UI and the OSD) as sensors of the device
"Wendy's Double Baconator", for the game started most recently: `baconator.games`, `baconator.afr` (0/1),
`baconator.fps_a`, `baconator.fps_b`, `baconator.handover_p50`, `baconator.handover_p99` (ms),
`baconator.handover_fail`, `baconator.skipped_pct` and `baconator.b_degraded` (0/1), then the Stage 2b rows
`baconator.transport` (3 dmabuf, 2 hostptr, 1 memcpy), `depth`, `queued`, `pace_hold` (ms), `pace_uneven` (%),
`lat_age_p50`, `lat_age_p99`, `lat_render`, `lat_queue`, `lat_xfer`, `lat_hold`, `lat_other` (ms),
`handover_mb_frame` (MB), `handover_mb_s` (MB/s), `both_pct`, `both_top_pct` (%) and `dep_mb_frame` (MB). The rows stay, with no
value, while no game runs. The device is there when the layer is installed system-wide or `baconator.enabled`
is set.

The daemon writes `/tmp/meat3/wdb.conf` when it starts, after every accepted `baconator_set`, and again if
the file disappears or stops being root's; only root can write in `/tmp/meat3`. A `/tmp/meat3` someone else made
is renamed to `/tmp/meat3.unsafe-<time>-<random>` and a new one made; the installer also has systemd-tmpfiles make it
at boot.

## OSD

The daemon keeps the OSD state and writes the selected sensors as text lines to `/run/meat3/osd.txt` every poll, and a copy to `/tmp/meat3/osd.txt`; Steam's game container can see `/tmp` but not `/run`. The values are written even while the OSD is off, because MangoHud keeps its own shown/hidden state:

- **In-game:** the generated MangoHud config reads that file.
- **Desktop:** the GUI's overlay window reads the socket.

The hotkey (evdev, read by the daemon) flips `enabled`. It also toggles MangoHud through `mangohudctl` when available.
