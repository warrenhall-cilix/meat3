# SN2 run kits (frame generation and upscaler tests)

Prepared offline for the rig. Nothing here has run yet; every guess is marked `# VERIFY` in the scripts.
Paths below are on the rig unless it says Mac. All scripts keep to `~/wdb-test/twocard/sn2` and `~/wdb-test/twocard/kits`;
none touches the owner's game directory or Steam. Run logs go to `~/wdb-test/twocard/sn2/play-logs/kit-<name>-<time>/`.

## Order

| # | Where | Kit | The one line |
|---|---|---|---|
| 0 | Mac | deploy | `bash wdb/tools/sn2-kits/deploy.sh` |
| 1 | rig | inventory (read only) | `bash ~/wdb-test/twocard/kits/inventory.sh` |
| 2a | rig | frame gen, baseline | `bash ~/wdb-test/twocard/kits/play-fg.sh native` |
| 2b | rig | frame gen, blend | `bash ~/wdb-test/twocard/kits/play-fg.sh blend` |
| 2c | rig | frame gen, motion estimation | `bash ~/wdb-test/twocard/kits/play-fg.sh me` |
| 3a | rig | NeuralHub install | `bash ~/wdb-test/twocard/kits/neuralhub/install-neuralhub.sh /path/to/NeuralHub_v0.9.0_setup.exe` |
| 3b | rig | NeuralHub run | `bash ~/wdb-test/twocard/kits/neuralhub/play-neuralhub.sh` |
| 3c | rig | NeuralHub undo | `bash ~/wdb-test/twocard/kits/neuralhub/uninstall-neuralhub.sh` |
| 4 | | d4r | steps only: `d4r/README.md` |

Run 0 first (from the Mac). Run 1 before the others: it shows what the game already ships. Run 2a before 2b and 2c so
there is a baseline. Do 3 only after 2, and only with the DLLs in place (below). Do not start the game from Steam while a kit runs.

## 0. deploy.sh (Mac)

Copies `sn2-kits/` to `~/wdb-test/twocard/kits/`, `tools/twviewer/` to `kits/tools/twviewer/` and the one header it needs
(`src/layer/pair/pair_tw_proto.h`) to `kits/src/`, then builds twviewer into `~/wdb-test/twocard/twviewer-fg/`.
The old `~/wdb-test/twocard/twviewer/` is never touched. `kits/dlss-dlls/` is never overwritten or deleted.
Needs `rsync`, `g++`, `glslc`, SDL2 and Vulkan headers on the rig (VERIFY).

## 1. inventory.sh

Read only. Finds the install (appmanifest 1962700) and our prefix, lists `amd_fidelityfx*`, `ffx_*`, `nvngx*`, `sl.*`,
`libxess*`, the FSR/DLSS/XeSS/Streamline/NIS `.uplugin` files, and the matching lines of `Engine.ini` and
`GameUserSettings.ini`. Output: `kit-inventory-*/inventory.txt`. `GAME_DIR=/path` overrides the install search.

## 2. play-fg.sh native|blend|me

The game renders on card B; twviewer-fg runs on card A (`--pci 0000:07:00.0 --display 0 --fg MODE`).
`native` starts no viewer and no layer: the game shows on card B's output path through PRIME (the baseline).
`blend` and `me` use the shipped Proton, `layers-tw` (`VK_LAYER_WDB_afr_tw`, `WDB_TW_LAYER=1`, as `play-tw.sh`) and `WDB_TW_EXPORT=1`.

Card addresses follow `play-tw.sh`: game on 03:00.0 ("card B"), viewer on 07:00.0 ("card A") (VERIFY with `lspci -D | grep VGA`): override with `CARD_A=... CARD_B=... bash play-fg.sh me`.
Other env: `DURATION=300` (stop after 300 s; default is until the game window closes), `NO_MOUSE=1`.

**Selecting card B.** `SELECT=` picks the method; the default is `dri`:

| SELECT | Sets | Status |
|---|---|---|
| `dri` (default) | `DRI_PRIME=pci-0000_03_00_0`, `MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1`, `VKD3D_FILTER_DEVICE_NAME="RX 9070"` (what `play-tw.sh` uses) | the only one with a proven record: `tw-smoke.sh` (day-1212/13) pinned vkcube with it |
| `vkd3d` | `VKD3D_VULKAN_DEVICE=<index of card B in vulkaninfo>`, `VKD3D_DEBUG=info` | untested on the game |
| `mesa` | `MESA_VK_DEVICE_SELECT=<vendor:device>` | untested; identical cards share one id, so it cannot tell them apart |
| `all` | all three | for a last resort |

Which one works on this game is not yet known. The script settles it each run: about 60 s in, and again at exit, it reads
the DRM fdinfo of the game's processes (`drm-pdev`, `drm-engine-gfx`) and writes `gpucheck.txt`, then prints
`GPU CHECK OK` only if card B is busy and card A is not (VERIFY: needs a kernel and amdgpu that expose `drm-pdev`).
It also records `vk-gpus.txt` (vulkaninfo index, ids and PCI address) and, with `SELECT=vkd3d`, vkd3d's own device log.
If `dri` fails the check, rerun with `SELECT=vkd3d`, then `mesa`.

Captured per run: `viewer.log` (twviewer stdout, one line per second), MangoHud csv, `game.err`, Proton log, `gpucheck.txt`.
At exit it prints three lines (also in `summary.txt`): source fps, displayed fps, ME ms. For `native` the source and
displayed figures are MangoHud's mean fps and ME is `n/a`. The first five viewer seconds are skipped as warm-up.

## 3. neuralhub/

**Before 3a:** the tester puts the NVIDIA DLLs they have (`nvngx_dlss*.dll`) in `~/wdb-test/twocard/kits/dlss-dlls/`. The scripts never download anything.
Have `NeuralHub_v0.9.0_setup.exe` somewhere on the rig.

- `install-neuralhub.sh SETUP.exe`: stops if the DLLs are missing (nothing changed); copies our tree's `Binaries/Win64` to
  `kits/neuralhub/state/win64-backup-<time>` (symlinks stay symlinks, so the owner's files are not copied); runs the installer
  in SN2's prefix with `proton run` (a window opens, finish it by hand); then copies the DLLs next to the game exe, replacing
  links in our tree, never writing through them to the owner's game (VERIFY that is how the tree is built).
- `play-neuralhub.sh`: one run on one card (`CARD=` default card B), `PROTON_LOG=1`, `WINEDEBUG=+loaddll`; writes
  `loaddll-filtered.txt` with the `nvngx|ffx|neural` lines. If NeuralHub needs DLL overrides, set `WINEDLLOVERRIDES_EXTRA="nvngx=n,b"` (VERIFY).
- `uninstall-neuralhub.sh`: `rsync -a --delete` from the last backup back into our tree's Win64. NeuralHub's own files in the
  prefix stay (they are outside the game folder); the list is in `kit-neuralhub-install-*/prefix-new-files.txt`.

## 4. d4r

`d4r/README.md`: the steps for github.com/countervolts/d4r. Steps only, no script.

## Conventions shared by the scripts (lib.sh)

Frozen Proton and our own prefix only; pins checked before the start (`proton_version`, `d3d12core_sha256` from `sn2/pins.txt`);
`running.dat` and `beforelobby.dat` found under the prefix, backed up into the run folder, then removed; `Engine.ini` replaced by the
four-line set of day 1212 and restored on exit; on exit our game's process group and our prefix's `wineserver -k` (never by name,
so the owner's Steam game is safe); refuses to start if a `reaper SteamLaunch AppId=1962700` is running.
