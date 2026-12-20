#!/bin/bash
# Takes twviewer's place in play-fg.sh (VIEWER=...): the native bridge on the frame-generation card plus the Windows helper that
# drives AMD's FSR frame generation through AMD's own swapchain. Arguments from play-fg.sh are ignored except --pci.
# Rig layout: ~/wdb-test/fgbridge/fgbridge and ~/wdb-test/fghelper/run.sh.
PCI=0000:03:00.0
while [[ $# -gt 0 ]]; do case $1 in --pci) PCI=$2; shift 2 ;; *) shift ;; esac; done
B=$HOME/wdb-test/fgbridge
H=$HOME/wdb-test/fghelper
"$B/fgbridge" --pci "$PCI" >"$B/bridge.log" 2>&1 &
BP=$!
# KWin: the helper's window above the panels, re-raised whenever focus changes (fgh-above.js). Panels and keep-above windows
# share one layer, so keep-above alone leaves the taskbar on top.
export DBUS_SESSION_BUS_ADDRESS=${DBUS_SESSION_BUS_ADDRESS:-unix:path=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/bus}
kwin_script() {
  command -v qdbus6 >/dev/null || return 0
  qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript wdbfgh >/dev/null 2>&1
  [[ $1 == load ]] || return 0
  local id; id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript "$B/fgh-above.js" wdbfgh 2>/dev/null) || return 0
  qdbus6 org.kde.KWin "/Scripting/Script$id" org.kde.kwin.Script.run >/dev/null 2>&1
}
kwin_script load
# The helper's window must not catch the mouse: xpass gives it an empty input shape from outside and keeps doing so.
XP=
if [[ -x $B/xpass ]]; then "$B/xpass" --class fghelper --watch 0 --place-class steam_app_ >"$B/xpass.log" 2>&1 & XP=$!; fi
cleanup() { kill "$BP" $XP 2>/dev/null; pkill -f 'fghelper[.]exe' 2>/dev/null; rm -f /dev/shm/wdb-fgb; kwin_script unload; }
trap 'cleanup; exit 0' TERM INT
while kill -0 "$BP" 2>/dev/null; do
  CARD=${PCI//[:.]/_} "$H/run.sh" --live --window 0,0 ${FGH_ARGS:-} >"$H/live.out" 2>&1 &
  HP=$!
  wait "$HP"; RC=$?
  if [[ $RC == 4 ]]; then echo "fg-amd-viewer: AMD's trained model is not available (amdxcffx64.dll missing?); not restarting the helper"; wait "$BP"; break; fi
  echo "fg-amd-viewer: helper ended ($(tail -1 "$H/fghelper.log" 2>/dev/null)); restarting in 1 s"
  sleep 1
done
cleanup
