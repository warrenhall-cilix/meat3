# Development

## Layout

```
meat3/
  daemon/      meat3d: polls backends, serves the socket, runs guards, hotkey, OSD file
  backends/    one module per kind of hardware; discovered automatically
  core/        data model, config, formatting, updater, mock daemon
  gui/         Qt desktop app (PySide6)
  hwinfo/      System tab data: read-only collectors (also `python3 -m meat3.hwinfo`)
  osd/         MangoHud config generation, hotkey parsing
  web/         read-only web UI and /metrics
  tui.py       curses UI
  cotune.py    meat3-cotune
  gputune.py   meat3-gputune
  skutable.py  meat3-skutable
  cpubin.py    meat3-bin
kmod/          meat3_smu (RDNA4 metrics) and the custom SKU amdgpu patch
packaging/     installer, updater, systemd units, default config, Grafana dashboard
tools/         dashboard generator, RDNA4 helpers, screenshot and validation scripts
tests/         unit tests
```

## How it fits together

`meat3d` runs as root. When it starts, it:
1. imports every module in `meat3/backends/` that doesn't start with `_`;
2. calls `detect()` on each `Backend` subclass;
3. keeps the instances that detect returns.

Then, once each `poll_interval_s`, it:
1. collects `sensors()` and `controls()` from every backend;
2. updates min/max/avg;
3. checks the guards;
4. writes the OSD file.

**Clients:** the desktop app, TUI and web UI connect to `/run/meat3/meat3.sock` and exchange JSON
lines. The protocol is in [PROTOCOL.md](../PROTOCOL.md).

**Permissions:** the socket is group `meat3`, mode 0660. The daemon only accepts requests that
change something from root or members of `meat3`. It checks this with `SO_PEERCRED`.

## Writing a backend

Subclass `meat3.core.model.Backend`:

| Method | Rules |
|---|---|
| `detect()` (classmethod) | Return one instance per device found, or `[]`. Must never raise and never write to hardware. Missing permissions or modules mean returning `[]` or a reduced backend |
| `sensors()` | Read-only, called about once a second. Should finish in under 200 ms. Keep a row with `value=None` when a reading is missing this poll, rather than dropping it |
| `controls()` | Read-only. Report the current value read back from the hardware, with `min`/`max`, and `available=False` plus a `hint` when a control can't be used |
| `apply(id, value)` | Must check type and range itself and refuse anything outside the advertised limits. Returns `(ok, message)` |

**Sensor and control ids** must be stable and unique, for example `nv0.clk.gpc` or
`net.enp14s0.rx`. Saved OSD items, graphs, profiles, guards and Prometheus series all refer to
them.

**Fields:**
- `group` is the tree path, with `/` between levels.
- `hint` is the tooltip. Use it to say where the value comes from and anything the reader should
  know about it.

**Testing the System tab:** `meat3/hwinfo` collectors take a `Ctx` with a root directory; `tests/hwinfo_fixture.py` builds a made-up PC
(`tests/fixtures/hwinfo/pc1` is a generated copy; privileged answers sit in its `_replay/` folder). `tests/test_hwinfo.py` and, with
PySide6, `tests/test_gui_system.py`. A new section: a `collect_*` function returning a `Node`, one line in `SECTIONS`.

**Testing a backend:** constructors take root paths (`sys_root`, `proc_root`), so tests can point
them at a fake tree in a temporary directory. See `tests/test_network.py` or
`tests/test_storage.py`.

## Running from the checkout

```sh
python3 -m meat3.core.mockd --socket /tmp/meat3-mock.sock     # fake hardware, no root needed
python3 -m meat3.gui --socket /tmp/meat3-mock.sock
python3 -m meat3.tui --socket /tmp/meat3-mock.sock
sudo python3 -m meat3.daemon --once                           # real hardware: poll once and print
```

`MEAT3_SOCKET` works in place of `--socket`.

## Tests

```sh
python3 -m pytest -q tests                                    # needs pytest; GUI tests are skipped without PySide6
QT_QPA_PLATFORM=offscreen python3 tests/test_gui_smoke.py     # GUI smoke test
```

The GUI smoke test also writes the screenshots in `docs/screenshots/`.

### End-to-end test on Linux (Wendy's Double Baconator)

```sh
tests/e2e/baconator_docker.sh                 # needs Docker; about 3 minutes once the image exists
tests/e2e/baconator_docker.sh --skip-unit     # without the unit-test runs at the end
```

