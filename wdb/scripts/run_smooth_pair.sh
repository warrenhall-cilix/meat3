#!/usr/bin/env bash
# run_smooth_pair.sh: one command for the on-screen smoothness of AFR on a pair of devices (docs/AFR.md 19, the pacing study 12).
#
#   run_smooth_pair.sh [--out DIR] [--pair <A bdf> <B bdf>] [--target-ms 12] [--frames 300] [--reps 3] [--budget-s 360]
#                      [--width W --height H | --output NAME] [--present-mode immediate|mailbox|fifo] [--lock FILE] [--per-run-s 60]
#                      [--smoke PATH] [--layer-so PATH] [--no-bda] [--wait-others SECONDS] [--report-only] [--phase]
#
# (a) The pair: by default one card as both devices (WDB_TEST_SAME_DEVICE=1: a rehearsal; its cadence figures do NOT represent two
#     cards). --pair: two physical devices; when their PCI vendor:device ids differ the run adds WDB_TEST_CHAOS=1 (a mismatched pair),
#     but only when the layer lists that knob in its log, else it stops with one line. The probe run's log must show alternate frames
#     on (AFR_INIT state=on, MIRROR_TOPOLOGY b_exec=full); on a mismatched pair where it does not, the probe is tried once more with
#     wdb_smoke --no-bda (two drivers: bufferDeviceAddress keeps B record-only, chaos exec H11), and that is kept only if it gives
#     alternate frames; else the script stops with one line. --no-bda forces it. Every AFR run of the sweep is checked the same way.
# Window size: 2560x1440 unless given. --width/--height set it; --output NAME (an xrandr output, e.g. DP-1) takes that ONE output's mode
#     size from `xrandr --query`. The size is never read from the whole X screen: on three monitors that is 5440x2560, B's proxy then
#     goes over its test budget and alternate frames switch off. Put the window on the output you mean by hand (the compositor
#     decides where it lands); for FIFO that is the 165 Hz output.
# (b) Calibration: --target-ms is the GPU work of one frame on ONE card by itself (docs/TWO_CARD_DAY.md rows 14 and 17). Each device
#     is calibrated alone, without the layer (WDB_DISABLE=1): afr_gpuload --calibrate <target> on device A (DIR/calibrate), then on
#     device B (DIR/calibrate-b), each picked by DRI_PRIME=pci-<bdf> (Mesa's device-select layer lists that device first); the
#     run's `DIAG pci=` line must name it (another card: stop, exit 4; `unavailable`: noted in setup.txt as unconfirmed). One card
#     as both devices (no --pair): one run, B's load = A's. Every later run uses the loads (--gpu-load-a / --gpu-load-b).
#     Not under AFR: there the fenced calibration frames took about twice the card's real frame time on two RX 9070 XT (2026-11-23:
#     target 12 ms gave loads 2400/2230 with t_a_ms=12.03, but each card's frame then took 6.05 ms, the layer's own AFR_PACE
#     hr_svc_a_us=6037; without the layer 12 ms needed load 5171), so that sweep ran at 6 ms per card frame, not 12.
#     setup.txt cal_check=: device A's frame time with load_a in the first base_nolayer run, against the target (OFF: off by 15 %).
# (c) The sweep, exec=owner pattern ab, WDB_AFR_SCREEN=1, --present-mode (default immediate): afr_default first (none of the layer's
#     pacing or queue knobs set: the layer's own defaults, what "with no overrides" means; the comparison base; SMOOTH.md prints what
#     the layer chose in it), then WDB_AFR_PACE off | auto, x
#     WDB_AFR_PACE_POLICY release | image (pace auto only, and only when the layer lists the knob), x WDB_AFR_DEPTH 2 | 3, x
#     WDB_AFR_PRESENT_QUEUE app | own (when listed), --reps times each; plus device A alone without the layer and under mirror.
# --phase: instead of (c), the re-measure of rulings 51 and 59 (docs/TWO_CARD_DAY.md rows 14 and 17, docs/AFR.md 19.3 and 19.5):
#     exec=owner pattern ab, WDB_AFR_SCREEN=1, the layer's defaults otherwise, --reps times each, interleaved: afr_default,
#     afr_pace-off (WDB_AFR_PACE=off), afr_phase-half_space (WDB_AFR_PHASE=half WDB_AFR_PHASE_MODE=space: start spacing; the old
#     test name WDB_TEST_AFR_PHASE_MODE on a layer without the setting), afr_phase-half_space_pacer (the same spaced by the pacer's
#     interval, WDB_TEST_AFR_PHASE_SPACE_REF=pacer, when listed), afr_phase-half (WDB_AFR_PHASE=half), afr_pol-image_d3
#     (WDB_AFR_PACE_POLICY=image WDB_AFR_DEPTH=3, when listed); plus device A alone without the layer, A alone through the layer
#     (base_alone: WDB_AFR_PATTERN=a) and mirror with a record-only B (base_mirror), whose AFR_SCREEN lines are the one-card baseline.
#     Stops when the layer does not list WDB_AFR_PHASE. The report adds the phase columns (AFR_PACE phase_pm_p50, phase_holds,
#     phase_held_us), the judder columns (AFR_SCREEN anim_*, lat_*, start_alt_pm) and the judder verdict (ruling 59 (c)).
#     For FIFO, run it again with --present-mode fifo and a new --out, the window on the output by hand.
#     Off by default: without --phase the sweep is (c) as before.
# Every AFR run is checked after it ends: AFR_INIT state=on, B executing, and no AFR_OFF or MIRROR_B_DEGRADED line later in its log. A
#     run that fails the check is run once more (the first one is kept in DIR/rejected/); if the second fails too it is recorded as
#     invalid (runs/<config>/r<n>/invalid.txt), the sweep goes on, and SMOOTH.md marks the configuration "not valid" in the table
#     and the verdict and ranks nothing from it. The script then exits 4 after writing the report.
# (d) tools/smooth_report.py (smooth_report.py next to this script in the kit) writes DIR/SMOOTH.md.
#
# --wait-others S: on a shared machine, before every run wait up to S seconds while another test program of this user runs
# (wdb_smoke, present_probe, vkcube, xfer_probe, p2p_bench, d3d1x_*, run_chaos, run_translate; this script's own runs have ended
# by then), then start anyway (--lock still serialises the GPU); the wait is logged in waits.txt.
# Resumable: a run whose directory holds rc.txt is not run again (delete the directory to redo it). Bounded: no new run starts once
# --budget-s has passed (the report says which configurations are short); every run is under `timeout` (and `flock --lock` when given),
# killed with its process group at the end, so nothing is left behind.
set -u

