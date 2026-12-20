#!/usr/bin/env bash
# run_tune.sh: ONE command that measures the layer's knobs on the machine at hand and writes TUNE.md with a recommended
# configuration and the evidence. Shipped in the kit (scripts/package.sh); needs the kit's bin/wdb_smoke, kit_gpus.sh next to this
# script, tune_report.py, python3, and the layer installed (install.sh) or reachable through VK_IMPLICIT_LAYER_PATH.
#
#   ./run_tune.sh                       # detect the pair, calibrate, sweep, report (about 15 minutes)
#   ./run_tune.sh --budget-min 5        # total time budget (runs that would start after it are listed as not measured)
#   ./run_tune.sh --out DIR             # rerun with the same DIR to resume after an interruption (finished runs are kept)
#   ./run_tune.sh --mismatched          # allow a mismatched pair (e.g. a dGPU plus the iGPU): sets the chaos-mode knobs
#   ./run_tune.sh --lock FILE           # take flock FILE around every single GPU run (shared test machines)
#   ./run_tune.sh --bin DIR --width W --height H --reps N --seconds S
#   ./run_tune.sh --cadence release    # judge the release cadence (auto: screen, else image, else release); report-only
#
# Pair modes: one discrete card -> "rehearsal" (WDB_TEST_SAME_DEVICE=1: one card plays both devices; speed-ups mean nothing);
# two matching discrete cards -> "pair" (the real thing); anything else -> refused unless --mismatched (WDB_TEST_CHAOS=1 with
# WDB_GPU_A / WDB_GPU_B, docs/CHAOS_EXEC.md; skipped with a reason when the layer does not list WDB_TEST_CHAOS).
# Every run is a wdb_smoke scenario under `timeout`, in its own session, killed with its group on exit: nothing is left behind.
set -u
here=$(cd "$(dirname "$0")" && pwd)
bin=$here/bin
out=""
budget_min=15
mismatched=0
lock=""
width=""
height=""
reps=3
seconds=4
max_reps=5
cadence=auto
while [ $# -gt 0 ]; do
  case $1 in
    --out) out=$2; shift ;;
    --budget-min) budget_min=$2; shift ;;
    --mismatched) mismatched=1 ;;
    --lock) lock=$2; shift ;;
    --bin) bin=$2; shift ;;
    --width) width=$2; shift ;;
    --height) height=$2; shift ;;
    --reps) reps=$2; shift ;;
    --seconds) seconds=$2; shift ;;
    --cadence) cadence=$2; shift ;;
    -h | --help) sed -n '2,17p' "$0"; exit 0 ;;
    *) echo "run_tune: unknown option $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done
case $budget_min$reps$seconds in *[!0-9]*) echo "run_tune: --budget-min, --reps and --seconds take whole numbers" >&2; exit 2 ;; esac

report=$here/tune_report.py
[ -f "$report" ] || report=$here/../tools/tune_report.py
[ -f "$report" ] || { echo "run_tune: tune_report.py not found next to the script" >&2; exit 1; }
[ -x "$bin/wdb_smoke" ] || { echo "run_tune: $bin/wdb_smoke missing (pass --bin DIR)" >&2; exit 1; }
kitgpus=$here/kit_gpus.sh
[ -f "$kitgpus" ] || { echo "run_tune: kit_gpus.sh missing next to the script" >&2; exit 1; }
# shellcheck source=kit_gpus.sh
. "$kitgpus"
kit_init_min_vram

[ -n "$out" ] || out=$PWD/tune-$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
mkdir -p "$out/runs" || { echo "run_tune: cannot create $out" >&2; exit 1; }
out=$(cd "$out" && pwd)
started=$(date +%s)
deadline=$((started + budget_min * 60))
echo "run_tune: output $out (rerun with --out $out to resume); budget ${budget_min} min"

# ---- process hygiene -------------------------------------------------------------------------------------------------------
child=""
cleanup() {
  if [ -n "$child" ]; then kill -TERM -- "-$child" 2>/dev/null; sleep 1; kill -KILL -- "-$child" 2>/dev/null; fi
  child=""
}
trap 'cleanup; echo "run_tune: interrupted; rerun with --out $out to resume" >&2; exit 130' INT TERM
trap cleanup EXIT

# run_one <dir> <timeout s> <env words...> -- <wdb_smoke args...>: one GPU run, in its own session (setsid), under the lock when
# one is given; writes env.txt, stdout.txt, stderr.txt and done.
run_one() {
  local d=$1 t=$2 envw=() rc
  shift 2
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envw+=("$1"); shift; done
  shift
  mkdir -p "$d"
  rm -f "$d"/layer-*.log "$d"/wdb_smoke-*.log "$d/done"
  printf '%s\n' "${base_env[@]}" "${envw[@]}" > "$d/env.txt"
  local pre=()
  [ -z "$lock" ] || pre=(flock "$lock")
  setsid "${pre[@]}" env "${base_env[@]}" "${envw[@]}" WDB_LOG_DIR="$d" WDB_LOG_LEVEL=info \
    timeout -k 5 "$t" "$bin/wdb_smoke" --out "$d" --timeout "$t" --global-timeout "$((t + 5))" --windowed "$@" \
    > "$d/stdout.txt" 2> "$d/stderr.txt" &
  child=$!
  wait "$child"
  rc=$?
  child=""
  echo "$rc" > "$d/done"
  return "$rc"
}

