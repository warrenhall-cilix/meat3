#!/bin/bash
# Frame generation without installing anything: sets up the whole set in one folder, as the user, for a pre-flight on a
# test machine. Nothing is written outside DEST; no sudo.
#
#   packaging/fg-preflight.sh DEST KIT NVIDIA_DIR [D4R]
#     DEST        the folder (made if missing)
#     KIT         meat3-fg-N-x86_64.tar.gz from packaging/build-fgkit.sh (its .sha256 beside it is checked when present)
#     NVIDIA_DIR  a folder with the user's nvngx_dlss.dll and _nvngx.dll (nvngx_dlssd.dll optional)
#     D4R         d4r-0.1.5-linux.zip, or a folder searched for it; downloaded from d4r's page when not given or not found
# Then:  . DEST/env.sh && python3 -m meat3.framegen doctor
set -euo pipefail
SRC="$(cd "$(dirname "$0")/.." && pwd)"
[[ $# -ge 3 ]] || { sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
DEST="$(mkdir -p "$1" && cd "$1" && pwd)" KIT="$2" NV="$3" D4R="${4:-}"
# shellcheck source=packaging/framegen.sh
. "$SRC/packaging/framegen.sh"
FG_ROOT="$DEST/fg"
sudo() { "$@"; }                       # framegen.sh's helpers, without root: everything lands in DEST
bcn_fetch() { curl -fsSL --max-time 300 -o "$2" "$1"; }
export TMPDIR="$DEST/tmp"; mkdir -p "$TMPDIR" "$FG_ROOT"

echo "== programs kit"
if [[ -f "$KIT.sha256" && "$(awk 'NR==1 {print $1}' "$KIT.sha256")" != "$(fg_sha "$KIT")" ]]; then
    echo "   $KIT does not match its .sha256"; exit 1
fi
fg_unpack "$KIT" "$TMPDIR"
fg_put "$FG_DIR" "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"
rm -rf "$FG_ROOT/licenses" && cp -R "$FG_DIR/licenses" "$FG_ROOT/licenses"
rm -rf "${FG_DIR:?}"

echo "== AMD's two DLLs"
fg_amd

echo "== user folders (separate from the real meat3's)"
export XDG_CONFIG_HOME="$DEST/xdg/config" XDG_DATA_HOME="$DEST/xdg/data" XDG_STATE_HOME="$DEST/xdg/state" XDG_CACHE_HOME="$DEST/xdg/cache"
mkdir -p "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME"
cat >"$DEST/env.sh" <<EOF
# frame generation pre-flight: source this file (bash); made by packaging/fg-preflight.sh
unset MEAT3_FG_KIT
export PYTHONPATH="$SRC\${PYTHONPATH:+:\$PYTHONPATH}"
export XDG_CONFIG_HOME="$XDG_CONFIG_HOME" XDG_DATA_HOME="$XDG_DATA_HOME" XDG_STATE_HOME="$XDG_STATE_HOME" XDG_CACHE_HOME="$XDG_CACHE_HOME"
export MEAT3_FG_VIEWER="$FG_ROOT/twviewer" MEAT3_FG_LAYER_DIR="$FG_ROOT/layers" MEAT3_FG_BRIDGE="$FG_ROOT/fgbridge"
export MEAT3_FG_HELPER_DIR="$FG_ROOT/fghelper" MEAT3_FG_XPASS="$FG_ROOT/xpass" MEAT3_FG_KWIN_SCRIPT="$FG_ROOT/fgh-above.js"
export MEAT3_FG_CURFIX="$FG_ROOT/curfix.exe" MEAT3_FG_MOTION="$FG_ROOT/motion"
EOF
# shellcheck source=/dev/null
. "$DEST/env.sh"

echo "== motion data files (d4r)"
zip=""
if [[ -f "$D4R" ]]; then zip="$D4R"
elif [[ -d "$D4R" ]]; then
    want="$(cd "$SRC" && python3 -c 'from meat3.core import mvfetch; print(mvfetch.SHA256)')"
    while IFS= read -r -d '' z; do
        [[ "$(fg_sha "$z")" == "$want" ]] && { zip="$z"; break; }
    done < <(find "$D4R" -maxdepth 3 -name '*.zip' -size +100M -print0)
    [[ -n "$zip" ]] && echo "   reusing $zip" || echo "   no d4r 0.1.5 zip in $D4R: downloading"
fi
(cd "$SRC" && python3 -m meat3.framegen motion install ${zip:+--from "$zip"})

echo "== NVIDIA's files from $NV and the settings that were tried on the two-card PC"
python3 - "$NV" <<'PY'
import json, os, sys
from meat3.core import dlss, framegen
names = [n for n in ("nvngx_dlss.dll", "_nvngx.dll", "nvngx_dlssd.dll") if os.path.isfile(os.path.join(sys.argv[1], n))]
for r in dlss.import_files([os.path.join(sys.argv[1], n) for n in names], dlss.dlss_dir()):
    print(f"   {r.get('name')}: {'ok ' + str(r.get('version', '')) if r.get('ok') else r.get('problem')}")
p = framegen.config_path()
if not os.path.exists(p):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    s = dict(framegen.defaults(), enabled=True, generator="amd", use_mv=True, reflex=True, dlss={"enabled": True})
    with open(p, "w") as f:
        json.dump(s, f, indent=1)
PY
rm -rf "$TMPDIR"
echo
echo "Done. Check with:  . $DEST/env.sh && python3 -m meat3.framegen doctor"