here=$(cd "$(dirname "$0")" && pwd)
out=''
pair_a='' pair_b=''
target_ms=12 frames=300 reps=3 budget_s=360 per_run_s=60
width='' height='' output_name='' present_mode=immediate lock='' smoke='' layer_so='' report_only=0
smoke_extra=() no_bda_why='' wait_others=0 phase=0

die() { echo "run_smooth_pair: $*" >&2; exit 2; }
while [ $# -gt 0 ]; do
  case $1 in
    --out) out=$2; shift 2 ;;
    --pair) [ $# -ge 3 ] || die "--pair needs <A bdf> <B bdf>"; pair_a=$2; pair_b=$3; shift 3 ;;
    --target-ms) target_ms=$2; shift 2 ;;
    --frames) frames=$2; shift 2 ;;
    --reps) reps=$2; shift 2 ;;
    --budget-s) budget_s=$2; shift 2 ;;
    --per-run-s) per_run_s=$2; shift 2 ;;
    --width) width=$2; shift 2 ;;
    --height) height=$2; shift 2 ;;
    --output) output_name=$2; shift 2 ;;
    --present-mode) present_mode=$2; shift 2 ;;
    --lock) lock=$2; shift 2 ;;
    --smoke) smoke=$2; shift 2 ;;
    --layer-so) layer_so=$2; shift 2 ;;
    --report-only) report_only=1; shift ;;
    --phase) phase=1; shift ;;
    --no-bda) smoke_extra=(--no-bda); no_bda_why=option; shift ;;
    --wait-others) wait_others=$2; shift 2 ;;
    -h | --help) sed -n '2,48p' "$0"; exit 0 ;;
    *) die "unknown option '$1' (--help)" ;;
  esac
