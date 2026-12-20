#!/bin/bash
# Steam launch option: a game with frame generation on the second card. Subnautica 2 as described next; any other Proton game from its
# own folder with the built-in generator; meat3-fg decides about those by itself (meat3/core/steamcmd.py).
#   /home/<you>/wdb-test/meat3-guitest/steam-fg.sh %command%
# Uses Steam's own Proton, prefix and saves, but runs the exe from the test tree, which holds the d4r files the motion vectors come
# from. Nothing is written to the game's own folder. If anything does not fit, the unchanged Steam command runs: the normal game.
# The Steam Linux Runtime container is left out, as in every run this was tested with.
T=${FG_TRIAL:-$HOME/wdb-test/meat3-guitest}; N=$HOME/wdb-test/twocard/sn2; W64=$N/tree/Subnautica2/Binaries/Win64; EXE=Subnautica2-Win64-Shipping.exe
LOG=$HOME/wdb-test/steam-fg.log
say() { echo "$(date '+%F %T') $*" >>"$LOG"; }
plain() { say "normal game: $1"; command -v notify-send >/dev/null && notify-send "Frame generation is off" "$1. Starting the normal game." 2>/dev/null; exec "${ORIG[@]}"; }
ORIG=("$@"); [[ $# -gt 0 ]] || { echo "usage: steam-fg.sh %command%"; exit 2; }
say "start: $*"

# Steam's command: <its wrappers> -- .../_v2-entry-point --verb=... -- .../proton waitforexitandrun <game exe> [options]
pre=() proton="" verb="" game="" rest=() cut=0
for ((i = 0; i < $#; i++)); do a=${ORIG[i]}
  if [[ $a == */_v2-entry-point ]]; then cut=1; fi
  if [[ $a == */proton ]]; then proton=$a; verb=${ORIG[i+1]:-}; game=${ORIG[i+2]:-}; rest=("${ORIG[@]:i+3}"); break; fi
  [[ $cut == 1 ]] || pre+=("$a")
done
[[ -x $proton && -n $verb && $game == *.exe ]] || plain "this game does not start through Proton"

# Steam's own extras and other frame generators' layers stay out of the game; MangoHud on unless the user decided otherwise
EXTRA="VK_IMPLICIT_LAYER_PATH=$N/layers-mh"$'\n'"MANGOHUD=1"
[[ -n ${MANGOHUD_CONFIG:-}${MANGOHUD_CONFIGFILE:-} ]] || EXTRA+=$'\n'"MANGOHUD_CONFIG=fps,frametime,gpu_stats,gpu_temp"
export MEAT3_FG_EXTRA_ENV=$EXTRA
if [[ $game != */Subnautica2*.exe ]]; then      # any other game: meat3-fg does it all, or starts the unchanged command
  [[ -x $T/meat3-fg ]] || plain "the frame generation files are missing"
  exec "$T/meat3-fg" -- "${ORIG[@]}" >>"$LOG" 2>&1
fi
[[ -n ${STEAM_COMPAT_DATA_PATH:-} && -d $STEAM_COMPAT_DATA_PATH ]] || plain "Steam gave no prefix"
[[ -x $T/meat3-fg && -f $W64/$EXE ]] || plain "the frame generation files are missing"
pgrep -x GameThread >/dev/null && plain "a game is already running"
orig_exe=$(dirname "$game")/Subnautica2/Binaries/Win64/$EXE; [[ -f $orig_exe ]] || orig_exe=$(dirname "$game")/$EXE
cmp -s "$W64/$EXE" "$orig_exe" || plain "the game was updated: the frame generation copy has to be refreshed"

# a copy of the saves before every start
sg=$STEAM_COMPAT_DATA_PATH/pfx/drive_c/users/steamuser/AppData/Local/Subnautica2/Saved/SaveGames; B=$HOME/wdb-test/save-backups
if [[ -d $sg ]]; then mkdir -p "$B" && tar -C "$(dirname "$sg")" -czf "$B/SaveGames-$(date +%m%d-%H%M%S).tgz" SaveGames || plain "the saves could not be backed up"; fi

export PROTONFIXES_DISABLE=1
export MESA_SHADER_CACHE_DIR=$N/cache/mesa VKD3D_SHADER_CACHE_PATH=$N/cache/vkd3d DXVK_STATE_CACHE_PATH=$N/cache/dxvk
INI="-ini:Engine:[SystemSettings]:r.Nanite.Streaming.ReservedResources=0,[SystemSettings]:r.GPUScene.UseReservedResources=0,[SystemSettings]:r.Shadow.Virtual.AllocatePagePoolAsReservedResource=0,[SystemSettings]:r.SparseVolumeTexture.Streaming.UseReservedResources=0"
cd "$W64" || plain "no $W64"
say "frame generation: ${pre[*]} meat3-fg -- $proton $verb ./$EXE"
exec "${pre[@]}" "$T/meat3-fg" -- "$proton" "$verb" "./$EXE" -nosplash "$INI" "${rest[@]}" >>"$LOG" 2>&1