# ---- the pair --------------------------------------------------------------------------------------------------------------
devs=$(display_devices)
ndisc=$(count_gpus)
gpus_txt=$(printf '%s\n' "$devs" | awk 'NF {printf "%s%s %s %s %s", sep, $1, $6, $7, $2; sep = "; "}')
mixed=$(kit_pair_check)
base_env=(DISABLE_MANGOHUD=1)
gpu_a=${WDB_GPU_A:-$(gpu_a_bdf)}
: > "$out/warnings.txt"
if [ "$mismatched" = 1 ]; then
  pair_mode=mismatched
  gpu_b=${WDB_GPU_B:-$(printf '%s\n' "$devs" | awk -v a="$gpu_a" 'NF && $1 != a {print $1; exit}')}
  [ -n "$gpu_a" ] && [ -n "$gpu_b" ] || { echo "run_tune: --mismatched needs two display devices (found: $gpus_txt)" >&2; exit 1; }
  base_env+=(WDB_TEST_CHAOS=1 "WDB_GPU_A=$gpu_a" "WDB_GPU_B=$gpu_b")
  pair_label="A=$gpu_a B=$gpu_b, chaos mode"
elif [ "$ndisc" -ge 2 ] && [ -z "$mixed" ]; then
  pair_mode=pair
  base_env+=("WDB_GPU_A=$gpu_a")
  pair_label="two matching discrete cards, A=$gpu_a"
elif [ "$ndisc" -ge 2 ]; then
  echo "run_tune: $mixed. Use --mismatched to measure cadence and correctness only." >&2
  exit 1
elif [ "$ndisc" -eq 1 ]; then
  pair_mode=rehearsal
  base_env+=(WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full)
  [ -z "$gpu_a" ] || base_env+=("WDB_GPU_A=$gpu_a")
  pair_label="ONE card plays both devices: speed-ups mean nothing"
else
  echo "run_tune: no discrete GPU found ($gpus_txt)" >&2
  exit 1
fi
echo "run_tune: pair mode $pair_mode ($pair_label); GPUs: $gpus_txt"

