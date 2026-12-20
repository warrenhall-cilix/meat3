# Frame generation on the second card: tested games

The game runs on one card; AMD FSR 4 makes one frame in between on the other card, from the game's own motion data. Games that are not
"works" below start normally, without generated frames. Test PC: 2x RX 9070 XT, KDE Wayland, 2560x1440 at 165 Hz.

| Game | State | Settings in the game | Measured (2026-12-19) | Not tested |
|---|---|---|---|---|
| Subnautica 2 | works | DLSS | about 72 real + 72 generated (menu); 0 of 2,821 frames without motion data | newest motion data fix in long play |
| The Witcher 3 Remastered | works | Anti-aliasing FSR or XeSS, AMD FSR Frame Generation **off** | 1440p: 82 + 82 with FSR on auto, 56 + 56 with FSR at native resolution; 0 of 2,700 and 0 of 1,903 frames without motion data | fights, riding, long sessions, ray tracing; a start by Steam itself since the fix of 19:20 |
| The Witcher 3 with DLSS | does not work | - | the 3D world is black: under Wine the game leaves out a step that DLSS needs | |
| The Witcher 3 with its own frame generation on | poor | - | about 1 in 5 frames without motion data | |
| Outer Wilds | off | - | has no motion data to give; generating from the picture alone ran (82 + 82, title screen) but is not offered | |
| ARC Raiders, Darktide, Path of Exile 2 | blocked | - | online games with cheat protection: hooking in could get the player banned | |

Every other game: not tested.

## Known faults

- The Witcher 3, 2026-12-19 19:06 (a start from Steam, no generated frames in that start): the game's card had a page fault at address 0
  and was reset; that game session ended. The last lines in the log before it are the upscaler being set up again several times
  (1280x720, then 1706x960), which is what a change of the upscaling quality does. Likely cause, not proven: changing the upscaling
  quality while playing. Not reproduced. The other Witcher 3 starts that day had no fault. Until it is fixed: set the quality, then restart the game.

## Adding a game

1. On a copy of its Proton folder, with the real game folder read-only, start it with `MEAT3_FG_UNTESTED=1`.
2. Go into the 3D world, not only the menus. It works when the world is visible, `no_mv=0` in `fghelper.log`, and the log names the
   trained model (`generator in use ... AMD trained model`).
3. Start it once more with the variables Steam sets (`STEAM_COMPAT_TOOL_PATHS`, `LD_PRELOAD`): a start without them hid a fault once.
4. Add it to `TESTED` in `meat3/core/mvkit.py` and to the table above.
