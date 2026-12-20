#!/usr/bin/env bash
# Shared helpers for the SN2 kits. Sourced by the kit scripts, never run on its own.
# Follows the conventions of play-sn2-live.sh (driver/staging/sn2-wpB/live in the day-1212 reports): own prefix,
# frozen Proton, pins refuse before the start, wineserver -k on OUR prefix only. Guesses are marked "# VERIFY".

W=${W:-$HOME/wdb-test/twocard}
SN2=$W/sn2
PROTON=$SN2/proton
COMPAT=$SN2/compat
PFX=$COMPAT/pfx
TREE=$SN2/tree
WIN64=$TREE/Subnautica2/Binaries/Win64
KITS=${KITS:-$W/kits}
LOGS=$SN2/play-logs
APPID=1962700
GAME_EXE=Subnautica2-Win64-Shipping.exe
# Card A shows (twviewer, the monitors), card B renders the game.
# VERIFY with: lspci -D | grep VGA
# The monitors are on 0000:03:00.0 since 2026-12-13 (it was 07 before the recabling). A run with the two the wrong way round
# puts the game on the display card and the overlay on the other: 7 fps (two test runs of 2026-12-13 did exactly that).
CARD_A=${CARD_A:-0000:03:00.0}
CARD_B=${CARD_B:-0000:07:00.0}
GAME_ARGS=${GAME_ARGS:--windowed -ResX=2560 -ResY=1440 -nosplash -ini:Engine:[SystemSettings]:r.Nanite.Streaming.ReservedResources=0,[SystemSettings]:r.GPUScene.UseReservedResources=0}

SAVED=$PFX/drive_c/users/steamuser/AppData/Local/Subnautica2/Saved
PINS=$SN2/pins.txt
GAME_PID=""
RUN=""
ENGINE_INI=""
ENGINE_INI_HAD=0

say() { echo "$(basename "$0"): $*"; }
die() { echo "$(basename "$0"): ERROR: $*" >&2; exit 1; }

need_rig() {
  [[ -d $SN2 ]] || die "no $SN2: this runs on the rig"
  [[ -x $PROTON/proton ]] || die "no $PROTON/proton"
  [[ -d $PFX ]] || die "no prefix at $PFX"
  [[ -d $WIN64 ]] || die "no game tree at $WIN64"
}

# 0000:07:00.0 -> pci-0000_07_00_0 (the DRI_PRIME spelling)
pci_dri() { local s=${1//:/_}; echo "pci-${s//./_}"; }

new_run_dir() { # $1 = kit name; sets RUN
  RUN=$LOGS/kit-$1-$(date +%m%d-%H%M%S)
  mkdir -p "$RUN"
  say "logs in $RUN"
}

find_in_pfx() { # first match of a file name under the prefix's user area, or nothing
  find "$PFX/drive_c/users" -maxdepth 9 -name "$1" -print -quit 2>/dev/null || true
}

# Refuse before the start if the frozen Proton or its d3d12core.dll is not the pinned one (the first two pins of pins.txt).
check_pins() {
  local k want have
  [[ -s $PINS ]] || die "pins file $PINS missing or empty"
  for k in proton_version d3d12core_sha256; do
    want=$(grep -m1 -E "^$k=" "$PINS" | cut -d= -f2- | tr -d ' \r')
    case $k in
      proton_version) have=$(head -1 "$PROTON/version" | tr -d ' \r') ;;
      d3d12core_sha256) have=$(sha256sum "$PROTON/files/lib/wine/vkd3d-proton/x86_64-windows/d3d12core.dll" | cut -c1-64) ;;
    esac
    [[ -n $want && $want == "$have" ]] || die "pin mismatch: $k pinned '${want:-none}', now '${have:-none}' (nothing started)"
  done
}

# Back up running.dat / beforelobby.dat into the run folder, then remove them (a stale one makes the game offer a crash restore).
clear_runfiles() {
  local n f
  for n in running.dat beforelobby.dat; do
    f=$(find_in_pfx "$n")
    if [[ -n $f ]]; then
      cp -a "$f" "$RUN/$n.bak"
      rm -f "$f"
      echo "cleared stale $n ($f)" >>"$RUN/marker.txt"
    fi
  done
  [[ -f $RUN/marker.txt ]] || echo "no stale run files" >"$RUN/marker.txt"
}

