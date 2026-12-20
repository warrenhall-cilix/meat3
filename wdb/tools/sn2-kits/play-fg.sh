#!/usr/bin/env bash
# One SN2 run with the game rendering on card B and twviewer-fg showing it on card A.
#   bash play-fg.sh native   no viewer: the game displays on card B and reaches the screen by PRIME
#   bash play-fg.sh blend    layer export + twviewer --fg blend on card A
#   bash play-fg.sh me       layer export + twviewer --fg me    on card A
# Env: SELECT=dri|vkd3d|mesa|all  how card B is selected (default dri, see README)
#      DURATION=secs              stop after this long (default 0: until the game window is closed)
#      NO_MOUSE=1                 start the viewer with --no-mouse
#      CARD_A / CARD_B            PCI addresses (viewer card / game card; defaults as in play-tw.sh, see lib.sh)
# Needs ~/wdb-test/twocard/twviewer-fg/twviewer (deploy.sh) and ~/wdb-test/twocard/layers-tw (the layer build).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=lib.sh
. "$here/lib.sh"

MODE=${1:-}
case $MODE in native | blend | me) ;; *) echo "usage: $0 native|blend|me" >&2; exit 2 ;; esac
SELECT=${SELECT:-dri}
DURATION=${DURATION:-0}
VIEWER=${VIEWER:-$W/twviewer-fg/twviewer}  # override: another program that takes the viewer's place (e.g. the AMD frame-gen bridge + helper)
LAYERS=${LAYERS:-$W/layers-tw-mv} # the WTW2 build (motion-vector export); the viewer deploy.sh builds speaks WTW2 only

need_rig
check_pins
if [[ $MODE != native ]]; then
  [[ -x $VIEWER ]] || die "no $VIEWER (run deploy.sh from the Mac)"
  [[ -d $LAYERS ]] || die "no layer directory $LAYERS" # VERIFY: where the layers-tw layer lives
fi
pgrep -f "reaper SteamLaunch AppId=$APPID" >/dev/null && die "the owner's game is running (reaper SteamLaunch): not starting"

new_run_dir "fg-$MODE"
VP=""
CHK=""
VRR_WAS=""
KS=()

# gpu_check: which card is the game really rendering on? DRM fdinfo of the game's own processes names the PCI device.
gpu_check() {
  local p out=$RUN/gpucheck.txt
  {
    echo "wanted card B = $CARD_B (card A = $CARD_A), SELECT=$SELECT"
    for p in $(pgrep -g "$GAME_PID" 2>/dev/null || true); do
      for f in /proc/"$p"/fdinfo/*; do
        awk '/^drm-pdev:/ { p=$2 } /^drm-engine-gfx:/ { g=$2 } END { if (p != "") print p, g+0 }' "$f" 2>/dev/null || true
      done
    done | sort | awk '{ if ($2 > m[$1]) m[$1]=$2; n[$1]++ } END { for (k in n) print "drm-pdev " k ": " n[k] " fds, max gfx ns " m[k] }'
    grep -ahE 'MangoHud header:' "$RUN/game.out" "$RUN/game.err" 2>/dev/null | head -1 || true
    grep -aihE 'vkd3d-proton.*(physical device|adapter|using device|selected)' "$RUN"/steam-"$APPID".log 2>/dev/null | head -3 || true # VERIFY pattern
  } >"$out" 2>&1
  if ! grep -q '^drm-pdev ' "$out"; then
    # no drm-pdev in fdinfo: sample amdgpu's busy percentage on both cards instead (5 x 1 s)
    local i a b
    for i in 1 2 3 4 5; do
      a=$(cat "/sys/bus/pci/devices/$CARD_A/gpu_busy_percent" 2>/dev/null || echo n/a)
      b=$(cat "/sys/bus/pci/devices/$CARD_B/gpu_busy_percent" 2>/dev/null || echo n/a)
      echo "gpu_busy_percent sample $i: card A ($CARD_A) $a, card B ($CARD_B) $b" | tee -a "$out"
      sleep 1
    done
    echo "GPU CHECK (no drm-pdev): compare the busy numbers above; the game's card should be the busy one" | tee -a "$out"
  elif grep -q "drm-pdev $CARD_B: .*max gfx ns [1-9]" "$out" && ! grep -q "drm-pdev $CARD_A: .*max gfx ns [1-9]" "$out"; then
    echo "GPU CHECK OK: the game renders on card B ($CARD_B)" | tee -a "$out"
  else
    echo "GPU CHECK: card B ($CARD_B) is NOT the only busy card, see $out" | tee -a "$out"
  fi
}

summary() {
  local src=n/a disp=n/a me=n/a
  if [[ -s $RUN/viewer.log ]] && grep -aq displayed "$RUN/viewer.log"; then
    read -r disp src me < <(grep -a displayed "$RUN/viewer.log" | tail -n +6 |
      sed -E 's/.*twviewer ([0-9.]+) fps displayed \| source ([0-9.]+) fps.*ME ([0-9.]+) ms.*/\1 \2 \3/' |
      awk '{ d+=$1; s+=$2; m+=$3; n++ } END { if (n) printf "%.1f %.1f %.2f\n", d/n, s/n, m/n; else print "n/a n/a n/a" }')
  else
    src=$(mango_mean_fps "$RUN")
    disp=$src
  fi
  {
    echo "source fps    : $src (mode $MODE)"
    echo "displayed fps : $disp"
    echo "ME ms         : $me"
    [[ -s $RUN/viewer.log ]] && echo "viewer last   : $(grep -a '^twviewer ' "$RUN/viewer.log" | tail -1)"
  } | tee "$RUN/summary.txt"
}