done
case $present_mode in immediate | mailbox | fifo) ;; *) die "--present-mode must be immediate, mailbox or fifo" ;; esac
for n in "$frames" "$reps" "$budget_s" "$per_run_s" "$wait_others"; do
  case $n in '' | *[!0-9]*) die "--frames, --reps, --budget-s and --per-run-s take whole numbers" ;; esac
done

# The kit (bin/wdb_smoke, lib/, smooth_report.py beside this script) or the source tree (build/, tools/).
[ -n "$smoke" ] || for c in "$here/bin/wdb_smoke" "$here/../build/tools/wdb_smoke/wdb_smoke"; do [ -x "$c" ] && { smoke=$c; break; }; done
[ -n "$layer_so" ] || for c in "$here/lib/libVkLayer_wdb_afr.so" "$here/../build/libVkLayer_wdb_afr.so"; do [ -f "$c" ] && { layer_so=$c; break; }; done
report=''
for c in "$here/smooth_report.py" "$here/../tools/smooth_report.py"; do [ -f "$c" ] && { report=$c; break; }; done
[ -n "$report" ] || die "smooth_report.py not found next to the script or in ../tools"
[ -n "$out" ] || out=$PWD/smooth-$(date -u +%Y%m%dT%H%M%SZ)
mkdir -p "$out" || die "cannot create $out"
out=$(cd "$out" && pwd)

if [ "$report_only" = 1 ]; then
  python3 "$report" "$out" && echo "report: $out/SMOOTH.md"
  exit $?
fi
[ -n "$smoke" ] && [ -x "$smoke" ] || die "wdb_smoke not found (--smoke)"
[ -n "$layer_so" ] && [ -f "$layer_so" ] || die "libVkLayer_wdb_afr.so not found (--layer-so)"
layer_so=$(cd "$(dirname "$layer_so")" && pwd)/$(basename "$layer_so")

# The layer through a private manifest directory only: VK_IMPLICIT_LAYER_PATH and an empty XDG_DATA_HOME, so an installed kit's
# layer of the same name is not loaded (each run's log names the library it came from: layer_lib.txt).
mdir=$out/manifest
mkdir -p "$mdir" "$out/xdg"
cat >"$mdir/VkLayer_wdb_afr.json" <<JSON
{
  "file_format_version": "1.2.1",
  "layer": {
    "name": "VK_LAYER_WDB_afr",
    "type": "GLOBAL",
    "library_path": "$layer_so",
    "api_version": "1.4.300",
    "implementation_version": "1",
    "description": "WDB layer under test (run_smooth_pair.sh)",
    "functions": { "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion" },
    "enable_environment": { "WDB_ENABLE": "1" },
    "disable_environment": { "WDB_DISABLE": "1" }
  }
}
JSON

