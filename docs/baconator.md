# Wendy's Double Baconator

**Experimental.** A Vulkan layer that is built to drive two identical AMD GPUs with alternate-frame rendering (AFR): one card
renders the odd frames, the other the even ones, and the first card presents both. meat³ installs the layer, writes
its settings, finds the games that have loaded it and shows their statistics.

Read [What works today](#what-works-today) before you expect more frames per second: today there is no speed-up, and
games are not yet supported. New here? Start with [Getting started](#getting-started).

## Getting started

**What it is.** Wendy's Double Baconator (WDB) is a Vulkan layer that meat³ installs next to your drivers. When a game
starts with it switched on, the layer creates a second, private Vulkan device on another graphics card and, in `afr`
mode, has the two cards draw alternate frames: card A shows every frame, card B draws every second one and hands it over.
meat³ installs the layer, writes its settings, finds the games that have loaded it and shows their statistics.

**What hardware it is for.** Two identical AMD graphics cards (for example two RX 9070 XT) on the open-source RADV
driver, in one machine. There is no speed-up to be had yet and no game is supported yet: today the layer has run on test programs, with one card
acting as both devices (an AMD or an NVIDIA card). With one card you can still try the settings, the tab and the numbers (*Test with one card*).
[What works today](#what-works-today) and `wdb/docs/STATUS.md` say what has run where.

**Switch it on.**

1. Install meat³ with the layer: `./packaging/install.sh` does it by itself when it finds two discrete AMD cards, or run
   `./packaging/install.sh --baconator`. Check it with `meat3-baconator doctor`.
2. Accept the notice on the *Experimental* tab. The *Wendy's Double Baconator* tab stays a placeholder until you have.
3. On the *Wendy's Double Baconator* tab, put the game's program name into *games* (under Proton the Windows name, for
   example `Darktide.exe`; *Pick from Steam...* guesses it) and, for a first try, leave `mode` at `afr` and `exec` at
   `owner`, or choose `exec=both` if you want the exactly-right-but-no-faster setting. The same from a terminal:
   `meat3-baconator set games=Darktide.exe`. With one card also tick *Test with one card* (`same_device=true`).
4. Put the launch line into the game's Steam launch options (Properties, General), in front of `%command%`. The tab shows
   it, and `meat3-baconator launch` prints it:

   ```
   WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%
   ```

   The line never changes, so you set it once. Settings are read when a game starts: change them, then start the game again.
5. For a drawn readout in the game set `hud` to `compact` or `full` (`meat3-baconator set hud=compact`). The default,
   `log`, draws nothing.

**See that it is working.** A few seconds after the game starts, *Running now* on the tab (and `meat3-baconator status`,
and the terminal view's fifth screen) shows a row for it. Read the *AFR* and *Why* columns first: `on` means frames are
alternating, and `off` comes with the reason (for example `record_only`: card B can only record this game's work, so
nothing alternates). Frame rates on A and B should be about equal with the default pattern, and *Failed* should stay at zero.
With `hud` at `compact` or `full` the game shows an overlay whose last rows are the AFR lines and a **frame-owner strip**,
one cell per recent frame: cyan for a frame card A drew, green for one card B drew, yellow for a frame B should have
drawn that A had to take. [Reading the status](#reading-the-status) explains each figure.

**Switch it off.** For one start, put `WDB_DISABLE=1` in the launch options, or remove `WDB_ENABLE=1`. For good, delete
the line from the launch options. If you ticked *In every listed game*, run `meat3-baconator session off` (or untick it).
`./packaging/install.sh --uninstall` removes the layer and the rest of meat³. With `WDB_ENABLE` unset the layer does nothing.

**When something goes wrong.** First `meat3-baconator doctor`. If the problem is still there and you were given the layer's
test kit (the `wdb-<version>-x86_64.tar.gz` from `wdb/scripts/build-sniper.sh`), unpack it, run `./run_stage2.sh` (one
card) or `./run_stage3.sh` (two cards) and play with the launch line it prints, then run the same script with
`--finish <rundir>` (the directory it printed, under `~/wdb-logs/`). That collects the game's layer log and the kernel log
and prints the one `.tar.gz` to send back. Without the kit, send the newest directory under `~/wdb-logs/` and what you did.

## What it needs

- **Two identical AMD GPUs**, for example two RX 9070 XT, on the open-source **RADV** driver (Mesa). Different models
  do not pair: the daemon reports "GPU B is a different model from GPU A" and the layer stays off.
- A Vulkan loader that reads system-wide implicit layers (every current distro does).
- The Experimental notice accepted: the tab stays a placeholder until you accept it on the Experimental tab, and the
  daemon refuses every change until then. See [usage.md](usage.md#experimental).
- To **build** the layer: docker or podman (best), or a C++20 compiler and cmake. See [Installing](#installing).

**One card is enough to try it.** The *Test with one card* setting (`same_device=true`) makes A and B two devices on the same
GPU. That exercises the layer's code paths and the statistics; it gives no speed-up. It works for one NVIDIA card as well:
`meat3-baconator set gpu_a=<address> same_device=true` pairs an RTX 5080 with itself ("Pairing ok: Test with one card"). The
integrated GPU cannot be B: a different model is refused.

## The switch

One master switch turns the whole thing on and off: **Wendy's Double Baconator: On / Off**. It is **Off after
install** and after an update; nothing turns it on but you.

![The switch, Off](screenshots/baconator-switch-off-dark.png)
![The switch, On](screenshots/baconator-switch-on-dark.png)

Where it is:

- the large button at the top of the Wendy's Double Baconator page (under the **Experimental** tab), with one line under
  it: `On: 2 games running with it`, `Off`, or `Off for <game> until it is restarted`;
- the tray menu: **Wendy's Double Baconator: On / Off**, and under it **Wendy's Double Baconator…**, which opens that page;
- the TUI's Baconator view (`5`): the first row shows it, `b` flips it;
- a terminal: `meat3-baconator on`, `meat3-baconator off`, `meat3-baconator toggle` (`meat3-baconator status` shows it on its second line, `Switch     Off`; the first line is the title).

What it does:

| | Running games | Games started from now on |
|---|---|---|
| **Off** | drop to one GPU within about a second (the layer reads `WDB_LIVE=off`) | start with the layer as a pass-through (`WDB_MODE=off`) |
| **On** | a game that was dropped stays on one GPU until it is restarted (unless its row says otherwise) | use the configured mode and their profile |

Off is always allowed; On needs the Experimental notice accepted, like every other change. **Turning it back On does not bring a dropped game back:** a game that Off dropped to one GPU has to be restarted to use both again (its row says so); only games started after the On use the layer.
Measured on an RTX 5080 (one card as both devices): from the switch to the settings file to the running game dropping to one GPU took about 0.2 s. A per-game profile keeps
its own "enabled", which counts only while the switch is On. The running-games table says, per game, **with it** or
**without it** and why: off by the switch, off by its profile, started while the switch was Off (restart it), dropped
when the switch went Off (restart it), or the layer turned itself off (with its reason).

**No Steam launch options needed.** The first time you switch it On with a games list, meat³ writes the session file
(as `meat3-baconator session on` does) and also gives the variables to the running session where systemd allows it
(`systemctl --user set-environment`, `dbus-update-activation-environment`). What was already running keeps its old
environment, so meat³ says plainly what still needs a restart: usually **Steam** (quit it fully and start it again);
a terminal opened before needs a log out and back in. The message goes away once the session has the variables. The
switch never loads the layer into programs outside the games list: without a games list it writes no session file.

`baconator.enabled` in `/etc/meat3/config.json` is the switch. The administrator's install-time switch that used to
have that name is now `baconator.scan_always` (look for running games even when the layer is not installed
system-wide); meat3d moves an older install's value there once, at its first start, and leaves the switch Off.

### Hold GPU clocks

Under alternate frames each card waits part of every frame period, and amdgpu's power management then lowers its core
clock. Measured on an RX 9070 XT: 3050 MHz fell to 2540 MHz (17 per cent) at 69 per cent busy, which costs about the
same in time per frame and would hold two equal cards near 1.6 times at light load. The layer cannot change a card's
power policy; the root daemon can. **Hold GPU clocks while active**, under the switch on the page (off by default):
while it is set and the switch is On, meat3d puts each card of the pair at the amdgpu performance level `high`.
It costs **more heat and fan noise while the switch is On**, even between games, and more power at idle.

![Hold GPU clocks](screenshots/baconator-hold-clocks-dark.png)

- a terminal: `meat3-baconator hold-clocks on` / `off` (the same as `meat3-baconator set hold_clocks=yes`);
  `meat3-baconator status` and the TUI show a `Clocks` line and, per card of the pair, the performance level, whether
  meat³ holds it, and the live core clock (`pp_dpm_sclk`) and busy per cent (`gpu_busy_percent`), so the effect is visible;
- `baconator.hold_clocks` in `/etc/meat3/config.json`, saved with the other settings.

What it does, exactly:

- **Which cards:** the two of the pair (the page's Pairing line; one card with *Test with one card*), and only when the
  pair is usable. Never another GPU, never a card that is not AMD on the `amdgpu` driver, never an integrated GPU. The
  control file is `/sys/bus/pci/devices/<pci>/power_dpm_force_performance_level` for the pair's addresses, which the
  daemon found itself; no client names a file.
- **What it writes:** `high` (the kernel: "the clocks will be forced to the highest levels"). The power and thermal
  limits still apply. Not a `profile_*` level: those are for profiling, switch off clock and power gating, and
  `profile_peak` fixes a profiling clock rather than the card's boost. Not a power profile (`pp_power_profile_mode`
  COMPUTE or VR): those only bias how fast the firmware ramps, promise nothing at 69 per cent busy, need the `manual`
  level on some kernels, and since kernel 6.13 are a mix of every client's hints that cannot be put back exactly.
- **What it remembers:** the level each card had, in `/run/meat3/clock_hold.json`, written before the first change
  (tmpfs: the driver resets the level at boot, so a record from an earlier boot is never applied). A level that cannot
  be read for the moment (a card in reset or asleep) keeps its record and is tried again. One meat3d at a time owns
  the hold. While a card is held, the Overclock tab's GFX clock pin is refused (a level change would clear it).
- **When it puts it back:** the switch goes Off, the option is cleared, the pair changes, or meat3d stops; after a crash
  or a kill, when meat3d next starts. It puts back exactly what was there (`low` stays `low`, not `auto`).
- **When it leaves a card alone:** someone changed the level while meat³ held it (CoreCtrl, the Overclock tab's
  Performance level): meat³ logs it, does not take it back while the switch stays On, and does not restore over it. It
  never takes a card whose level is `manual` (hand-set clock masks a level change would wipe), one already at `high`,
  or one with meat³'s GFX clock pin set. With the control file absent or not writable it says so in the card's row.

## Updating an installed meat³ to the switch (the owner's machine)

For a machine that already runs an older meat³ from `~/meat3` (its config and MangoHud setup stay as they are). The
branch to bundle is the joined work branch, `wendys-double-baconator`; the layer comes from a kit tarball
(`wdb/scripts/package.sh` makes `wdb-<version>-x86_64.tar.gz`, and its `.sha256`) or from a build tree's library.
`install.sh` asks for your sudo password itself.

On the machine that has the branch, make a **thin bundle** (only what the installed copy lacks: about 18 MB against 37 MB for
the full branch) and copy it, and the kit, over. `<installed commit>` is what the installed copy reports: on the CachyOS machine,
`cat /opt/meat3/VERSION` (it is an ancestor of the branch; if the bundle later refuses with "prerequisite", make a full bundle by
leaving out `<installed commit>..`):

```sh
git -C <the meat3 checkout with the branch> bundle create /tmp/meat3-join.bundle <installed commit>..wendys-double-baconator
scp /tmp/meat3-join.bundle <the kit's .tar.gz> <user>@<the CachyOS machine>:~/
```

On the CachyOS machine, in bash (run `bash` first if your shell is fish):

```sh
cd ~/meat3
git status --short                       # must print nothing; else: git stash
git fetch ~/meat3-join.bundle wendys-double-baconator:baconator-switch
git checkout baconator-switch
git log --oneline -1                     # the commit you bundled
# the kit's checksum, so a damaged or wrong file is refused (value from the .sha256 made with the kit):
echo '<sha256 of the kit>  wdb-<version>-x86_64.tar.gz' > ~/wdb-<version>-x86_64.tar.gz.sha256
(cd ~ && sha256sum -c wdb-<version>-x86_64.tar.gz.sha256)       # OK
# the layer from a kit tarball ...
MEAT3_BCN_KIT=~/wdb-<version>-x86_64.tar.gz ./packaging/install.sh --no-kmod --baconator
# ... or from a build tree (build it first: cmake -S wdb -B wdb/build -G Ninja && cmake --build wdb/build)
MEAT3_BCN_SO="$(find ~/meat3/wdb/build -name libVkLayer_wdb_afr.so | head -n 1)" ./packaging/install.sh --no-kmod --baconator
# a kit's per-user copy of the layer would load as well: remove it
rm -f ~/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json
meat3-baconator status                   # second line: "Switch     Off"
meat3-baconator doctor                   # every line ok
cat /tmp/meat3/wdb.conf                  # WDB_MODE=off and WDB_LIVE=off: the switch is Off
```

The install must end with `== Wendy's Double Baconator: installed (kit build)`. A kit or library that you name and that is
refused (a typo, a bad checksum, no library inside) **stops the install before anything is changed**, with a message and a
non-zero status: the installer does not fall back to a container or native build when you asked for a particular file.

Then, when you want it. **One card:** the RTX 5080 plays both devices, so say that (`gpu_a=<address> same_device=true`); do **not**
give the integrated GPU as `gpu_b`: the daemon refuses a different model ("GPU B is a different model from GPU A"), and NVIDIA's
driver does not list the integrated GPU to the layer anyway. Find the address with `meat3-baconator status`.

```sh
meat3-baconator set gpu_a=<the card's PCI address, e.g. 0000:01:00.0> same_device=true     # "Pairing ok: Test with one card"
meat3-baconator add-game "<the game's Steam name>"
meat3-baconator on                       # says what still needs a restart (usually Steam)
meat3-baconator off                      # running games drop to one GPU; new games start without it
meat3-baconator session off              # removes the session file (see "Starting a game with it"); takes effect at the next login
```

**Later updates** are not `./packaging/update.sh` and not the update button of the GUI or TUI: both run `git pull --ff-only`, and a
branch fetched from a bundle file has no upstream to pull from. They now say so, change nothing and exit with an error. To update,
fetch a new bundle into the same branch and run the install line again with the new kit:

```sh
git -C <the meat3 checkout with the branch> bundle create /tmp/meat3-join.bundle <installed commit>..wendys-double-baconator
cd ~/meat3 && git fetch ~/meat3-join.bundle wendys-double-baconator:baconator-switch    # add --force when the branch was rebuilt
git checkout baconator-switch
MEAT3_BCN_KIT=~/wdb-<new version>-x86_64.tar.gz ./packaging/install.sh --no-kmod --baconator
```

**To go back,** the branch is `master` (this repository has no `main`). Master's installer knows nothing about the layer, so it
leaves the layer in place; take it out by hand, in this order:

```sh
meat3-baconator off
meat3-baconator session off              # removes ~/.config/environment.d/90-meat3-baconator.conf
# and remove the launch-options line from any game you added it to
sudo rm -f /etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json     # the manifest first
sudo rm -rf /usr/local/lib/meat3/wdb && sudo rmdir /usr/local/lib/meat3
cd ~/meat3 && git checkout master && ./packaging/install.sh --no-kmod
```

(`~/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json` and `~/.local/lib/wdb` belong to a test kit; the kit's own
`uninstall.sh` removes them.)

## Installing

`./packaging/install.sh` installs the layer by itself when it finds two or more discrete AMD GPUs (an integrated one does not count), or when it is already
installed (so that updates keep it). To force it or skip it:

```sh
./packaging/install.sh --baconator       # build and install the layer now
./packaging/install.sh --no-baconator    # leave the layer out (an installed one stays as it is)
```

The installer tries three ways to get the library, best first:

1. **Container build.** With docker or podman it builds the layer inside the Steam Runtime *sniper* SDK image and
   checks the result against the layer's ABI rules. The first build downloads the image (about 1 GB). This is the build
   that releases ship, and the only one that is certain to load inside Steam's runtime (glibc 2.31).
2. **The release kit.** Without docker or podman, on a checkout that sits exactly on a release tag, it downloads that
   release's prebuilt kit from GitHub and checks its SHA-256 sum.
0. **A layer you hand in.** `MEAT3_BCN_KIT=<kit .tar.gz>` (its `.sha256` next to it is checked when present) or
   `MEAT3_BCN_SO=<a built libVkLayer_wdb_afr.so>` installs exactly that, before any other way. If the file you give is
   refused (missing, wrong checksum, no library inside, not an ELF file) the installer **stops** with a message and a non-zero
   status, before it changes anything: it does not go on to a container or native build. Check for
   `installed (kit build)` (or `(given build)`) in its output.
3. **Native build.** Otherwise it builds with cmake and your compiler, after a warning. A native library is linked
   against your glibc: it works for native Vulkan programs and for Proton started outside Steam's container, but it
   may not load in a Steam game.

The layer is installed here, and is inert until a process sets `WDB_ENABLE=1`:

| | Library | Manifest |
|---|---|---|
| `install.sh` | `/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so` | `/etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json` |
| Arch package | `/usr/lib/meat3/wdb/libVkLayer_wdb_afr.so` | `/usr/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json` |

If no way works, the rest of meat³ is installed as usual and the installer says so. `meat3-baconator doctor` checks the
installation afterwards. `./packaging/install.sh --uninstall` removes the layer with everything else.

## The settings

The Wendy's Double Baconator page (under the **Experimental** tab, next to its Hardware page; and `meat3-baconator set key=value`) change the `baconator` section of
`/etc/meat3/config.json`. The daemon validates every change and writes `/tmp/meat3/wdb.conf`, which the layer reads
when a game starts. A change therefore takes effect **at the next game start**; nothing in Steam needs editing.

| Setting | Default | Meaning |
|---|---|---|
| `mode` | `afr` | `afr`, `mirror` (both cards run everything, nothing alternates) or `recon` (record what the game does, no second card) |
| `gpu_a`, `gpu_b` | automatic | PCI addresses of the two cards (in the tab, under **Advanced**). Automatic: A is the only discrete card (even when the CPU's integrated GPU is the boot display); with several discrete cards the one with connected display connectors (the most, if both have some), else the boot display one, else the lowest address (the last two: `meat3-baconator doctor` warns: set A then). B is the next card of the same model |
| `pattern` | `ab` | Which card owns each frame, repeated: `ab`, `aab`, `abb`, up to 32 letters |
| `exec` | `owner` | `owner`: each frame is rendered by its owner only (AFR). `both`: both cards render everything and only the presented image alternates |
| `hud` | `log` | `off`, `log` (statistics lines only, which meat³ reads), `compact` or `full` (drawn into the game) |
| `hud_pos` | `top-right` | Corner for the drawn HUD |
| `games` | empty | Process names the layer is allowed to act in (for example `Darktide.exe`) |
| `same_device` | off | Test with one card |
| `vsync` | `app` | **Vsync** in the tab: `app` (*Game decides*: the game's own setting is used), `off` (no frame-rate cap; the picture may tear) or `on` (capped at the display's refresh rate). Written to `wdb.conf` as `WDB_VSYNC` only when it is not `app`. Acts in the `mirror` and `afr` modes; see [Vsync](#vsync) |
| `history` | `sync` | **History images** in the tab, next to Vsync: `sync` (*Copied between the cards*: what a game carries from frame to frame is copied to the card that draws the next frame) or `own` (*Each card keeps its own*: an image both cards redraw every frame is copied once, then not any more; faster, the picture may shimmer, ghost or double on movement) or `own_pairs` (*Each card keeps its own, pairs too*: the same, and also for the usual temporal anti-aliasing history, two images drawn in turn: each card keeps both and copies the one it drew into the other on its own card; fastest, the picture is two interleaved accumulations: double edges or shimmer on moving objects, flicker on fine detail). Written to `wdb.conf` as `WDB_AFR_HISTORY` only when it is not `sync`. Acts in the `afr` mode with each frame drawn by one card; see [History images](#history-images) |
| `log_level` | `info` | `error`, `warn`, `info` or `debug` |
| `hold_clocks` | off | Hold GPU clocks while active: meat3d keeps the pair at the amdgpu performance level `high` while the switch is On (not written to `wdb.conf`; see [Hold GPU clocks](#hold-gpu-clocks)) |
| `extra` | empty | Further layer tuning settings as `WDB_NAME=value`, from a fixed list (see [configuration.md](configuration.md#wendys-double-baconator)); never the log's place or size, never a test switch |

**Advanced** (a group that is collapsed in the tab until you open it; the tab says "(changed)" on its button when one of them is not at its default). The defaults are right for most games; a setting at its default is not written into the layer's file, so the layer decides:

| Setting | Default | Meaning |
|---|---|---|
| `depth` | `auto` | Frames the game's present may run ahead of the real present (the deferred present). `auto` is the layer's own choice: 2 with `exec=owner`, 0 with `exec=both`. `0` waits for every frame from card B before returning, as the first versions did; `1`, `2` and `3` are the allowed depths |
| `pace` | `auto` | `auto` holds a finished frame back for up to one frame interval to even out the frame times; `off` shows every frame when it is ready (the statistics are still collected) |
| `latency` | `off` | `low` or `ultra` start a frame a little later so it is younger when shown. It trades frame-rate headroom for frame age and, by default, does nothing for any game (see `latency_site`) |
| `latency_site` | `auto` | Where the delay is applied. `auto` is the game's frame-end wait when the layer finds one with confidence, else nowhere; `present` acts when the game's present returns and is only right for a game that starts each frame on the thread that presents; `token` acts at the game's wait on its frame-end timeline semaphore, whichever thread waits; `none` switches it off |
| `pace_policy` | `release` | What the pacer evens out. `release` (as before): the times frames are released. `image`: the times their images are complete, for drivers that run one card's queues one after the other (NVIDIA): card A's frame is held to half the interval after card B's image. Use it with `depth` 3; at depth 2 it can cost 25-45 % of the frame rate on such a driver |
| `present_queue` | `auto` | Which queue of card A makes the real present: `app` (the game's queue), `own` (a queue the layer makes for itself) or `auto` |
| `depsync` | `auto` | `auto` (the default since ruling 54) makes the layer measure which images a frame reads from an earlier frame (temporal anti-aliasing and upscaler history, exposure) and copy them between the cards when the next frame belongs to the other card (with `exec` `owner` only; with `exec` `both`, in mirror mode or without a second card it does nothing). The copy happens in the game's present call: on the RX 9070 XT + integrated GPU pair about 1.5 ms per 2560x1440 image and 3.2 ms per 3840x2160 image, plus 1.3 to 2.9 ms per change of card (wdb/docs/AFR.md 17.8). Since ruling 56 an image the layer can prove is cleared before any read in every frame is not copied; one that rests between frames in a layout a shader could read from still is (the game-like test workload at 2560x1440 loses 54 to 68 per cent of its frame rate with its render targets resting so, 3 to 57 per cent when only what a later frame reads is copied; wdb/docs/AFR.md 17.9). `off`: each card renders only its own frames and nothing is copied: faster, but a game that reads such an image shows wrong pixels on every other frame; set it only for a game with a complete dependency profile or none of that history. A game's dependency profile is used with or without it |
| `audit` | `0` | `n` (1 and up) makes every n-th frame run on both cards and compares the results, to find the data a game carries from frame to frame; the findings are in the layer's log. `0` is off. It is slow: for working out a dependency profile, not for playing |
| `report` | `0` | `1` is the measuring run: the layer only watches which data a frame leaves for the next one (it changes nothing the game sees) and writes the dependency report; `2` also lists every resource. For finding out whether a game can use alternate frames at all; costs some CPU time |

The layer's transport (`WDB_AFR_TRANSPORT`: `auto`, `dmabuf`, `hostptr`, `memcpy`) and the recording of the other card's
copies (`WDB_AFR_XFER`: `on`, `off`) are reachable through `extra` only: `meat3-baconator set
extra=WDB_AFR_TRANSPORT=memcpy`. So is the on-screen frame timing (`WDB_AFR_SCREEN`: `0`, `1`; measurement only, an
`AFR_SCREEN` line in the layer's log). `WDB_AFR_PROFILE` names a file, which is why the profile is not a free setting: meat3 takes the profile's *text* per
game (below), writes it to a file of its own next to `wdb.conf` and puts that path into the game's block; a path typed
into `extra` is never accepted.

**Card A and card B** (`gpu_a`, `gpu_b`) are in the Advanced group of the tab too, since most machines never need to
change them. Leaving them on *Automatic* is right unless the pairing line above says otherwise. Two identical cards have
one name: the card list marks which one is **card A** and which **card B** (the same in `meat3-baconator status`), and the
PCI address next to each tells them apart. With two discrete cards *Automatic* takes the card that drives the monitor
(connected display connectors in sysfs; the one with more if both have some), then the boot display card, then the lowest
address. The layer, the daemon, this tab, the command line and the test kit all use that one order, and the layer's log
line (`MIRROR_GPU_SELECT how=...`) says which rule decided. The desktop compositor renders on the boot display card:
make the slot with the monitor the primary video adapter in the BIOS, or the game's frames cross to the other card once
more.

> **Layer versions.** `latency_site=token`, `pace_policy`, `depsync`, `audit` and the dependency profile are written into
> `wdb.conf` as soon as you set them, but the layer reads them only when it is a build that has them (the layer work of
> 2026-11-18). An older layer reports an unknown knob once in its log and ignores it. `depsync` is written only when it is
> not `auto` (the layer's own default since ruling 54): with a layer older than that default, a game without the line runs
> with `off`. For a game that runs in a user
> namespace that does not map root (a container that cannot read root's file), the layer takes only the knobs on its own
> allowlist; the four new names are on it from the same layer build on.

The full list with the exact limits is in [configuration.md](configuration.md#wendys-double-baconator).

### Vsync

The **Vsync** setting (`meat3-baconator set vsync=off`, or per game: `meat3-baconator profile set <game> vsync=on`)
overrides the game's own vsync for games running with the layer. *Game decides* (`app`, the default) leaves it to the
game, as before. *Off* removes the frame-rate cap: the layer creates the game's swapchain with the Vulkan present mode
IMMEDIATE, or MAILBOX when the display does not offer IMMEDIATE (MAILBOX does not tear but still shows at most one new
frame per refresh); the picture may tear. *On* caps the frame rate at the display's refresh rate (present mode FIFO).
The layer applies it in the `mirror` and `afr` modes only (not in `recon` mode, and not while the master switch is Off),
from the next swapchain the game creates: in practice from the next game start. Every swapchain the game creates later
gets it too, so it also holds when a game recreates its swapchain (a resize, or a vsync change in the game's menu). The
layer's log has one `MIRROR_VSYNC` line per swapchain saying what the game asked for and what was used. In a test on the
RX 9070 XT, small Direct3D 11 and 12 programs that asked for vsync ran at 726 to 10000 frames per second with *Off*,
and programs that asked for none ran at 166 to 168 frames per second, the 165 Hz display's rate, with *On*
(wdb/docs/AFR.md section 20).

### History images

Under alternate frames a game's history (temporal anti-aliasing, exposure, motion blur) is drawn by one card and read by the
next frame, which the other card draws. *Copied between the cards* (`sync`, the default) copies it at every change of card: the
picture is exact. *Each card keeps its own* (`own`, `meat3-baconator set history=own`, or per game) copies an image that both cards
redraw every frame once, then leaves it alone: each card reads the history it drew itself two frames earlier, as two-card drivers
of the past did. It saves the copy and may shimmer, ghost or show a double image on movement, depending on the game; judge it by
eye. Images a game draws only now and then are still copied. The layer's log has one `AFR_DEP_OWN` line per image kept this way
and `own_images=` / `own_bytes=` on its `AFR_DEP_SYNC_TOTAL` line (wdb/docs/AFR.md 17.15).

*Each card keeps its own, pairs too* (`own_pairs`, `meat3-baconator set history=own_pairs`, or per game) does the same, and also
takes the most common shape of temporal anti-aliasing, which `own` leaves alone: two images drawn in turn, each frame reading the
one the frame before drew. Under alternate frames each card draws only one of the two and needs the other card's, so `sync`
copies it at every frame and the cards wait for each other (on two RX 9070 XT: under half the speed of one card). With
`own_pairs` the layer copies it across once, then after each of its frames a card copies the image it just drew into the other
one on the same card: nothing crosses the cards any more (on that pair: 1.78x the speed of one card). The picture is two
interleaved accumulations, each with a history two frames old: look for double edges or shimmer on moving objects and flicker
on fine detail, more than with `own`; upscalers (FSR, DLSS, XeSS) expect the exact history and may show more. Try it per game and
look, also for wrong shadows or lighting (two unrelated images drawn in turn can be taken for a pair). The layer's log has one
`AFR_DEP_OWNPAIR ... state=pair` line per pair and `AFR_DEP_OWNPAIR_TOTAL own_pairs=<n>
own_pair_copies=<n>` at the end (wdb/docs/AFR.md 17.19).

### Per-game profiles

A game can keep its own settings: on or off, the mode (`off`, `mirror`, `afr`, or `recon`), the pattern, who renders
and the advanced settings (all of them except the two cards), vsync, history images, and its **dependency profile**. Everything a profile does not set comes from the settings above, so they stay the default
for every other game.

- **In the tab:** the **Games** list shows your installed Steam games and every game with a profile. Select one and
  press **Profile…** (or double-click it): pick the program the layer should match (the `.exe` names found in the
  game's folder are offered; under Proton it is the Windows `.exe`, and you can type one), switch the Baconator on or
  off for this game, and give any setting its own value or leave it at *Global setting*. **Remove profile** puts the
  game back on the global settings. A game outside Steam: type its program name into the field next to the buttons.
- **On the command line:**

  ```
  meat3-baconator profile list
  meat3-baconator profile set "Darktide" mode=mirror pattern=aab      # a Steam name or app id, or a program name
  meat3-baconator profile set 1361210 pace=off latency=global         # `global` goes back to the global setting
  meat3-baconator profile set vkcube processes=vkcube enabled=no
  meat3-baconator profile set 1361210 depsync=auto dep_profile=@rules.txt   # a dependency profile from a file
  meat3-baconator profile set 1361210 pace_policy=image depth=3 audit=0
  meat3-baconator profile rm 1361210
  ```

#### A game's dependency profile

Some games carry an image from one frame to the next (an accumulation or history buffer). With the frames split between
two cards, the second card would then read stale data. A **dependency profile** names those images so the layer copies
them to the other card when the frame owner changes (`depsync=auto`). It is a small text of rules, the layer's own
format (wdb/docs/stage2b/P6-depsync-audit.md section 4):

```
version 1                                   # required, first
image name=history policy=transfer          # selectors: name=, sig=, ord=, format=, extent=, mips=, layers=, samples=, usage_has=, recon=
image name="my rt" policy=discard           # policy: transfer | replicate | tolerate | discard;  when=written|always
default policy=tolerate                     # at most one
```

In the profile dialog it is the **Dependency profile** box, on the command line `dep_profile=@rules.txt` (a file) or
`dep_profile=none` to remove it. meat³ checks it when you save: at most 262144 bytes and 4096 lines (a learned profile of a real engine is 20 KB or more), printable characters
only, and the grammar above; a mistake is refused with its line number (`dep_profile line 2: an image rule needs
policy=`). The text is kept in the profile; the daemon writes it to a file `wdb-dep-<hash>.txt` next to `wdb.conf` and the
game's block names it with `WDB_AFR_PROFILE=<path>`. To find which images a game needs, run it once with `audit` set (a
profile of its own) and read the audit's suggestions in the layer's log.

A profile takes effect at the game's next start, like every other setting. The **Running now** table (and
`meat3-baconator status`, and the TUI) has a **Profile** column naming the profile that matched each game, or
`global`. The layer's log for the game says which block applied (`config: process block [process Darktide.exe] ...
applies`) and marks each setting it took from there with `(process)`. Profiles need a layer built from the same meat³
version: an older layer would apply every game's profile to all games.

## Starting a game with it

Add this to the game's Steam launch options (Properties, General), or put it before the command of any other launcher:

```
WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%
```

`meat3-baconator launch` and the tab show the same line. It never changes when you change a setting, so you set it once.
List the game's process name under *games* so that the layer does nothing in the launcher and helper programs that
Steam starts around it. (Under Proton the process is the Windows name, for example `Darktide.exe`.)

**In every listed game.** Instead of editing launch options you can tick *In every listed game* on the tab, or run
`meat3-baconator session on`. That writes `WDB_ENABLE=1` and `WDB_CONFIG` to
`~/.config/environment.d/90-meat3-baconator.conf`, which your session reads at login, so log out and in once. It is
refused while the *games* list is empty, because the layer would otherwise load into every Vulkan program you start,
and emptying the list (on the tab or with `meat3-baconator set games=`) removes the file for the same reason.
`session off` removes the file, and works with the daemon stopped too.

Wine and Proton games run in Steam's container. The settings file lives in `/tmp/meat3` because the container is
expected to see the host's `/tmp`, and the layer is installed system-wide for the same reason. Neither has been
checked on every Steam setup; if a game ignores your settings, run `meat3-baconator doctor` first and see
[Troubleshooting](#troubleshooting).

## Trying a real game on one card

For a first look at the layer in a real game on a one-card machine (an RTX 5080, say). It shows the numbers and whether the
layer loads and stays out of the way; it does not make the game faster.

**A Direct3D 11 game** (DXVK) is the one that can run with AFR on. Force it to **Proton 9.0 or Proton 10.0** in Steam (the game,
Properties, Compatibility, *Force the use of a specific Steam Play compatibility tool*); newer DXVK asks for buffer device
addresses, and then the second device can only record. Then:

```sh
meat3-baconator set gpu_a=<the card's PCI address> same_device=true
meat3-baconator add-game "<the game's Steam name>"      # puts its process into games
meat3-baconator on                                      # then quit Steam fully and start it again, as it says
```

Start the game. A few seconds in, `meat3-baconator status` (or the tab) shows a row for it. **What to look for:** AFR `on` (or `off`
with a reason), *Failed* handovers at 0, device B `healthy`, and no new `Xid` in `journalctl -k`. `off` with the reason
`record_only` means the game uses buffer device addresses and card B only records: the game runs as without the layer, apart
from a small CPU cost. On one card AFR cannot be faster; a frame rate near the game's normal one is the expected result. Turn it
off with `meat3-baconator off` (the running game drops to one GPU at once) and remove the launch line when you are done.

**A Direct3D 12 game** (vkd3d-proton) always uses device addresses, so on one card the second device records only. Run it
**measure only**: it logs which images and buffers the game carries from one frame into the next (the data two cards would have to
exchange), without routing anything. The launch line, for Steam's launch options, is given in
`wdb/docs/stage2b/background/vkd3d-on-wdb.md` section 10.7 (branch `w5-dx12`, "For the owner: a real Direct3D 12 game, measure
only"); its shape is:

```
WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_AFR_REPORT=1 WDB_PROCESS=<the game's .exe name> WDB_LOG_DIR=<a directory made for this game> VKD3D_DEBUG=warn %command%
```

Play two minutes, quit through the game's menu (so the layer writes its totals), remove the line, and send the `layer-*.log` files
from that directory. Take the exact steps and the way to read the result from that section.

## Reading the status

The tab, `meat3-baconator status` (add `--json` for scripts) and the fifth view of `meat3-tui` show the same things.

- **Layer.** Whether the library and manifest are installed, and which version.
- **GPUs and pairing.** Every GPU found, and the pair the layer will use with one sentence of explanation, such as
  "Two RX 9070 XT found" or "Only one GPU: alternate-frame rendering needs a second, identical card".
- **Running now.** One row per game that has the layer loaded: mode, whether AFR is on (or why it is off), frames per
  second on card A and on card B, the handover time (median and 99th percentile), failed handovers, and whether card B
  is healthy, degraded or lost, the **frame age** (first submit to present, median and 99th percentile of the last
  second) and the **unevenness** of the frame intervals. A row appears a few seconds after the game starts. The rest
  of the Stage 2b figures are in the tab as a tooltip on the program name, and in `status` and the terminal view as
  two grey lines under the row (see below).

**The Stage 2b figures** come from lines the layer writes next to its statistics, so each appears only when that
feature runs; one the layer has not written is shown as a dash, never as zero.

| Figure | Meaning | Layer line |
|---|---|---|
| Transport | How a frame from card B reaches card A: `dmabuf` (direct), `hostptr` (through host memory, no extra copy) or `memcpy` (the first, slowest way). As a sensor: 3, 2, 1 | `AFR_STATS` |
| Depth, frames queued | The deferred present's depth in use, and the mean number of frames waiting in its queue since the last line | `AFR_STATS` |
| MB per frame, MB per second | Megabytes of image handed from card B to card A, per handed-over frame and per second (1 MB is 10^6 bytes) | `AFR_STATS` |
| Pacer hold | How long the pacer held a ready frame back, 99th percentile over the last second | `AFR_PACE` |
| Unevenness | How much the frame intervals alternate, as a share of the mean interval: 0 is perfectly even, 100 means neighbouring intervals differ by as much as the mean | `AFR_PACE` |
| Frame age p50 / p99 | Time from the first submit of a frame to its present as the layer sees it, over the last second. This is **not** input latency: input sampling, the compositor and scan-out are in no figure | `AFR_LAT` |
| Frame age split | Mean milliseconds of that age spent rendering, waiting behind earlier frames, in the host part of the copy from card B, held by the pacer, and elsewhere | `AFR_LAT` |
| Work on both cards | Share of the game's command buffers that had to run on both cards instead of only the frame's owner, and the main reason with its share of the cases | `AFR_STATS`, `AFR_RESULTS` |
| Pacer policy, on-screen unevenness | The pacer's policy in use (`release` or `image`) and how much the intervals between *completed images* alternate, as a share of the mean (the cadence on the screen rather than at the release; 0 is even) | `AFR_PACE_INIT`, `AFR_PACE` (`img_*`) |
| Gate site, frames delayed | Where the frame-start gate acts (nowhere, the game's present, or its frame-end wait: as a sensor 0, 1, 2) and the share of its decisions that delayed a frame | `AFR_GATE` |
| Synchronised per frame | Megabytes and milliseconds the dependency synchronisation moved between the cards per synchronisation (0 when nothing is named) | `AFR_DEP_SYNC_TOTAL` |
| GPU A | Which card became device A (index in the game's device list, name, address, and the rule that chose it) | `MIRROR_GPU_SELECT` |
| HUD NVML | Whether the layer's NVIDIA sensor source works in this game (`ok`, or `unavailable:<reason>`); shown in the details | `HUD_SOURCE` |
| Persistent data per frame | Recon: the median megabytes a frame writes that the next frame reads (the data a second card would have to receive), from the measuring run | `AFR_DEP_TOTAL` |

The sensors are `baconator.transport`, `depth`, `queued`, `pace_hold`, `pace_uneven`, `lat_age_p50`, `lat_age_p99`,
`lat_render`, `lat_queue`, `lat_xfer`, `lat_hold`, `lat_other`, `handover_mb_frame`, `handover_mb_s`, `both_pct`,
`both_top_pct` (its tooltip names the reason) and `dep_mb_frame`; from wave 3 `sync_mb_frame`, `sync_ms_frame`, `gate_site`
(0 nowhere, 1 present, 2 token), `gate_delayed` (%), `img_uneven` (%) and `gpu_a` (the index; the tooltip names the card).
The pacer policy and the NVML state are in the running-games details only. The Grafana dashboard has a panel for each
(`tools/make_grafana_dashboard.py` makes it). The
Overview card keeps its nine headline rows.

The same numbers are ordinary sensors named `baconator.*` under *Wendy's Double Baconator*, so they can go on the
Overview, on the OSD and into the web UI and Prometheus. They describe the game that started most recently.

The numbers come from the layer's log file, which meat³ reads while the game runs. The statistics lines are written at
`info` level, so keep `log_level` at `info` (the default) or `debug`. Programs the *games* list leaves out are still
told apart at lower levels. `hud` set to `off` only drops the HUD's own
lines (the layer's pacing and GPU load readings); the AFR rows still work.

## What works today

Short version: the layer works on real cards (an RX 9070 XT and, on the layer side only, an RTX 5080), on test programs,
with two devices on one GPU. It does not yet speed up anything, and it is not yet for games. `wdb/docs/STATUS.md` has the
table of what has run on what. The layer's own notes ([wdb/docs/AFR.md](../wdb/docs/AFR.md),
[wdb/docs/STATUS.md](../wdb/docs/STATUS.md)) are the reference.

**What has been shown, and where.** On 2026-11-17 alternate-frame rendering ran on a real RX 9070 XT, with two devices
on the one card (the *Test with one card* setting; the second card had not arrived). Frames alternated between the two
devices as the pattern said; every frame rendered on the second device reached the screen (180 to 360 such frames per
smoke run and 300 in vkcube, all handed over, none failed); and in the runs that checked it, every such frame was
bit-identical to the first device's own rendering of the same frame (300 of 300). The figures are in the run summaries
(`summary.txt` of the Stage 2 kit) and are quoted in [wdb/docs/DESIGN.md](../wdb/docs/DESIGN.md) under "2026-11-17,
real-hardware results" and in the "What a good run looks like" section of [wdb/docs/AFR_RUNBOOK.md](../wdb/docs/AFR_RUNBOOK.md).
The mirror mode that AFR builds on ran on the same card the same day, including inside Steam's container. The meat3
side (this tab, the CLI, the installer) has been tested against a mock daemon and fake `/proc` trees on another
machine; it has not yet been run against the real daemon on that card. On 2026-11-18 the layer's newer parts (the
present that does not wait for card B, the direct card-to-card transfer, command buffers that mix uploads and drawing,
the pacer, frame-age accounting) ran in the same one-card way on an NVIDIA RTX 5080, through the test kit. On 2026-11-18 the
meat³ side ran on that card too: with `same_device=true` the daemon pairs the RTX 5080 with itself, and the chain from the
switch through `/tmp/meat3/wdb.conf` to a running test program was measured, with meat3d's own code: Off reached the running
program in about 0.2 s (4000 of 4000 frames still presented, none failed), and a program started while the switch was Off ran
as a pass-through. Two cards of any make have not run through meat³.

**What does not exist yet.**

- **No speed-up.** Two devices on one card cannot render faster than the card does. Whether two cards will, is not
  known: nothing has run on two cards.
- **Games are not supported yet.** A game that uses buffer device addresses (Darktide and other vkd3d-proton titles) runs
  with the second device only recording on one card, so the layer reports AFR as off for it with the reason
  `record_only`. Nothing has been run with AFR on in a game.
- **Temporal effects cost frame rate.** Games that keep state on the GPU from one frame to the next (temporal
  anti-aliasing and upscalers, exposure history, cached shadow maps, GPU simulation) would show artefacts under
  `exec=owner`, because the device that did not render the last frame is one frame behind. The default `depsync=auto`
  copies those images to the other card in the game's present call, which keeps the picture right and costs time: on
  the mismatched test pair 1.5 ms per 2560x1440 image per frame, and it also copies some images no later frame needs
  (wdb/docs/AFR.md 17.8). `depsync=off` is faster and shows wrong pixels for such a game.
- **The handover at a real game's resolution is barely measured.** The deferred present (`depth`, 2 by default with
  `exec=owner`) lets the game go on while card B's frame is copied. The copy itself has been timed on one card only, at
  2560 by 1440 in test programs; on the RTX 5080 the two direct paths cost 0.7 to 2.5 ms a frame in a stand-alone bench, and inside the layer the slowest
  path takes about 2.4 ms at the test kit's settings (its earlier hundreds of milliseconds were a debug check, since fixed). Nothing is known about two cards over PCIe.

**What is being built.** Stage 2b ([wdb/docs/stage2b/](../wdb/docs/stage2b/)) has most of its parts in the layer: the
deferred present, the direct card-to-card transfer, command buffers that mix uploads and drawing, query results from the
card that did the work, the measuring run, frame pacing and frame-age accounting. They have run on one card and in
software only. Still to come: the synchronisation of dependencies between frames, and the frame-start delay for D3D12
games. No dates are promised.

**What to expect from the tab today.**

- **It is experimental.** Expect crashes, black frames and lost frames, and try it with a program you can afford to
  restart. Nothing in meat3 is at risk: with `WDB_ENABLE` unset the layer does nothing.
- **`exec=both`** is exact for every program and is the setting to try first on new hardware, but both devices do all
  the work, so it gives **no speed-up**.
- **`exec=owner`** is real AFR: only the frame's owner does its drawing. Simple programs without temporal effects are exact.
- **A command buffer that both uploads and draws** is treated as render work, so the other card misses its uploads.
- **If card B misbehaves** the layer switches AFR off, the first card carries on alone, and the row shows "degraded" or
  "lost". AFR does not come back on for that game until it is restarted.
- **Mixed pairs** (different models, or an integrated GPU as the second device) are not supported: the daemon refuses them. **NVIDIA** works on one card only (`same_device=true`); two NVIDIA cards have not been tried.

## Troubleshooting

- **`meat3-baconator doctor`** checks, in order: the daemon answers, the manifest is in a loader search path, the library exists and is an
  ELF file for this machine, the GPUs and their pairing, and `/tmp/meat3/wdb.conf`. Fix the first line that fails.
- **No row under *Running now*.** The game must be started with the launch options, and `games` must name its process
  (or be empty). Rows come from the layer's log file, so `log_level` must be `info` or `debug`.
- **"Layer not installed".** Run `./packaging/install.sh --baconator`, or install the Arch package from the meat³
  repository (it carries the layer).
- **The game does not start, or shows nothing.** Set `WDB_DISABLE=1` in the launch options to take the layer out
  without touching meat³, or remove `WDB_ENABLE=1`.
- **The layer loads outside Steam but not inside.** That is the signature of a native build. Install docker or podman
  and run `./packaging/install.sh --baconator` again.
- **The game sees one Vulkan device.** Under the layer an application lists ONE physical device (card A), so a per-game
  device index or filter written for two cards picks nothing or the wrong one: clear `VKD3D_VULKAN_DEVICE`,
  `DXVK_FILTER_DEVICE_NAME`, `MESA_VK_DEVICE_SELECT`, `DRI_PRIME` and the game's own graphics-adapter setting, and choose
  the card with the Baconator's own setting (`gpu_a`, Card A in the tab) instead.
- **Daemon audit lines.** Every accepted change is written to the daemon's journal (`journalctl -u meat3d`).