# Same four lines as day-1212's Engine.ini.used. The original is kept and restored by restore_engine_ini.
install_engine_ini() {
  ENGINE_INI=$(find_in_pfx Engine.ini)
  # VERIFY: default location when the game has never written one
  [[ -n $ENGINE_INI ]] || ENGINE_INI=$SAVED/Config/Windows/Engine.ini
  mkdir -p "$(dirname "$ENGINE_INI")"
  if [[ -f $ENGINE_INI ]]; then
    cp -a "$ENGINE_INI" "$RUN/Engine.ini.orig"
    ENGINE_INI_HAD=1
  fi
  cat >"$ENGINE_INI" <<'INI'
[SystemSettings]
r.Nanite.Streaming.ReservedResources=0
r.GPUScene.UseReservedResources=0
r.Shadow.Virtual.AllocatePagePoolAsReservedResource=0
r.SparseVolumeTexture.Streaming.UseReservedResources=0
INI
  cp "$ENGINE_INI" "$RUN/Engine.ini.used"
}

restore_engine_ini() {
  [[ -n $ENGINE_INI ]] || return 0
  if [[ $ENGINE_INI_HAD == 1 ]]; then
    cp -a "$RUN/Engine.ini.orig" "$ENGINE_INI" || true
  else
    rm -f "$ENGINE_INI"
  fi
  ENGINE_INI=""
}

# Stops only our own game (process group of the launch, then our prefix's wineserver). Never matches by name,
# so the owner's Steam game, if it is running, is left alone.
kill_leftovers() {
  if [[ -n $GAME_PID ]] && kill -0 "$GAME_PID" 2>/dev/null; then
    kill -TERM -- "-$GAME_PID" 2>/dev/null || kill -TERM "$GAME_PID" 2>/dev/null || true
    sleep 2
    kill -KILL -- "-$GAME_PID" 2>/dev/null || true
  fi
  WINEPREFIX=$PFX "$PROTON/files/bin/wineserver" -k 2>/dev/null || true
}

mango_env() { # MangoHud with a csv log in the run folder, as in the earlier play runs
  local keep=() e
  for e in "${GAME_ENV[@]}"; do [[ $e == DISABLE_MANGOHUD=* ]] || keep+=("$e"); done
  GAME_ENV=("${keep[@]}")
  GAME_ENV+=(
    MANGOHUD=1
    "$( # MH_CONFIGFILE=path: MangoHud reads that file (MANGOHUD_CONFIG would override it), e.g. meat3's generated OSD config
      if [[ -n ${MH_CONFIGFILE:-} ]]; then echo "MANGOHUD_CONFIGFILE=$MH_CONFIGFILE"
      else echo "MANGOHUD_CONFIG=fps,frametime,gpu_stats,gpu_temp,output_folder=$RUN,autostart_log=20,log_interval=200"; fi)"
    "VK_IMPLICIT_LAYER_PATH=$SN2/layers-mh"
  )
}

# Builds GAME_ENV with the pinned Proton/prefix environment (see play-env.txt of the day-1212 runs).
xauth_file() { find /run/user/1000 -maxdepth 1 -name "xauth_*" -print -quit 2>/dev/null || true; }

base_env() {
  local x
  x=$(xauth_file) # VERIFY: Xwayland auth file, as tw-smoke.sh did
  GAME_ENV=(
    "SteamAppId=$APPID" "SteamGameId=$APPID" "STEAM_COMPAT_APP_ID=$APPID"
    "STEAM_COMPAT_CLIENT_INSTALL_PATH=$HOME/.local/share/Steam"
    "STEAM_COMPAT_DATA_PATH=$COMPAT"
    PROTONFIXES_DISABLE=1
    "WINEDLLOVERRIDES=${WINEDLLOVERRIDES_EXTRA:+$WINEDLLOVERRIDES_EXTRA;}winemenubuilder.exe=d"
    "XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/1000}"
    "PULSE_SERVER=unix:${XDG_RUNTIME_DIR:-/run/user/1000}/pulse/native"  # sound on (the tester, 2026-12-13); the earlier kits muted the game
    DISABLE_MANGOHUD=1
    "MESA_SHADER_CACHE_DIR=$SN2/cache/mesa"
    "VKD3D_SHADER_CACHE_PATH=$SN2/cache/vkd3d"
    "DXVK_STATE_CACHE_PATH=$SN2/cache/dxvk"
    "XDG_CACHE_HOME=$SN2/cache/xdg"
    "XDG_DATA_HOME=$SN2/xdg-play"
    "XDG_CONFIG_HOME=$SN2/xdg-config"
    "DISPLAY=${DISPLAY:-:0}"
    "XAUTHORITY=${XAUTHORITY:-$x}"
  )
}

