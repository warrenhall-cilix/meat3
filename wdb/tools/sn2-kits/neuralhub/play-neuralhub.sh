#!/usr/bin/env bash
# One SN2 run on a single card with loading logs. WINEDEBUG=+loaddll filtered to nvngx|ffx|neural.
# Usage: bash play-neuralhub.sh        Env: CARD=0000:07:00.0 (default card B)  DURATION=secs
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../lib.sh
. "$here/../lib.sh"

CARD=${CARD:-$CARD_B}
DURATION=${DURATION:-0}
need_rig
check_pins
pgrep -f "reaper SteamLaunch AppId=$APPID" >/dev/null && die "the owner's game is running (reaper SteamLaunch): not starting"

new_run_dir neuralhub-play
filter_logs() {
  { grep -aihE 'nvngx|ffx|neural' "$RUN"/steam-"$APPID".log "$RUN/game.err" "$RUN/game.out" 2>/dev/null || true; } >"$RUN/loaddll-filtered.txt"
  say "filtered load log: $RUN/loaddll-filtered.txt ($(wc -l <"$RUN/loaddll-filtered.txt") lines)"
}
cleanup() {
  trap - EXIT INT TERM HUP
  kill_leftovers
  restore_engine_ini
  filter_logs
  say "mean fps $(mango_mean_fps "$RUN"); logs in $RUN"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

clear_runfiles
install_engine_ini
base_env
mango_env
GAME_ENV+=(
  "DRI_PRIME=$(pci_dri "$CARD")" MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1
  PROTON_LOG=1 "WINEDEBUG=+loaddll"
  # VERIFY: NeuralHub may need its own overrides (nvngx=n,b etc.); set WINEDLLOVERRIDES_EXTRA="..." if its README says so
)
launch_game
say "on $CARD: close the game window to finish (DURATION=$DURATION)"
wait_game "$DURATION"
