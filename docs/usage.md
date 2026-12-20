# Using meat³

All front ends show the same data from the daemon. Each one can run on its own or alongside the
others.

## Desktop app (`meat3`)

```sh
meat3                      # normal start
meat3 --hidden             # start in the system tray
meat3 --theme system       # dark, light, liquid or system
```

When a system tray is available, closing the window (or Ctrl+W) hides it to the tray. To exit,
choose Quit from the File menu or the tray menu.

**Profiles:** on the Overclock tab, *Save as…* stores the current values under a name, and
*Apply profile* sets them again.

### Sensors

Every sensor in a tree, grouped by device, with current, minimum, maximum and average values. The
daemon keeps the statistics since it started. *Reset min/max/avg* on the toolbar clears them, and
*Favourites only* filters the tree.

Hover over a row to see where the value comes from (sysfs file, NVML call, register) and how to
read it. Right-click a row to:
- mark it as a favourite;
- add it to the OSD;
- add it to the Graphs tab.

### Graphs

A grid of live charts for the sensors you choose.

**Adding sensors:** tick them in the tree on the left, or pick a preset. The presets are Overview,
CPU cores, CPU clocks, CPU stalls, GPU and Network.

**Each chart:** shows the current value and the min/avg/max over the chosen window (1–30 minutes).
Percentages use a fixed 0–100 axis; everything else scales to fit.

**Hovering:** shows a crosshair on every chart at the same moment.

**Combining:** drag one chart onto another with the same unit, for example GPU, hotspot and memory
temperatures together. Right-click a chart to split, move or remove it.

**History:** the last 30 minutes are kept in memory, so a sensor you add shows recent history
straight away. The layout is saved between sessions.

### Cores

One row per CPU core:
- effective and active clock;
- requested voltage;
- temperature, power and usage;
- C0/CC6 residency;
- SMU maximum frequency and CPPC rank.

The highest value this session sits next to clock, voltage, temperature and power. The fastest and
hottest cores are shown in bold.