# The window size: --width/--height, else --output's mode, else 2560x1440. Never xrandr's "current" (the whole X screen).
if [ -n "$output_name" ]; then
  res=$(xrandr --query 2>/dev/null | awk -v o="$output_name" '$1 == o && $2 == "connected" {
      for (i = 3; i <= NF; i++) if ($i ~ /^[0-9]+x[0-9]+\+[0-9]+\+[0-9]+$/) { split($i, a, /[x+]/); print a[1], a[2]; exit } }')
  [ -n "$res" ] || die "--output $output_name: xrandr lists no connected output of that name with a mode (xrandr --query)"
  [ -n "$width" ] || width=${res% *}
  [ -n "$height" ] || height=${res#* }
fi
[ -n "$width" ] || width=2560
[ -n "$height" ] || height=1440

t_start=$(date +%s)
# run <dir> <env...> -- <args...>: one wdb_smoke afr_gpuload run (skipped when <dir>/rc.txt exists or the budget is spent).
run() {
  local d=$1; shift
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  [ -f "$d/rc.txt" ] && return 0
  if [ $(($(date +%s) - t_start)) -ge "$budget_s" ]; then
    echo "  skipped (budget ${budget_s}s spent): ${d#"$out"/}"
    return 1
  fi
  mkdir -p "$d"
  if [ "$wait_others" -gt 0 ]; then
    local w0 w=0 others
    w0=$(date +%s)
    # Not this script (its own command line names wdb_smoke through --smoke), nor anything else run_smooth_pair.sh started.
    while others=$(pgrep -a -u "$(id -u)" -f 'wdb_smoke|present_probe|vkcube|xfer_probe|p2p_bench|d3d1[12]_|run_chaos|run_translate' |
      grep -v run_smooth_pair | awk '{print $1}' | tr '\n' ' ') &&
      [ -n "$others" ] && [ "$w" -lt "$wait_others" ]; do
      sleep 5
      w=$(($(date +%s) - w0))
    done
    [ "$w" -gt 0 ] && echo "$(date -u +%H:%M:%S) ${d#"$out"/} waited ${w}s for: $others" >>"$out/waits.txt"
  fi
  local pre=()
  [ -n "$lock" ] && pre=(flock "$lock")
  local cmd=("${pre[@]}" timeout -k 5 "$per_run_s" env -u WDB_CONFIG VK_IMPLICIT_LAYER_PATH="$mdir" XDG_DATA_HOME="$out/xdg" WDB_LOG="$d/wdb.log"
    "${envs[@]}" "$smoke" --scenario afr_gpuload --out "$d" --windowed --no-fork --width "$width" --height "$height" --frames "$frames"
    --present-mode "$present_mode" "${smoke_extra[@]}" "$@")
  printf '%q ' "${cmd[@]}" >"$d/cmd.txt"
  echo >>"$d/cmd.txt"
  # Its own process group, so a timeout or ^C takes every child with it.
  setsid "${cmd[@]}" >"$d/stdout.txt" 2>"$d/stderr.txt" &
  local pid=$!
  # shellcheck disable=SC2064
  trap "kill -TERM -- -$pid 2>/dev/null; exit 130" INT TERM
  wait "$pid"
  local rc=$?
  trap - INT TERM
  kill -KILL -- "-$pid" 2>/dev/null
  echo "$rc" >"$d/rc.txt"
  # The log's header names the manifest directory the loader was given (the only implicit-layer path it searched).
  grep -o 'header: env VK_IMPLICIT_LAYER_PATH=.*' "$d/wdb.log" 2>/dev/null | head -1 >"$d/layer_lib.txt"
  echo "  rc=$rc ${d#"$out"/} ($(grep -o 'AFR_GPULOAD .*app_ft_us_p50=[0-9]*' "$d/stdout.txt" | grep -o 'app_ft_us_p50=[0-9]*' || echo no result))"
  return 0
}

# (a) the pair
pair_env=()
pair_kind=same_device
if [ -z "$pair_a" ]; then
  pair_env=(WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full)  # B executes (the default on one card is record_only: AFR off)
  [ -n "${WDB_GPU_A:-}" ] && pair_env+=(WDB_GPU_A="$WDB_GPU_A")
else
  ida=$(lspci -n -s "$pair_a" 2>/dev/null | awk '{print $3}')
  idb=$(lspci -n -s "$pair_b" 2>/dev/null | awk '{print $3}')
  [ -n "$ida" ] && [ -n "$idb" ] || die "--pair: lspci knows no device $pair_a or $pair_b"
  pair_env=(WDB_GPU_A="$pair_a" WDB_GPU_B="$pair_b")
  if [ "$ida" = "$idb" ]; then
    pair_kind=identical
  else
    pair_kind=mismatched
  fi
fi

# afr_on <dir>: the run's log shows alternate frames on: AFR on at device creation and B executing (not record-only).
afr_on() {
  grep -q 'AFR_INIT .*state=on' "$1/wdb.log" 2>/dev/null || return 1
  # Alternate frames that went off later (AFR_OFF) or a B that degraded (MIRROR_B_DEGRADED) are not alternate frames.
  ! grep -q -e 'AFR_OFF ' -e 'MIRROR_B_DEGRADED ' "$1/wdb.log" 2>/dev/null || return 1
  # MIRROR_TOPOLOGY can be written more than once (device creation, then the final line): the last one counts.
  [ "$(grep -o 'MIRROR_TOPOLOGY .*' "$1/wdb.log" 2>/dev/null | grep -o ' b_exec=[a-z_-]*' | tail -1)" = " b_exec=full" ]
}
afr_why() {
  local later
  later=$(grep -m1 -o -e 'AFR_OFF .*' -e 'MIRROR_B_DEGRADED .*' "$1/wdb.log" 2>/dev/null | head -1 | cut -c1-160)
  [ -z "$later" ] || { printf 'later: %s' "$later"; return; }
  printf '%s; %s' "$(grep -o 'AFR_INIT .*reason=[a-z_]*' "$1/wdb.log" 2>/dev/null | head -1 | grep -oE 'state=[a-z]+ reason=[a-z_]+' || echo 'no AFR_INIT')" \
    "$(grep -o 'MIRROR_TOPOLOGY .*' "$1/wdb.log" 2>/dev/null | grep -o 'b_exec=[a-z_-]*' | tail -1 || echo 'no MIRROR_TOPOLOGY')"
}

# The layer's knob list, from one short run's log ("config: WDB_X=... (src)").
probe=$out/probe
run "$probe" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "${pair_env[@]}" -- --gpu-load 16 --frames 20 >/dev/null
knobs=$(sed -n 's/.*config: \(WDB_[A-Z0-9_]*\)=.*/\1/p' "$probe/wdb.log" 2>/dev/null | sort -u)
has() { printf '%s\n' "$knobs" | grep -qx "$1"; }
[ -n "$knobs" ] || die "the layer wrote no knob list to $probe/wdb.log (is it loaded? see $probe/stderr.txt)"
if [ "$pair_kind" = mismatched ]; then
  has WDB_TEST_CHAOS || { echo "run_smooth_pair: $pair_a ($ida) and $pair_b ($idb) are not identical cards and this layer has no WDB_TEST_CHAOS: it cannot run the pair" >&2; exit 3; }
  pair_env+=(WDB_TEST_CHAOS=1)
  # Rerun the probe as the real pair so its log shows whether B came up.
  rm -rf "$probe"
  run "$probe" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "${pair_env[@]}" -- --gpu-load 16 --frames 20 >/dev/null
  if ! afr_on "$probe" && [ ${#smoke_extra[@]} -eq 0 ] && "$smoke" --help 2>&1 | grep -q -- '--no-bda'; then
    echo "run_smooth_pair: the probe gave no alternate frames ($(afr_why "$probe")); trying once with wdb_smoke --no-bda" >&2
    mv "$probe" "$probe-bda"
    smoke_extra=(--no-bda)
    no_bda_why="probe: $(afr_why "$probe-bda")"
    run "$probe" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab "${pair_env[@]}" -- --gpu-load 16 --frames 20 >/dev/null
  fi
fi
if [ "$phase" = 1 ] && ! has WDB_AFR_PHASE; then
  echo "run_smooth_pair: --phase: this layer does not list WDB_AFR_PHASE (ruling 51): it has no phase offset to measure" >&2
  exit 3
fi
afr_on "$probe" || { echo "run_smooth_pair: STOP: alternate frames are not on in the probe run ($(afr_why "$probe"); ${smoke_extra[*]:-with bufferDeviceAddress}); see $probe/wdb.log" >&2; exit 4; }
policies=(-)
has WDB_AFR_PACE_POLICY && policies=(release image)
queues=(-)
has WDB_AFR_PRESENT_QUEUE && queues=(app own)
{
  echo "pair_kind=$pair_kind"
  echo "pair_env=${pair_env[*]}"
  echo "pair_a=$pair_a pair_b=$pair_b"
  echo "width=$width height=$height present_mode=$present_mode frames=$frames reps=$reps target_ms=$target_ms"
  echo "layer_so=$layer_so"
  echo "smoke_extra=${smoke_extra[*]:-none}${no_bda_why:+ (why: $no_bda_why)}"
  echo "sweep=$([ "$phase" = 1 ] && echo phase || echo pace)"
  echo "policy_knob=$(has WDB_AFR_PACE_POLICY && echo yes || echo no) present_queue_knob=$(has WDB_AFR_PRESENT_QUEUE && echo yes || echo no) chaos_knob=$(has WDB_TEST_CHAOS && echo yes || echo no)"
} >"$out/setup.txt"
echo "pair: $pair_kind (${pair_env[*]}); ${width}x$height $present_mode; policies: ${policies[*]}; present queues: ${queues[*]}"

# (b) calibration: each device alone, no layer (the header, (b)). dri_prime <bdf>: Mesa's DRI_PRIME form of a PCI address.
dri_prime() { local b=${1//:/_}; printf 'DRI_PRIME=pci-%s' "${b//./_}"; }
# cal_one <dir> <bdf|->: calibrate one device without the layer; prints its load (or nothing). Exit 4 when it ran on another card.
cal_one() {
  local d=$1 bdf=$2 sel=() got
  [ "$bdf" = - ] || sel=("$(dri_prime "$bdf")")
  run "$d" WDB_DISABLE=1 ${sel[@]+"${sel[@]}"} -- --calibrate "$target_ms" --frames 60 >/dev/null
  got=$(grep -m1 -o '^DIAG pci=[^ ]*' "$d/stdout.txt" 2>/dev/null | cut -d= -f2)
  if [ "$bdf" != - ] && [ -n "$got" ] && [ "$got" != unavailable ] && [ "$got" != "$bdf" ]; then
    echo "run_smooth_pair: STOP: the calibration of $bdf ran on $got ($(dri_prime "$bdf") was not honoured: no Mesa device-select layer?); see $d/stdout.txt" >&2
    exit 4
  fi
  [ "$bdf" = - ] || [ "$got" = "$bdf" ] || echo "cal_unconfirmed_${d##*/}=$bdf (DIAG pci=${got:-none})" >>"$out/setup.txt"
  grep -o 'AFR_GPULOAD .*' "$d/stdout.txt" 2>/dev/null | grep -o ' load_a=[0-9]*' | head -1 | cut -d= -f2
}
cal=$out/calibrate
sel_a=- sel_b=-
[ -z "$pair_a" ] || { sel_a=$pair_a; sel_b=$pair_b; }
[ -n "$pair_a" ] || [ -z "${WDB_GPU_A:-}" ] || sel_a=$WDB_GPU_A
la=$(cal_one "$cal" "$sel_a") || exit $?
[ -n "$la" ] || die "calibration gave no load for device A (see $cal/stdout.txt, $cal/stderr.txt)"
if [ -n "$pair_a" ]; then
  lb=$(cal_one "$out/calibrate-b" "$sel_b") || exit $?
  [ -n "$lb" ] || die "calibration gave no load for device B (see $out/calibrate-b/stdout.txt, $out/calibrate-b/stderr.txt)"
else
  lb=$la  # one card as both devices
fi
echo "loads: a=$la b=$lb (target ${target_ms} ms of GPU work per frame on one card alone, calibrated without the layer)"
echo "load_a=$la load_b=$lb cal=nolayer_per_device" >>"$out/setup.txt"
# cal_check: device A's frame time with load_a in the first base_nolayer run (no layer, one card) against the target.
cal_checked=0
cal_check() {
  [ "$cal_checked" = 0 ] || return 0
  local p
  p=$(grep -o 'AFR_GPULOAD .*' "$out/runs/base_nolayer/r1/stdout.txt" 2>/dev/null | grep -o ' app_ft_us_p50=[0-9]*' | head -1 | cut -d= -f2)
  [ -n "$p" ] || return 0
  cal_checked=1
  awk -v p="$p" -v t="$target_ms" 'BEGIN { r = p / 1000 / t
    printf "cal_check=%s base_nolayer_ft_ms=%.2f target_ms=%s ratio=%.2f\n", (r > 0.85 && r < 1.15 ? "ok" : "OFF"), p / 1000, t, r }' >>"$out/setup.txt"
  if grep -q '^cal_check=OFF' "$out/setup.txt"; then
    echo "run_smooth_pair: WARNING: device A alone took $(grep -o 'base_nolayer_ft_ms=[0-9.]*' "$out/setup.txt" | cut -d= -f2) ms per frame with load_a=$la, not about ${target_ms} ms (setup.txt cal_check)" >&2
  fi
  return 0
}
nolayer_sel=()
[ -z "$pair_a" ] || nolayer_sel=("$(dri_prime "$pair_a")")

# run_afr <config> <rep> <env...> -- <args...>: run() for an AFR configuration. A run that completed (rc 0) must have had alternate
# frames on for its whole log (afr_on: AFR_INIT state=on, B executing, no AFR_OFF or MIRROR_B_DEGRADED). Else it is rejected (kept in
# rejected/), run once more, and when that fails too recorded as invalid (invalid.txt: smooth_report.py does not rank it).
n_invalid=0
run_afr() {
  local name=$1 r=$2; shift 2
  local d=$out/runs/$name/r$r
  [ -f "$d/invalid.txt" ] && { n_invalid=$((n_invalid + 1)); return 0; }
  run "$d" "$@" || return 0
  if [ -f "$d/wdb.log" ] && [ "$(cat "$d/rc.txt" 2>/dev/null)" = 0 ] && ! afr_on "$d"; then
    echo "  REJECTED $name/r$r: alternate frames not on for the whole run ($(afr_why "$d")); running it once more" >&2
    mkdir -p "$out/rejected"
    rm -rf "$out/rejected/$name-r$r-try1"
    mv "$d" "$out/rejected/$name-r$r-try1"
    run "$d" "$@" || return 0
    if [ -f "$d/wdb.log" ] && [ "$(cat "$d/rc.txt" 2>/dev/null)" = 0 ] && ! afr_on "$d"; then
      afr_why "$d" >"$d/invalid.txt"
      echo >>"$d/invalid.txt"
      n_invalid=$((n_invalid + 1))
      echo "  INVALID $name/r$r: rejected twice ($(afr_why "$d")); recorded as invalid" >&2
    fi
  fi
  return 0
}

# (c) the sweep, rep-major so a spent budget leaves every configuration with the same number of runs
loads=(--gpu-load-a "$la" --gpu-load-b "$lb")
if [ "$phase" = 1 ]; then
  # Ruling 51's re-measure, in the order of docs/TWO_CARD_DAY.md: start spacing against the default, then half.
  base=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_SCREEN=1)
  # Ruling 59: start spacing's setting is WDB_AFR_PHASE_MODE; an older layer knows only its test name.
  mode_knob=WDB_TEST_AFR_PHASE_MODE
  has WDB_AFR_PHASE_MODE && mode_knob=WDB_AFR_PHASE_MODE
  names="afr_default afr_pace-off afr_phase-half_space"
  has WDB_TEST_AFR_PHASE_SPACE_REF && names="$names afr_phase-half_space_pacer"
  names="$names afr_phase-half"
  has WDB_AFR_PACE_POLICY && names="$names afr_pol-image_d3"
  for r in $(seq 1 "$reps"); do
    run "$out/runs/base_nolayer/r$r" WDB_DISABLE=1 ${nolayer_sel[@]+"${nolayer_sel[@]}"} -- --gpu-load-a "$la" --gpu-load-b "$la"
    cal_check
    # Ruling 59's baselines with the same instrument: device A alone through the layer (afr, pattern a: every frame A's), and mirror
    # mode with a record-only B (A renders and presents every frame). Their AFR_SCREEN lines carry the judder fields.
    run "$out/runs/base_alone/r$r" "${base[@]}" "${pair_env[@]}" WDB_AFR_PATTERN=a -- "${loads[@]}"
    run "$out/runs/base_mirror/r$r" WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_SCREEN=1 "${pair_env[@]}" WDB_TEST_B_EXEC=record_only -- "${loads[@]}"
    for name in $names; do
      case $name in
        afr_default) e=() ;;
        afr_pace-off) e=(WDB_AFR_PACE=off) ;;
        afr_phase-half_space) e=(WDB_AFR_PHASE=half "$mode_knob=space") ;;
        afr_phase-half_space_pacer) e=(WDB_AFR_PHASE=half "$mode_knob=space" WDB_TEST_AFR_PHASE_SPACE_REF=pacer) ;;
        afr_phase-half) e=(WDB_AFR_PHASE=half) ;;
        afr_pol-image_d3) e=(WDB_AFR_PACE_POLICY=image WDB_AFR_DEPTH=3) ;;
      esac
      run_afr "$name" "$r" "${base[@]}" "${e[@]}" "${pair_env[@]}" -- "${loads[@]}"
    done
  done
  python3 "$report" "$out" || die "smooth_report.py failed"
  echo "report: $out/SMOOTH.md ($(($(date +%s) - t_start)) s)"
  [ "$n_invalid" -eq 0 ] || { echo "run_smooth_pair: $n_invalid run(s) recorded as invalid (alternate frames off): SMOOTH.md marks them; fix the cause and run again" >&2; exit 4; }
  exit 0
