#!/usr/bin/env bash
# Read-only inventory of upscaler/frame-gen bits in the SN2 install and the Proton prefix. Writes inventory.txt.
# Usage: bash inventory.sh        (GAME_DIR=/path overrides the install search)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=lib.sh
. "$here/lib.sh"

new_run_dir inventory
OUT=$RUN/inventory.txt

find_game_dir() {
  local lib mf
  [[ -n ${GAME_DIR:-} ]] && { echo "$GAME_DIR"; return; }
  for lib in "$HOME/.local/share/Steam" "/mnt/Slow Storage/SteamLibrary"; do # VERIFY: the second is where the earlier runs found G
    for mf in "$lib"/steamapps/appmanifest_$APPID.acf; do
      [[ -f $mf ]] && { echo "$lib/steamapps/common/$(sed -n 's/.*"installdir"[^"]*"\([^"]*\)".*/\1/p' "$mf")"; return; }
    done
  done
  # libraryfolders.vdf lists the other libraries
  while IFS= read -r lib; do
    mf=$lib/steamapps/appmanifest_$APPID.acf
    [[ -f $mf ]] && { echo "$lib/steamapps/common/$(sed -n 's/.*"installdir"[^"]*"\([^"]*\)".*/\1/p' "$mf")"; return; }
  done < <(sed -n 's/.*"path"[^"]*"\([^"]*\)".*/\1/p' "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" 2>/dev/null || true)
}

G=$(find_game_dir || true)
{
  echo "# inventory $(date -Is)"
  echo "game dir : ${G:-NOT FOUND}"
  echo "our tree : $TREE"
  echo "our prefix: $PFX"
  echo "owner prefix: $(dirname "${G:-/nonexistent}")/../compatdata/$APPID/pfx" # VERIFY: Steam keeps it next to steamapps/common
  echo "proton   : $(cat "$PROTON/version" 2>/dev/null || echo '?')"
  echo

  roots=()
  [[ -n $G && -d $G ]] && roots+=("$G")
  [[ -d $TREE ]] && roots+=("$TREE")
  [[ -d $PFX/drive_c ]] && roots+=("$PFX/drive_c")

  echo "== upscaler DLLs =="
  for r in "${roots[@]}"; do
    find "$r" \( -iname 'amd_fidelityfx*' -o -iname 'ffx_*' -o -iname 'nvngx*' -o -iname 'sl.*' -o -iname 'libxess*' \) \
      -not -iname '*.pdb' -printf '%p\t%s bytes\n' 2>/dev/null || true
  done
  echo
  echo "== *.uplugin matching FSR|DLSS|XeSS|Streamline|NIS =="
  for r in "${roots[@]}"; do
    find "$r" -iname '*.uplugin' 2>/dev/null | grep -iE '(FSR|DLSS|XeSS|Streamline|NIS)[^/]*$' || true
  done
  echo
  echo "== ini settings (Upscal|FSR|DLSS|XeSS|TSR|ScreenPercentage|FrameGen) =="
  while IFS= read -r f; do
    echo "-- $f"
    grep -nEi 'Upscal|FSR|DLSS|XeSS|TSR|ScreenPercentage|FrameGen' "$f" || echo "(no match)"
  done < <(find "$PFX/drive_c/users" \( -name Engine.ini -o -name GameUserSettings.ini \) 2>/dev/null || true)
} >"$OUT"

cat "$OUT"
say "written: $OUT"