cleanup() {
  trap - EXIT INT TERM HUP
  [[ -n $CHK ]] && kill "$CHK" 2>/dev/null || true
  [[ -n ${UFS:-} ]] && kill "$UFS" 2>/dev/null || true
  [[ -n $GAME_PID ]] && gpu_check >/dev/null 2>&1 || true
  [[ -n $VP ]] && { kill -TERM "$VP" 2>/dev/null || true; sleep 1; kill -KILL "$VP" 2>/dev/null || true; }
  kill_leftovers
  restore_engine_ini
  [[ -n ${VRR_WAS:-} ]] && "${KS[@]}" "output.$VRR_OFF.vrrpolicy.$VRR_WAS" >/dev/null 2>&1 && say "VRR on $VRR_OFF back to $VRR_WAS"
  summary || true
  say "ended, Engine.ini restored; logs in $RUN"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

vk_gpus >"$RUN/vk-gpus.txt" || true
B_LINE=$(gpu_line_for_pci "$CARD_B" || true)
if [[ -n $B_LINE ]]; then
  say "card B per vulkaninfo: $B_LINE"
else
  say "WARNING: vulkaninfo does not show $CARD_B (or no vulkaninfo); the GPU check will tell"
fi

clear_runfiles
install_engine_ini
base_env
mango_env

# Card B selection. dri is the one with proof (tw-smoke.sh pinned vkcube with it); vkd3d and mesa are untested on the game. # VERIFY
# SHOW_ALL_GPUS=1: without MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE, so every process sees both cards. With it set, Wine registered
# only card A as a GPU, card B got no adapter LUID, and NGX (d4r) failed its hardware check on NvAPI_GPU_GetLogicalGpuInfo (2026-12-13).
sel_dri() {
  GAME_ENV+=("DRI_PRIME=$(pci_dri "$CARD_B")" "VKD3D_FILTER_DEVICE_NAME=${FILTER_NAME:-RX 9070}" VKD3D_DEBUG=warn)
  [[ ${SHOW_ALL_GPUS:-} == 1 ]] || GAME_ENV+=(MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1)
} # as play-tw.sh
sel_vkd3d() {
  local idx=${B_LINE%%|*}
  [[ -n $idx ]] || die "SELECT=vkd3d needs vulkaninfo to find card B's index"
  GAME_ENV+=("VKD3D_VULKAN_DEVICE=$idx" VKD3D_DEBUG=info)
}
sel_mesa() {
  local f vid did
  IFS='|' read -r _ _ vid did _ <<<"$B_LINE"
  [[ -n $vid ]] || die "SELECT=mesa needs vulkaninfo to find card B's vendor:device id"
  # identical cards share one id: Mesa then takes the first, so this cannot tell two 9070 XTs apart. # VERIFY
  f=$(printf '%04x:%04x' $((vid)) $((did)))
  GAME_ENV+=("MESA_VK_DEVICE_SELECT=$f" MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1)
}
# D4R=1: what d4r 0.1.5 needs to really run DLSS on this two-card rig (proven 2026-12-13: preset K on card B, 81 fps at Quality).
#  - PROTON_FORCE_NVAPI / DXVK_NVAPI_GPU_ARCH: d4r's own launch options; without them only its front DLL loads and DLSS silently is not NVIDIA's
#  - SHOW_ALL_GPUS: Wine must see card B or it gets no adapter LUID and NGX says "unsupported hw"
#  - DXVK_FILTER_DEVICE_NAME + -graphicsadapter=0: with all GPUs visible the game otherwise picks the integrated GPU
#  - ROCR_VISIBLE_DEVICES=1: d4r's compute on card B (KFD order: card A, card B, iGPU)
# REFLEX=1: the game's own NVIDIA Reflex on an AMD card, through the low_latency_layer (Korthos-Software, MIT). GE-Proton 11
# ships it and adds its manifest path itself when LOW_LATENCY_LAYER=1 is set (proton script, "lowlatencylayer"); the layer
# offers VK_NV_low_latency2, which dxvk-nvapi and vkd3d-proton need before they answer the game's Reflex calls (without it:
# "NvAPI_D3D_GetSleepStatus: No implementation", and the game turns Reflex off). Needs D4R=1 as well (the game must see an
# NVIDIA card through nvapi). Do NOT add a second copy of the layer to the path: with two the game found no D3D12 adapter
# and quit (HandleUnsupportedRHI.D3D12, 2026-12-14).
if [[ ${REFLEX:-} == 1 ]]; then
  GAME_ENV_EXTRA="${GAME_ENV_EXTRA:-} LOW_LATENCY_LAYER=1 LOW_LATENCY_LAYER_REFLEX=1"
fi
if [[ ${D4R:-} == 1 ]]; then
  SHOW_ALL_GPUS=1
  GAME_ARGS_EXTRA="${GAME_ARGS_EXTRA:-} -graphicsadapter=0"
  GAME_ENV_EXTRA="${GAME_ENV_EXTRA:-} PROTON_FORCE_NVAPI=1 DXVK_NVAPI_GPU_ARCH=AD100 ROCR_VISIBLE_DEVICES=1 DXVK_FILTER_DEVICE_NAME=9070"
  export GAME_ARGS_EXTRA
fi
case $SELECT in
  dri) sel_dri ;;
  vkd3d) sel_vkd3d ;;
  mesa) sel_mesa ;;
  all) sel_dri; sel_vkd3d; sel_mesa ;;
  *) die "SELECT must be dri|vkd3d|mesa|all" ;;