The unit tests run meat³'s Baconator side against a fake `/proc` and a mock daemon. This test runs the real
thing: in the arm64 Debian container of `wdb/scripts/test-afr-lavapipe.sh` (the same cached image: lavapipe, Xvfb,
Python 3) it builds the layer and `wdb_smoke` from the tree, installs meat³ under `/opt/meat3` and the layer
system-wide, starts the real `meat3d` as root, and checks through `meat3-baconator` and the socket:

- `/tmp/meat3/wdb.conf`: a `/tmp/meat3` a user made first is moved aside, the file is root-owned 0644, its
  contents after accepted and refused `baconator_set` calls (all or nothing), and it comes back when deleted;
- who may change settings: a member of `meat3` may, a user outside it cannot even connect, a supplementary
  member (how `meat3-web` runs) may read only;
- games started as ordinary users with the launch line (`WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf`): `wdb_smoke`
  AFR scenarios listed with the right pid, program, Steam app id, mode and state, counters advancing, sane
  frame rates, the nine `baconator.*` sensors, a second game as a second entry, a game that exits gone, a process
  with `WDB_ENABLE=1` but no Vulkan instance never listed;
- hostile processes on a real `/proc` (`tests/e2e/hostile.py`): a FIFO as the log descriptor, one flipping between
  a file and a FIFO, a root-owned `layer-*.log`, a symlink, a 64 GiB sparse log, a process that execs another
  program, one that execs itself, a reused pid (`tests/e2e/pidat.c`). The daemon must not block, crash or read more
  than a bounded amount. inotify watches the FIFOs, the root-owned file, the symlink and its target: any real open
  (an `O_PATH` pin raises no event) or read of them fails the test, and a control read by the test itself proves
  the watch sees one. The daemon's descriptor table is also sampled every 50 ms, which shows only that nothing is
  held open for long;
- the unit tests again, on Linux, as an ordinary user and as root.

AFR on lavapipe needs the one-card test mode (the `same_device` setting) and lavapipe's memory token
`WDB_TEST_MEM=shadow_cached`. meat³ refuses `WDB_TEST_*` in `extra`, so the games get the token from their own
environment, next to `WDB_CONFIG`; the layer merges the two knob by knob. Everything else comes from the file the
daemon wrote. The container gets `CAP_SYS_PTRACE` (root has it on a real machine; reading another user's
`/proc/<pid>/environ`, `maps` and `fd` needs it) and `CAP_SYS_ADMIN` (only for the pid-reuse check). Logs (the
daemon's output, each game's output, every status reply) land in `wdb/build-e2e/baconator-e2e-logs/`. Root builds
and writes these inside your checkout; on the way out the container gives `wdb/build-e2e` back to the owner of the
checkout, so on a Linux host no `sudo` is needed to remove or rebuild it.

**Installer and package on real Linux** (needs Docker; about half an hour in all, the Arch part runs as
linux/amd64 under emulation on an arm64 Mac): `tests/e2e/packaging_docker.sh [debian|debian-root|arch|workflow|citests|all]`.
`debian` runs `packaging/install.sh` in a Debian stable container (with and without the layer, the native build
ladder, the Vulkan loader on lavapipe, a second run, `update.sh`, the release-kit path, `--uninstall`); `arch` runs
`makepkg` from the PKGBUILD, `pacman -U`, `pacman -R` and a pacman repository built the way the workflow does it;
`workflow` runs actionlint and checks the kit names; `citests` runs the workflow's test step. `systemctl` is a
stub in the Debian container. Set `E2E_LAYER_SO` to a real x86_64 `libVkLayer_wdb_afr.so` (from
`wdb/scripts/build-sniper.sh`) for the Arch package; without it a stand-in library is used. Run `wdb/scripts/build-sniper.sh` first for full coverage: with no kit in
`wdb/dist` the release-kit checks fail as skipped unless `E2E_ALLOW_SKIP=1` is set.

**Other scripts:**
- `tools/shots_live.py`: takes screenshots against a running daemon instead of the mock.
- `tools/validate_cpu_amd.py` (run as root): cross-checks SMU power table fields against RAPL, MSRs
  and k10temp.

## Continuous integration

`.github/workflows/ci.yml` runs on every push and pull request (release builds are
`.github/workflows/release.yml`, on tags). Five independent jobs on ubuntu x86_64 runners; a newer push
to the same branch cancels the run in progress.

