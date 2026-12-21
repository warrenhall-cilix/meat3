# Installing meat³

## Requirements

- **Linux and Python:** Linux with systemd, Python 3.10 or newer.
- **Desktop app:** PySide6. On Python 3.10/3.11 use PySide6 6.9 (see
  [development.md](development.md#pyside6-on-python-310311)).
- **Daemon:** python-evdev and psutil. Add nvidia-ml-py if you have an NVIDIA card.
- **Optional:** lm_sensors, i2c-tools, smartmontools and MangoHud.
- **For Wendy's Double Baconator (only with two AMD GPUs):** docker or podman to build the Vulkan layer. Without
  either, the installer downloads the prebuilt layer of a tagged release or builds it with cmake and a C++20 compiler
  (see [below](#wendys-double-baconator-vulkan-layer)).

The installer installs these with pacman, apt or dnf.

## Install

Run the installer as your normal user from the checkout. It uses `sudo` where it needs to.

```sh
git clone https://github.com/warrenhall-cilix/meat3.git
cd meat3
./packaging/install.sh
```

It does the following:
- **Program files:** copies meat³ to `/opt/meat3` and creates the commands in `/usr/local/bin`:
  `meat3`, `meat3d`, `meat3-tui`, `meat3-web`, `meat3-cotune`, `meat3-gputune`,
  `meat3-skutable`, `meat3-bin` and `meat3-baconator`.
- **Daemon:** installs and starts `meat3d.service`.
- **Group:** creates the `meat3` group and adds you to it. Log out and back in once for this to
  take effect.
- **Config:** writes `/etc/meat3/config.json`, unless it already exists.
- **Sensor modules:** loads the sensor kernel modules that exist on your kernel at boot, via
  `/etc/modules-load.d/meat3.conf`: `i2c-dev`, `msr`, `amd_uncore`, `ryzen_smu`, `it87`,
  `nct6775`, `nct6683` and `drivetemp`.
- **RDNA4 module:** if an RDNA4 GPU is present, builds the `meat3_smu` module with DKMS
  (see [rdna4.md](rdna4.md)).
- **Web token:** creates a login token for the web UI. The web UI itself stays off unless you ask
  for it.
- **Vulkan layer:** with two or more discrete AMD GPUs (or when it is already installed), builds and installs the
  Wendy's Double Baconator layer.

### Arch package and the meat³ repository

Releases are tagged `vX.Y.Z` and built into an Arch package by GitHub Actions, which also keeps a
pacman repository. To install and update through pacman instead of git, add to `/etc/pacman.conf`:

```ini
[meat3]
SigLevel = Optional TrustAll
Server = https://warrenhall-cilix.github.io/meat3/arch
```

then `sudo pacman -Sy meat3`. The package puts the program in `/usr/lib/meat3`, the commands in
`/usr/bin`, the units in `/usr/lib/systemd/system` and the config in `/etc/meat3/config.json` (kept
on upgrade). It creates the `meat3` group; add yourself to it, log out and in, then
`systemctl enable --now meat3d`. Updates arrive with `pacman -Syu`; the in-app update button is for
git installs and stays hidden for the package.

The package is not signed yet, hence `SigLevel = Optional TrustAll`; a signing key is on the list.

### Installer options

| Option | Effect |
|---|---|
| `--web` | Also enable the read-only web UI on port 8733 ([web.md](web.md)) |
| `--headless` | No desktop app or MangoHud; for servers. Remembered by later installs and updates |
| `--desktop` | Undo `--headless` |
| `--kmod` | Build `meat3_smu` even without an RDNA4 GPU present |
| `--no-kmod` | Don't build or rebuild `meat3_smu` |
| `--baconator` | Build and install the Wendy's Double Baconator Vulkan layer, even without two AMD GPUs, and rebuild it |
| `--no-baconator` | Don't install or update the layer. An installed layer is left as it is |
| `--framegen` | Install frame generation on the second GPU (the Framenator tab), even without two graphics cards |
| `--no-framegen` | Don't install or update frame generation. An installed set is left as it is |
| `--framegen-motion` | Also download the motion data files (d4r 0.1.5, 176 MB, about 480 MB on disk) |
| `--no-deps` | Don't install distro packages |
| `--uninstall` | Remove meat³. Keeps `/etc/meat3/config.json` |

**Servers and Proxmox hosts:** run `./packaging/install.sh --headless --web`. Running it as root
is fine. On Debian and Proxmox, run `apt install git` first.

### Wendy's Double Baconator Vulkan layer

The layer (`libVkLayer_wdb_afr.so`) is installed system-wide, in `/usr/local/lib/meat3/wdb`, with its manifest in
`/etc/vulkan/implicit_layer.d`. It does nothing until a game starts with `WDB_ENABLE=1`. The installer picks the first
of these that works:

1. **Container build** with docker or podman, in the Steam Runtime *sniper* SDK image (about 1 GB, downloaded once).
   Games started by Steam run in a runtime with an old glibc (2.31), and a library built against your newer glibc does
   not load there. The sniper image is the same environment, so this is the build to use for Steam games, and it is
   the one the releases ship. With docker you need to be in the `docker` group or the installer asks for `sudo`;
   rootless podman works as it is.
2. **The release's prebuilt kit**, when the checkout is exactly at a release tag (`vX.Y.Z`) and there is no docker or
   podman. It is downloaded from the GitHub release and its SHA-256 sum is checked.
3. **Native build** with cmake and a C++20 compiler, which the installer installs through your package manager unless
   you pass `--no-deps`. It prints a warning: this library is linked against your glibc and may not load inside
   Steam's container, though native Vulkan programs work.

If none of them works the rest of meat³ is installed normally and the installer says that the layer is missing. Updates
rebuild the layer only when the `wdb/` directory changed. Uninstalling removes the library and the manifest. Everything
else about the feature is in [baconator.md](baconator.md).

The Arch package carries the layer, built in the sniper container, at `/usr/lib/meat3/wdb` with the manifest in
`/usr/share/vulkan/implicit_layer.d`.

## Optional extras

These add data. meat³ works without them and shows the affected rows as unavailable.

| Package | Adds |
|---|---|
| `ryzen_smu-dkms-git` (AUR) | Ryzen FCLK/UCLK/MCLK, SVI3 voltages, per-core power and voltage, PPT/TDC/EDC, Curve Optimizer and PBO controls |
| `it87-dkms-git` (AUR) | Fans and voltages on Gigabyte and other boards with ITE Super I/O chips |
| Patched open NVIDIA kernel module | NVVDD/MSVDD voltages and limits, XBAR/SYS clock offsets, Vrel offsets. Everything else on NVIDIA uses stock NVML |
| `amdgpu.ppfeaturemask=0xfff7ffff` kernel parameter | AMD GPU Overdrive controls (clock, memory and voltage offsets, fan curve) |

## Updating

**Package install:** `sudo pacman -Syu`. Everything below is for git installs.

Use any of these:
- **Desktop app:** Help → Check for updates. A button in the status bar also appears when
  updates are available; it names the release (`v0.2.1 available`) when the new commits include
  a tagged release, and counts commits otherwise. The daemon checks GitHub every six hours and the
  app every minute while open.
- **TUI:** press `u` in `meat3-tui`.
- **Terminal:** run `sudo /opt/meat3/update.sh`.

Updates install the newest release (`vX.Y.Z`), not every change on GitHub. Every pull request merged into
`master` makes one (docs/development.md, "Releases").

meat³ keeps its own copy of the source in `/var/lib/meat3/src` and updates from that, so you can delete the folder
you installed from. It follows the repository and branch you installed from. If that folder has no GitHub (https)
upstream, for example a branch from a bundle file, updates use the folder itself and it has to stay.

The update does the following:
1. Fetches the newest release from GitHub.
2. Reinstalls and restarts `meat3d`.
3. Rebuilds `meat3_smu` only if its source changed.
4. Re-checks distro packages only if the installer changed.

Reopen the desktop app afterwards to load the new version.

The buttons in the desktop app and TUI only work for the user who installed meat³, because
the daemon runs the installer as root. To work on meat³ itself, use your own checkout and
`packaging/update.sh` or `packaging/install.sh` in it.

### Frame generation (the Framenator tab)

On a desktop with two or more graphics cards the installer also puts frame generation in `/usr/local/lib/meat3-fg`;
updates keep it. It is one prebuilt kit of meat³'s own programs (built by `packaging/build-fgkit.sh`, about 5 MB,
checked against the SHA-256 sum in `packaging/framegen.sh`) and AMD's two signed FSR 4 DLLs, downloaded from AMD's
FidelityFX SDK on GitHub and checked the same way. Nothing is downloaded again while it is unchanged. Without the kit the
installer builds the Linux programs itself; AMD's generator then stays unavailable. A failure never stops the install.

What you add yourself, in the tab:
- **NVIDIA's `nvngx_dlss.dll` and `_nvngx.dll`.** meat³ never ships or downloads NVIDIA files. `nvngx_dlss.dll` is in
  any DLSS game's folder (310.7.0 is the tested version); `_nvngx.dll` is in NVIDIA's Windows driver package
  (open the `.exe` with an archive program, folder `Display.Driver`).
- **The motion data files** (button "Download motion data", or `--framegen-motion`): d4r's release from its own GitHub
  page, GPL-3.0. Games that need motion vectors do not get generated frames without them.
- **AMD's FSR 4 model** comes with Proton Experimental (free, Steam Library → Tools); the tab has a button for it.

Variables for testing: `MEAT3_FG_PROGRAMS=<kit file>` installs a given kit (its `.sha256` beside it is checked),
`MEAT3_FG_MOTION_ZIP=<d4r zip>` uses a downloaded d4r zip. `packaging/fg-preflight.sh` sets the whole thing up in one
folder without root.

## Uninstalling

```sh
./packaging/install.sh --uninstall
```

This removes:
- the services;
- `/opt/meat3` and meat³'s own copy of the source, `/var/lib/meat3/src`;
- the commands;
- the desktop entry;
- the Wendy's Double Baconator layer and its manifest;
- frame generation (`/usr/local/lib/meat3-fg`) and the motion data files in your `~/.local/share/meat3`;
- the `meat3_smu` DKMS module.

It keeps:
- `/etc/meat3/` (config and web token);
- `/var/lib/meat3/` if it holds tuning results;
- `/etc/modules-load.d/meat3.conf`;
- `/etc/modprobe.d/meat3-it87.conf`.

Delete those by hand if you want them gone.

## Troubleshooting

- **The desktop app says the daemon isn't running:** run `systemctl status meat3d` and
  `journalctl -u meat3d -b`.
- **Overclock controls are greyed out or refuse to apply:**
  - Check that `id` lists `meat3`. If not, log out and back in.
  - Check the control's tooltip, which says what's missing. Examples: `ryzen_smu` not loaded, or no
    `ppfeaturemask`.
- **To see what the daemon detects without starting the service:** run `sudo meat3d --once`. It
  polls once and prints every sensor.