esac

# GAME_ENV_EXTRA="NAME=value NAME2=value2": extra environment for the game (e.g. d4r's PROTON_FORCE_NVAPI=1 DXVK_NVAPI_GPU_ARCH=AD100)
if [[ -n ${GAME_ENV_EXTRA:-} ]]; then read -r -a _x <<<"$GAME_ENV_EXTRA"; GAME_ENV+=("${_x[@]}"); fi

if [[ $MODE != native ]]; then
  # As play-tw.sh: the explicit _tw layer, the old implicit one stays hidden (VK_IMPLICIT_LAYER_PATH=layers-mh from mango_env,
  # WDB_ENABLE/WDB_MODE unset in launch_game).
  GAME_ENV+=("VK_LAYER_PATH=$LAYERS" VK_INSTANCE_LAYERS=VK_LAYER_WDB_afr_tw WDB_TW_LAYER=1 WDB_TW_EXPORT=1)
  # GAME_PRESENT=mailbox|fifo|immediate: force the game's swapchain present mode (Mesa's MESA_VK_WSI_PRESENT_MODE). Unset: the game's own.
  # Why: with the game fullscreen, focused and tearing (immediate), KWin repaints that monitor only when the game commits, and the
  # overlay on top is held to the game's rate (seen 2026-12-13: displayed == source in every second, VRR off made no difference).
  # Both are needed together (2026-12-13, in-world, same monitor): mailbox alone 1.0x, VRR off alone 1.0x, both 2.0x (125 shown / 62).
  # Defaults: mailbox and DP-2 (the rig's main output). Set either to the empty string to leave it alone.
  GAME_PRESENT=${GAME_PRESENT-mailbox}
  VRR_OFF=${VRR_OFF-DP-2}
  [[ -n ${GAME_PRESENT:-} ]] && GAME_ENV+=("MESA_VK_WSI_PRESENT_MODE=$GAME_PRESENT")
  # VRR_OFF=<output name, e.g. DP-2>: variable refresh off on that output for the run, put back in cleanup.
  if [[ -n ${VRR_OFF:-} ]]; then
    KS=(env WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-1}" XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}" kscreen-doctor)
    VRR_WAS=$("${KS[@]}" -o 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | awk -v o="$VRR_OFF" '$1=="Output:"{f=($3==o)} f&&/Vrr:/{print tolower($2); exit}')
    if [[ $VRR_WAS == automatic || $VRR_WAS == always ]]; then
      "${KS[@]}" "output.$VRR_OFF.vrrpolicy.never" >/dev/null 2>&1 && say "VRR on $VRR_OFF: $VRR_WAS -> never (restored at the end)"
    else
      say "VRR on $VRR_OFF is '${VRR_WAS:-unknown}': left alone"; VRR_WAS=""
    fi
  fi
  # a socket file left by an earlier game blocks nothing but misleads the viewer: remove it unless something listens
  SOCK=${XDG_RUNTIME_DIR:-/run/user/1000}/wdb-tw.sock
  if [[ -S $SOCK ]]; then
    if ss -xl 2>/dev/null | grep -q "wdb-tw.sock"; then die "a process listens on $SOCK (another viewer?): not starting"; fi
    rm -f "$SOCK"
    say "removed stale $SOCK"
  fi