# ---- resolution ------------------------------------------------------------------------------------------------------------
if [ -z "$width" ] || [ -z "$height" ]; then
  res=$(xrandr --current 2>/dev/null | awk '/\*/ {print $1; exit}')
  case $res in [0-9]*x[0-9]*) width=${width:-${res%x*}}; height=${height:-${res#*x}} ;; *) width=${width:-1920}; height=${height:-1080}
    echo "display resolution unknown (no xrandr): 1920x1080 used" >> "$out/warnings.txt" ;; esac
fi
echo "run_tune: ${width}x${height}"

# ---- the layer's knob list -------------------------------------------------------------------------------------------------
if [ ! -s "$out/knobs.txt" ]; then
  run_one "$out/probe" 60 WDB_ENABLE=1 WDB_MODE=afr -- --scenario afr_gpuload --frames 30 --gpu-load 10 --width "$width" --height "$height"
  python3 "$report" knobs "$out/probe" > "$out/knobs.txt"
fi
[ -s "$out/knobs.txt" ] || { echo "run_tune: the layer wrote no config: lines (not installed? see $out/probe)" >&2; exit 1; }
knows() { grep -qx "$1" "$out/knobs.txt"; }
# which layer: the private manifest directory when one is set (the log's env header shows it), else the installed one
layer_ver=$(grep -h -m1 -oE 'header: env VK_IMPLICIT_LAYER_PATH=[^ ]+' "$out/probe"/layer-*.log 2>/dev/null | head -1)
layer_ver=${layer_ver#header: env }
[ -n "$layer_ver" ] || layer_ver="installed (implicit_layer.d)"
if [ "$pair_mode" = mismatched ] && ! knows WDB_TEST_CHAOS; then
  echo "run_tune: this layer does not know WDB_TEST_CHAOS (mismatched pairs need the chaos-exec layer); nothing measured" >&2
  echo "mismatched pair: skipped, the layer lists no WDB_TEST_CHAOS" >> "$out/warnings.txt"
  exit 1
fi

# ---- workloads -------------------------------------------------------------------------------------------------------------
scen=$("$bin/wdb_smoke" --list 2>/dev/null | awk '{print $1}')
: > "$out/skipped.txt"
fps_of() { python3 "$report" metrics "$1" | python3 -c 'import json,sys; print(int(json.load(sys.stdin).get("fps") or 0))'; }
# Calibration (baseline, no layer): fps is close to inverse in --gpu-load; one probe, then one correction per target.
if [ ! -s "$out/calib.txt" ]; then
  run_one "$out/calib/p0" 60 WDB_ENABLE=0 -- --scenario afr_gpuload --frames 180 --gpu-load 2000 --width "$width" --height "$height"
  f0=$(fps_of "$out/calib/p0")
  [ "$f0" -gt 0 ] || { echo "run_tune: calibration failed (see $out/calib/p0)" >&2; exit 1; }
  : > "$out/calib.tmp"
  for target in 60 120 200; do
    load=$((2000 * f0 / target))
    [ "$load" -ge 1 ] || load=1
    run_one "$out/calib/t$target" 60 WDB_ENABLE=0 -- --scenario afr_gpuload --frames $((target * 2)) --gpu-load "$load" --width "$width" --height "$height"
    f=$(fps_of "$out/calib/t$target")
    [ "$f" -gt 0 ] && load=$((load * f / target))
    [ "$load" -ge 1 ] || load=1
    echo "gpuload$target $load" >> "$out/calib.tmp"
  done
  mv "$out/calib.tmp" "$out/calib.txt"
fi
wls=()
while read -r name load; do wls+=("$name:afr_gpuload:$load"); done < "$out/calib.txt"
if printf '%s\n' "$scen" | grep -qx afr_gamelike; then
  wls+=("gamelike:afr_gamelike:0")
else
  echo "afr_gamelike: this wdb_smoke has no such scenario" >> "$out/skipped.txt"
fi
echo "run_tune: workloads ${wls[*]}"

{
  echo "pair_mode=$pair_mode"; echo "pair_label=$pair_label"; echo "gpus=$gpus_txt"; echo "resolution=${width}x${height}"
  echo "budget_s=$((budget_min * 60))"; echo "layer=${layer_ver:-unknown}"
} > "$out/meta.txt"

# run_cfg <name> <env words...>: every workload, $reps reps (more, up to $max_reps, while the spread is too wide)
over_budget() { [ "$(date +%s)" -ge "$deadline" ]; }
run_cfg() {
  local name=$1 wl wname wscen wload r frames args
  shift
  for wl in "${wls[@]}"; do
    IFS=: read -r wname wscen wload <<< "$wl"
    frames=$((120 * seconds))
    case ${wname#gpuload} in *[!0-9]* | '') ;; *) frames=$((${wname#gpuload} * seconds)) ;; esac
    args=(--scenario "$wscen" --frames "$frames" --width "$width" --height "$height")
    [ "$wscen" != afr_gpuload ] || args+=(--gpu-load "$wload")
    r=1
    while [ "$r" -le "$max_reps" ]; do
      if [ "$r" -gt "$reps" ] && python3 "$report" spread "$out/runs/$name/$wname"; then break; fi
      if [ ! -f "$out/runs/$name/$wname/rep$r/done" ]; then
        over_budget && return 1
        echo "  $name / $wname / rep$r"
        run_one "$out/runs/$name/$wname/rep$r" $((seconds * 4 + 30)) "$@" -- "${args[@]}"
      fi
      r=$((r + 1))
    done
  done
  return 0
}

stopped=0
while read -r name factor envs; do
  [ "$stopped" = 0 ] || break
  if [ "$factor" != - ] && ! knows "$factor"; then
    grep -q "^$name:" "$out/skipped.txt" || echo "$name: the layer does not list $factor" >> "$out/skipped.txt"
    continue
  fi
  echo "run_tune: $name ($envs)"
  # shellcheck disable=SC2086  # envs is a list of NAME=value words without spaces
  run_cfg "$name" $envs || stopped=1
done < <(python3 "$report" configs)

if [ "$stopped" = 0 ]; then
  cmb=$(python3 "$report" combo "$out" --cadence "$cadence")
  if [ -n "$cmb" ]; then
    mkdir -p "$out/runs/combo"
    printf '%s\n' $cmb > "$out/runs/combo/env.txt"
    echo "run_tune: combo ($cmb)"
    # shellcheck disable=SC2086
    run_cfg combo $cmb || stopped=1
  else
    echo "combo: no factor beat the plain afr row" >> "$out/skipped.txt"
  fi
fi
[ "$stopped" = 0 ] || echo "the time budget ran out before the sweep finished (rerun with --out $out to continue)" >> "$out/warnings.txt"
[ "$pair_mode" != rehearsal ] || echo "same-device rehearsal: one card plays both devices; speed-up figures mean nothing" >> "$out/warnings.txt"
[ "$pair_mode" != mismatched ] || echo "mismatched pair: only cadence and correctness mean anything" >> "$out/warnings.txt"
echo "used_s=$(( $(date +%s) - started ))" >> "$out/meta.txt"
python3 "$report" report "$out" --cadence "$cadence"
echo "run_tune: wrote $out/TUNE.md"
