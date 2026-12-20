#!/usr/bin/env bash
# Installs NeuralHub inside SN2's Proton prefix and drops the tester's nvngx_dlss*.dll next to the game exe.
# Usage: bash install-neuralhub.sh /path/to/NeuralHub_v0.9.0_setup.exe
# Backs up the tree's Binaries/Win64 first (uninstall-neuralhub.sh restores it). Downloads nothing.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../lib.sh
. "$here/../lib.sh"

SETUP=${1:-}
[[ -f $SETUP ]] || { echo "usage: $0 /path/to/NeuralHub_v0.9.0_setup.exe" >&2; exit 2; }
DROP=$KITS/dlss-dlls
need_rig
check_pins
pgrep -f "reaper SteamLaunch AppId=$APPID" >/dev/null && die "the owner's game is running: not touching anything"

shopt -s nullglob
dlls=("$DROP"/nvngx_dlss*.dll)
shopt -u nullglob
[[ ${#dlls[@]} -gt 0 ]] || die "no nvngx_dlss*.dll in $DROP (the tester supplies them; nothing was changed)"

new_run_dir neuralhub-install
STATE=$KITS/neuralhub/state
mkdir -p "$STATE"
BACKUP=$STATE/win64-backup-$(date +%m%d-%H%M%S)

# cp -a keeps the tree's symlinks as symlinks, so the backup does not copy the owner's game files.
cp -a "$WIN64" "$BACKUP"
echo "$BACKUP" >"$STATE/last-backup"
say "backed up $WIN64 to $BACKUP"
# VERIFY: the tree's Win64 files are symlinks into the owner's G. cp --remove-destination below replaces the link
# in OUR tree and never writes through it. If a file in Win64 is a plain file the backup is a full copy.
find "$WIN64" -maxdepth 1 -printf '%M %p -> %l\n' >"$RUN/win64-listing.txt"

marker=$RUN/marker.txt
touch "$marker"
base_env
GAME_ENV+=("PROTON_LOG=1" "PROTON_LOG_DIR=$RUN")
say "running the installer in the SN2 prefix (a window opens on the rig's display; finish it by hand)"
# VERIFY: the installer may ask where the game is; point it at $WIN64
env "${GAME_ENV[@]}" python3 -B "$PROTON/proton" run "$SETUP" >"$RUN/installer.out" 2>"$RUN/installer.err" || say "installer exit code $? (see $RUN/installer.err)"
WINEPREFIX=$PFX "$PROTON/files/bin/wineserver" -w 2>/dev/null || true

for d in "${dlls[@]}"; do
  cp --remove-destination -v "$d" "$WIN64/$(basename "$d")" | tee -a "$RUN/dlls-copied.txt"
done
( cd "$WIN64" && sha256sum nvngx_dlss*.dll ) >"$RUN/dlls.sha256"

find "$PFX/drive_c" -newer "$marker" -type f 2>/dev/null | head -200 >"$RUN/prefix-new-files.txt" || true
say "done. New prefix files: $RUN/prefix-new-files.txt; restore with uninstall-neuralhub.sh"