Below the core rows is the **Apps** table: L3 cache use and pipeline counters for the busiest
programs and the running game. See [sensors.md](sensors.md#l3-cache-per-program).

Per-core voltage is the voltage the SMU requests for that core, not a measurement at the socket. It
is useful for comparing cores and for seeing Curve Optimizer changes.

### Overclock

The controls for every detected device, with their allowed ranges. See
[overclocking.md](overclocking.md).

Profiles are saved in `~/.config/meat3/profiles/<name>.json` as `{control id: value}`.

### OSD

Choose which sensors the on-screen display shows, set the hotkey and generate the MangoHud config.
See [osd.md](osd.md).

### Wendy's Double Baconator

![Wendy's Double Baconator, under the Experimental tab](screenshots/baconator-dark.png)

Experimental alternate-frame rendering on two identical AMD GPUs. The tab stays a placeholder until you accept the
notice on the Experimental tab. Then, from top to bottom:

- **Status:** whether the Vulkan layer is installed (with the command to install it if not), the GPUs found and
  whether they pair.
- **Settings:** mode, the two GPUs, frame pattern, execution policy, HUD, the list of games, the one-card test mode and
  the log level. A change the daemon rejects shows its message and the field goes back.
- **Games, Pick from Steam:** next to the games list, *Pick from Steam…* lists the games installed in your Steam
  libraries (including extra library folders and the Flatpak install; tools such as Proton are left out). Each game
  shows the program name guessed from its install folder (the largest executable; a drop-down when there are
  several). Select one or more, filter by name or app id, and *Add* puts the names into the list and saves them. Names
  the daemon would refuse are greyed with the reason. The guess comes from the files, so check it against the Running
  table after the first start; if no Steam library is found, type the names as before.
- **Start a game with it:** the Steam launch options, to copy, and *In every listed game*, which writes a session file
  (log out and in once, as for the OSD's MangoHud option).
- **Running now:** one row per game that has the layer loaded, with frame rates on both cards, handover times and
  the state of the second card.

Settings take effect at the next game start. What it needs, what works and what does not are in
[baconator.md](baconator.md). `meat3-baconator status`, `launch`, `set key=value`, `games`, `add-game <name or app id>`,
`session on|off` and `doctor` do the same from a terminal.

The large **Wendy's Double Baconator: On / Off** button at the top of the page (Experimental > Wendy's Double
Baconator) is the master switch (Off after install): Off drops running games to one GPU within about a second and
starts new ones without it. The tray menu has the same entry plus one that opens the page, the TUI's view `5` flips it with `b`, and `meat3-baconator on | off | toggle` does it from a terminal
([baconator.md, The switch](baconator.md#the-switch)).

### Experimental

![Experimental tab](screenshots/experimental-dark.png)

Hidden behind a notice you accept once per machine (the daemon remembers it in its config). It holds
the things that go below the driver and below AMD's firmware limits:

- **SMU firmware pin** for RX 9070 / 9070 XT: the status of the running and installed firmware, and
  Pin / Restore buttons that run `meat3-smufw` as root with the log shown. Reboot afterwards.
- **Regulator (VRM) writes**: the `allow_writes` switch, the MPS offset step size, restore-on-stop and
  the unverified MPS gain writes.
- **Limits**: the maximum TBP and TDC scale (up to the 1.5× hard cap) and the maximum regulator
  voltage offset.
- **Safety guards**: every guard with its threshold and on/off switch, and a reset to the built-in list.

Changes are written to `/etc/meat3/config.json` and the daemon re-reads them straight away. The
controls themselves stay where they are (Overclock tab); this page only decides what they are allowed
to do. See [rdna4.md](rdna4.md).

### System

HWiNFO-style hardware information with a tree and a details pane: summary, CPU, memory modules, PCI tree, disks and
their health, GPUs, displays, USB, network, audio and the kernel and firmware. Read-only; serial numbers, UUIDs and MAC
addresses are hidden until you switch them on. Details, what needs root and a no-install way to try it:
[System tab](system.md).

### Themes

Choose one under View → Theme:

| Theme | |
|---|---|
| Dark | Default |
| Light | |
| Liquid Ass | Translucent "glass" panels over a painted backdrop |
| System (follow KDE) | Uses your Plasma widget style, colour scheme and accent. Changes in System Settings apply straight away. Outside KDE this is the plain Qt palette |

The desktop app's own settings are in `~/.config/meat3/meat3-gui.conf`: theme, favourites and
overlay style.

## Terminal UI (`meat3-tui`)

```sh
meat3-tui                  # works over SSH; needs only Python's curses
meat3-tui --interval 2     # refresh every 2 s
```

| Key | Action |
|---|---|
| `1` | Overview: your pinned sensors, then per-device panels with bars |
| `2` | Sensors: everything, with min/max/avg. `/` filters |
| `3` | Cores: per-core table and L3 by program |
| `4` | Overclock: select a control and press Enter. Risky values ask you to type `yes` |
| `5` | Wendy's Double Baconator: the switch, layer, GPU pairing, launch options and running games; `b` turns the switch On / Off (change settings in the desktop app or with `meat3-baconator`) |
| `Tab` | Next view |
| `o` | Toggle the OSD |
| `h` | Change the OSD hotkey |
| `r` | Reset min/max/avg |
| `u` | Check for and install updates |
| `q` | Quit |

### Pinning sensors to the Overview

**Adding a sensor:**
1. On the Sensors view (`2`), move to a sensor with ↑↓. `/` searches.
2. Press `a` to pin it to the Overview as a value (current, min, max, avg), or `g` to pin it as a
   graph.

**Changing a pin:**
- From the Sensors view: `a` on a pinned sensor unpins it, and `g` switches it between value and
  graph.
- In the Sensor list, pinned sensors are marked `•` (value) or `▁▃▅` (graph).

**On the Overview:**

| Key | Action |
|---|---|
| ↑↓ | Select a pin |
| `g` | Switch the selected pin between value and graph |
| `x` | Unpin |
| `[` `]` | Move up or down |
| `a` | Jump to the Sensors view to add more |

**About the graphs:**
- They cover the last few minutes, as many samples as fit across the terminal (up to 5 minutes at
  the default refresh).
- Percentages use a fixed 0–100 scale; anything else scales to fit.
- History is kept from when the TUI started, for every sensor, so a newly pinned graph is already
  filled in.

Pins are saved in `~/.config/meat3/tui.json`, separately for each user.

## Web UI (`meat3-web`)

A read-only view in the browser. It's off by default. See [web.md](web.md).