fi
for r in $(seq 1 "$reps"); do
  run "$out/runs/base_nolayer/r$r" WDB_DISABLE=1 ${nolayer_sel[@]+"${nolayer_sel[@]}"} -- --gpu-load-a "$la" --gpu-load-b "$la"
  cal_check
  run "$out/runs/base_mirror/r$r" WDB_ENABLE=1 WDB_MODE=mirror WDB_AFR_SCREEN=1 "${pair_env[@]}" -- --gpu-load-a "$la" --gpu-load-b "$la"
  # The layer without overrides: none of its pacing or queue knobs set (not WDB_AFR_PACE, _PACE_POLICY, _DEPTH, _PRESENT_QUEUE).
  run_afr afr_default "$r" WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_SCREEN=1 "${pair_env[@]}" -- "${loads[@]}"
  for pace in off auto; do
    for pol in "${policies[@]}"; do
      [ "$pace" = off ] && [ "$pol" = image ] && continue  # the policy acts only on held frames
      for depth in 2 3; do
        for q in "${queues[@]}"; do
          e=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_SCREEN=1 WDB_AFR_PACE="$pace" WDB_AFR_DEPTH="$depth")
          name=afr_pace-${pace}_d$depth
          [ "$pol" != - ] && [ "$pace" = auto ] && { e+=(WDB_AFR_PACE_POLICY="$pol"); name=afr_pace-${pace}_pol-${pol}_d$depth; }
          [ "$q" != - ] && { e+=(WDB_AFR_PRESENT_QUEUE="$q"); name=${name}_q-$q; }
          run_afr "$name" "$r" "${e[@]}" "${pair_env[@]}" -- "${loads[@]}"
        done
      done
    done
  done
done

# (d) the report
python3 "$report" "$out" || die "smooth_report.py failed"
echo "report: $out/SMOOTH.md ($(($(date +%s) - t_start)) s)"
[ "$n_invalid" -eq 0 ] || { echo "run_smooth_pair: $n_invalid run(s) recorded as invalid (alternate frames off): SMOOTH.md marks them; fix the cause and run again" >&2; exit 4; }
