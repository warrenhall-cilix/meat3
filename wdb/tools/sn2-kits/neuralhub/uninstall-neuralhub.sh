#!/usr/bin/env bash
# Puts the tree's Binaries/Win64 back from the backup install-neuralhub.sh made.
# Usage: bash uninstall-neuralhub.sh [backup-dir]     (default: the one in kits/neuralhub/state/last-backup)
# The prefix itself is not rolled back: NeuralHub's own files stay in it (harmless to the game; see README to reset).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../lib.sh
. "$here/../lib.sh"

STATE=$KITS/neuralhub/state
BACKUP=${1:-$(cat "$STATE/last-backup" 2>/dev/null || true)}
[[ -n $BACKUP && -d $BACKUP ]] || die "no backup directory (give one as the argument)"
need_rig
pgrep -f "reaper SteamLaunch AppId=$APPID" >/dev/null && die "the owner's game is running: not touching anything"
WINEPREFIX=$PFX "$PROTON/files/bin/wineserver" -k 2>/dev/null || true

# -a keeps symlinks as links; --delete removes what the install added. Only our tree is written.
rsync -a --delete "$BACKUP/" "$WIN64/"
say "restored $WIN64 from $BACKUP"