| Job | What it runs | Locally |
|---|---|---|
| `python` (3.13, 3.14) | the meat3 unit tests | `python3 -B -m pytest -q --ignore tests/test_gui_smoke.py tests` |
| `layer` | generator check, native layer build, `ctest` | `python3 wdb/codegen/gen.py --check`, then in `wdb/`: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -- -j4 && ctest --test-dir build --output-on-failure` |
| `lavapipe` (mirror, afr) | the two lavapipe benches in Docker, natively on x86_64 | `WDB_LAVAPIPE_PLATFORM=linux/amd64 wdb/scripts/test-mirror-lavapipe.sh` (and `test-afr-lavapipe.sh`); on an arm64 Mac leave the variable unset |
| `sniper` | release build in the Steam Runtime sniper SDK with the ABI check; the kit tarball is uploaded as an artifact | `wdb/scripts/build-sniper.sh` |
| `shell` | `bash -n` and `shellcheck -S error` over `packaging/*.sh` and `wdb/scripts/*.sh` | `shellcheck -S error -e SC1087 packaging/*.sh wdb/scripts/*.sh` |

The benches build their own Docker image; CI keeps it in the Actions cache (keyed by the Dockerfile text the
scripts build, plus the ISO week, so the moving `debian:trixie` base (and its Mesa) is refreshed weekly) so only the
first run each week, and runs after a Dockerfile change, pay the `apt-get`. A bad cache entry costs one rebuild
(the load step only warns). When a bench fails, its log directory (`lavapipe-logs` for mirror,
`lavapipe-logs-afr` for afr) is uploaded as the `lavapipe-logs-<bench>` artifact. The workflow sets
`defaults.run.shell: bash` so pipelines run with `pipefail`; keep it, as the default shell would hide a failing
`pytest | tee`. The shellcheck findings in the notes were measured with 0.11.0; the runner has Ubuntu's 0.9.0. Actions are pinned by commit;
when updating one, change the commit and the release named in the trailing comment together. Check a change to the
workflow with `actionlint`.

## PySide6 on Python 3.10/3.11

On Python 3.12 and later, any recent PySide6 works; 6.12 on 3.14 has been tested.

On 3.10 and 3.11, use `pip install 'pyside6==6.9.*'`. PySide6 6.12 on 3.10 releases `None` too
many times on every void call, and later crashes with `none_dealloc` or `free(): invalid pointer`.
The desktop app detects this and installs a workaround for the first problem, but not the second.

## What the desktop app relies on from the daemon

These are in addition to [PROTOCOL.md](../PROTOCOL.md):

**osd.txt:**
- One line per OSD item, in `osd_get.items` order, formatted `<label>: <value unit>` by
  `meat3.core.fmt.osd_line`.
- Labels never contain `:` or `#`.
- The file is replaced atomically and is empty while the OSD is off.

**Requests:**
- `osd_get` may include `"file"`, the osd.txt path, which the MangoHud generator then uses.
- Failed or unknown requests return `{"ok": false, "msg": "..."}`.
- `apply` on an `action` control is sent `"value": true`.
- After a successful `apply`, the next `snapshot` shows the new value. A control's `available` and
  `hint` may change between snapshots; for example, fan speed only becomes available in manual
  mode.

**Connections and ids:**
- Connections stay open across requests, and several clients can be connected at once.
- Sensor ids and their order are stable; the tree adds rows in first-seen order.

## Releases

Versions are `vX.Y.Z` tags, and every pull request merged into `master` makes one: the `version` workflow
tags the merge commit with the next version (`packaging/next_version.py`: label the pull request `major` or
`minor`; anything else is a patch), then calls the `release` workflow, which runs the tests on Arch, builds the
package, attaches it to a GitHub release and refreshes the pacman repository on the `gh-pages` branch
(`docs/install.md` has the user side). A push to `master` that is not a merged pull request makes no release.
The update button installs the newest `vX.Y.Z` release, never commits between releases. The tag is the version:
`meat3/__init__.py` and the PKGBUILD's `pkgver` only give the starting point before the first tag.
`tools/release.sh` still cuts one by hand.

## Commits

Changes reach `master` through pull requests. Run the tests before pushing. Never rewrite history on
`master`: developers' checkouts pull with `--ff-only`.