# launch_game: runs the Shipping exe from our tree's Win64 in its own session; GAME_ENV must be set (base_env first).
launch_game() {
  mkdir -p "$SN2/cache/mesa" "$SN2/cache/vkd3d" "$SN2/cache/dxvk" "$SN2/cache/xdg"
  GAME_ENV+=("PROTON_LOG=${PROTON_LOG:-1}" "PROTON_LOG_DIR=$RUN")
  env | sort >"$RUN/host-env.txt" # no secrets expected in this environment # VERIFY
  printf '%s\n' "${GAME_ENV[@]}" >"$RUN/play-env.txt"
  (
    cd "$WIN64" || exit 1
    # GAME_WRAP="prog args --": a launch wrapper put in front of the game command, as a Steam launch option would (meat3-fg)
    # shellcheck disable=SC2086
    exec setsid env -u WDB_ENABLE -u WDB_MODE "${GAME_ENV[@]}" ${GAME_WRAP:-} python3 -B "$PROTON/proton" run "./$GAME_EXE" $GAME_ARGS ${GAME_ARGS_EXTRA:-}
  ) >"$RUN/game.out" 2>"$RUN/game.err" &
  GAME_PID=$!
  say "game pid $GAME_PID"
}

# wait_game [seconds]: until the game exits, the time limit passes, or a Steam relaunch of the owner's game shows up.
wait_game() {
  local limit=${1:-0} t0 before now
  t0=$(date +%s)
  before=$(pgrep -fc "reaper SteamLaunch AppId=$APPID" || true)
  while kill -0 "$GAME_PID" 2>/dev/null; do
    sleep 2
    now=$(pgrep -fc "reaper SteamLaunch AppId=$APPID" || true)
    if [[ $now -gt $before ]]; then
      echo "Steam relaunched the game (reaper SteamLaunch): stopping ours" | tee -a "$RUN/result.txt"
      return 0
    fi
    if [[ $limit -gt 0 && $(( $(date +%s) - t0 )) -ge $limit ]]; then
      echo "time limit ${limit}s reached" | tee -a "$RUN/result.txt"
      return 0
    fi
  done
  echo "game exited after $(( $(date +%s) - t0 ))s" >>"$RUN/result.txt"
}

# vk_gpus: one line per Vulkan device: index|name|vendorHex|deviceHex|pci   # VERIFY the vulkaninfo field names on the rig
vk_gpus() {
  command -v vulkaninfo >/dev/null || return 0
  vulkaninfo 2>/dev/null | awk '
    /^GPU[0-9]+:/ { g=$1; sub("GPU","",g); sub(":","",g); next }
    /deviceName *=/ { n=$0; sub(/^[^=]*= */,"",n); name[g]=n }
    /vendorID *=/ { v[g]=$3 }
    /deviceID *=/ { d[g]=$3 }
    /pciDomain *=/ { dom[g]=$3 }
    /pciBus *=/ { bus[g]=$3 }
    /pciDevice *=/ { dev[g]=$3 }
    /pciFunction *=/ { fn[g]=$3 }
    END { for (i in name) print i "|" name[i] "|" v[i] "|" d[i] "|" dom[i] "," bus[i] "," dev[i] "," fn[i] }' | sort -n
}

# gpu_line_for_pci 0000:07:00.0 -> the vk_gpus line of that card, if any
gpu_line_for_pci() {
  local line pci want=$1 dom bus dev fn got
  while IFS= read -r line; do
    pci=${line##*|}
    IFS=, read -r dom bus dev fn <<<"$pci"
    [[ -n $bus ]] || continue
    got=$(printf '%04x:%02x:%02x.%x' $((dom)) $((bus)) $((dev)) $((fn)) 2>/dev/null || true)
    if [[ $got == "$want" ]]; then echo "$line"; return 0; fi
  done < <(vk_gpus)
  return 1
}

# mango_mean_fps DIR: mean of the fps column of the newest MangoHud csv
mango_mean_fps() {
  local f
  f=$(find "$1" -maxdepth 1 -name '*.csv' ! -name '*summary*' -printf '%T@ %p\n' 2>/dev/null | sort -nr | head -1 | cut -d' ' -f2- || true)
  [[ -n $f ]] || { echo "n/a"; return 0; }
  awk -F, 'hdr==0 && $1=="fps" { hdr=1; next } hdr && $1+0>0 { s+=$1; n++ } END { if (n) printf "%.1f", s/n; else print "n/a" }' "$f"
}