fi

launch_game
# GAME_WINDOWED (default 1 with a viewer): take the game's window out of fullscreen and keep it a plain window of the monitor's size.
# KWin stacks an ACTIVE FULLSCREEN window above keep-above windows, which put the overlay behind the game (2026-12-13). The other way
# round (an unmanaged overlay) broke the game's mouse lock. Watches for 40 s, since the game sets fullscreen again while it loads.
unfullscreen_game() {
  local w st i
  local gx gy gw gh ax=0 ay=0 X Y WIDTH HEIGHT
  IFS=, read -r gx gy gw gh <<<"${GAME_GEOM:-1440,690,2560,1440}"
  # For the whole run, not just the start: the game went back to fullscreen minutes in (after a focus change) and covered the
  # overlay again (the tester, 2026-12-13: "no green square unless I am not focused").
  i=0
  while pgrep -x GameThread >/dev/null 2>&1 || [[ $i -lt 40 ]]; do
    i=$((i + 1))
    for w in $(xdotool search --name '^Subnautica 2' 2>/dev/null || true); do
      st=$(xprop -id "$w" _NET_WM_STATE 2>/dev/null || true)
      if [[ $st == *FULLSCREEN* ]]; then
        xdotool windowstate --remove FULLSCREEN "$w" 2>/dev/null || true
        echo "$(date +%T) window $w: fullscreen removed" >>"$RUN/windowed.txt"
      fi
      # borderless and exactly over the monitor (GAME_GEOM=x,y,w,h; the rig's DP-2 by default): a title bar or the panel's
      # work area gave 2560x1380, which the overlay then stretched
      # KWin places the window 32 px off what was asked (seen 2026-12-13: asked y=690, got 658), so ask again with the error added.
      eval "$(xdotool getwindowgeometry --shell "$w" 2>/dev/null | grep -E '^(X|Y|WIDTH|HEIGHT)=')" || true
      if [[ ${X:-} != "$gx" || ${Y:-} != "$gy" || ${WIDTH:-} != "$gw" || ${HEIGHT:-} != "$gh" ]]; then
        xprop -id "$w" -f _MOTIF_WM_HINTS 32c -set _MOTIF_WM_HINTS "2, 0, 0, 0, 0" 2>/dev/null || true
        xdotool windowsize "$w" "$gw" "$gh" windowmove "$w" $((gx + ax)) $((gy + ay)) 2>/dev/null || true
        sleep 0.3
        eval "$(xdotool getwindowgeometry --shell "$w" 2>/dev/null | grep -E '^(X|Y)=')" || true
        ax=$((ax + gx - ${X:-$gx})); ay=$((ay + gy - ${Y:-$gy}))
        [[ $i -le 6 ]] && echo "$(date +%T) window $w: now at ${X:-?},${Y:-?} (wanted $gx,$gy; next correction $ax,$ay)" >>"$RUN/windowed.txt"
      fi
    done
    sleep 1
  done
}
if [[ $MODE != native && ${GAME_WINDOWED-1} == 1 ]]; then unfullscreen_game & UFS=$!; fi
if [[ $MODE != native ]]; then
  sleep 5
  VARGS=(--pci "$CARD_A" --display 0 --fg "$MODE")
  # the overlay hides while another window has the focus (it is keep-above over the whole output); FOLLOW_TITLE= turns that off
  [[ -n ${FOLLOW_TITLE-Subnautica 2} ]] && VARGS+=(--follow-title "${FOLLOW_TITLE-Subnautica 2}")
  if [[ -n ${VIEWER_EXTRA:-} ]]; then read -r -a _v <<<"$VIEWER_EXTRA"; VARGS+=("${_v[@]}"); fi
  [[ -n ${NO_MOUSE:-} ]] && VARGS+=(--no-mouse)
  # FG_MULT=N (2 to 32): the multiplier the overlay starts with (F10 cycles 2, 3, 4, 8, 16, 25)
  [[ -n ${FG_MULT:-} ]] && VARGS+=(--fg-mult "$FG_MULT")
  # FG_WARP=1: the mouse warp on top of frame generation (F8 toggles it in the game). WARP_FOV / WARP_RAD_PER_COUNT / WARP_OFFSET_MS
  # are the game's horizontal field of view in degrees, radians of turn per mouse count, and a latency trim.
  if [[ ${FG_WARP:-} == 1 ]]; then
    VARGS+=(--fg-warp)
    [[ -n ${WARP_FOV:-} ]] && VARGS+=(--fov "$WARP_FOV")
    [[ -n ${WARP_RAD_PER_COUNT:-} ]] && VARGS+=(--rad-per-count "$WARP_RAD_PER_COUNT")
    [[ -n ${WARP_OFFSET_MS:-} ]] && VARGS+=(--offset-ms "$WARP_OFFSET_MS")
  fi
  [[ -n ${VIEWER_PRESENT:-} ]] && VARGS+=(--present-mode "$VIEWER_PRESENT")
  [[ ${VIEWER_OVERRIDE:-} == 1 ]] && VARGS+=(--override-redirect)
  # VIEWER_MANGOHUD=1: MangoHud on the viewer too (its on-screen fps); the default keeps it off
  VMH=(MANGOHUD=0 DISABLE_MANGOHUD=1)
  [[ ${VIEWER_MANGOHUD:-} == 1 ]] && VMH=(MANGOHUD=1 DISABLE_MANGOHUD=0)
  env -u VK_LAYER_PATH -u VK_INSTANCE_LAYERS -u WDB_TW_LAYER -u WDB_TW_EXPORT -u DRI_PRIME \
    -u MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE -u VKD3D_FILTER_DEVICE_NAME -u VK_IMPLICIT_LAYER_PATH \
    "${VMH[@]}" DISABLE_LSFGVK=1 "DISPLAY=${DISPLAY:-:0}" "XAUTHORITY=${XAUTHORITY:-$(xauth_file)}" \
    "$VIEWER" "${VARGS[@]}" >"$RUN/viewer.log" 2>&1 &
  VP=$!
  say "twviewer pid $VP: ${VARGS[*]}"
fi
(sleep 60; gpu_check) &
CHK=$!

say "$MODE: close the game window to finish (DURATION=$DURATION)"
wait_game "$DURATION"
