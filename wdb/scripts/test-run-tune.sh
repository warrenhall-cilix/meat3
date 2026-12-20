#!/usr/bin/env bash
# run_tune.sh end to end without a GPU: a fake sysfs tree (WDB_SYSFS_ROOT, one RTX 5080 plus an AMD iGPU) and a stand-in
# wdb_smoke that writes the lines the real one and the layer write (AFR_GPULOAD, SMOKE, config:, AFR_PACE, AFR_LAT, AFR_STATS,
# MIRROR_STATS). Checks: rehearsal mode is chosen and labelled, calibration lands the three loads, unknown knobs are skipped,
# an interrupted run resumes without redoing finished runs, --mismatched refuses a layer without WDB_TEST_CHAOS, TUNE.md carries
# the recommendation, the env line and the meat3 command. Run: scripts/test-run-tune.sh (Linux: needs setsid and timeout).
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
command -v setsid > /dev/null && command -v timeout > /dev/null || { echo "skip: needs setsid and timeout (Linux)"; exit 0; }
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; fail=1; fi; }
has() { if grep -q -- "$2" "$3"; then echo "ok   $1"; else echo "FAIL $1: no '$2' in $3"; fail=1; fi; }

kit=$tmp/kit
mkdir -p "$kit/bin"
cp "$root/scripts/run_tune.sh" "$root/scripts/kit_gpus.sh" "$root/tools/tune_report.py" "$kit/"
cat > "$kit/bin/wdb_smoke" << 'EOF'
#!/usr/bin/env bash
# stand-in: fps = 240000 / gpu-load, x1.8 under afr (x1.1 with WDB_AFR_DEPTH=3), uneven 400 pm under WDB_AFR_PACE=off
out=. load=2000 scen=-
while [ $# -gt 0 ]; do
  case $1 in --out) out=$2; shift ;; --gpu-load) load=$2; shift ;; --scenario) scen=$2; shift ;; --list) echo "afr_gpuload  x"; exit 0 ;; esac
  shift
done
echo "$scen" >> "$FAKE_CALLS"
fps=$((240000 / load)); alt=60
if [ "${WDB_ENABLE:-0}" = 1 ] && [ "${WDB_MODE:-}" = afr ]; then fps=$((fps * 18 / 10)); [ "${WDB_AFR_DEPTH:-}" != 3 ] || fps=$((fps * 11 / 10)); fi
[ "${WDB_AFR_PACE:-}" != off ] || alt=400
avg=$((1000000 / fps))
{ echo "AFR_GPULOAD frames=10 present_mode=IMMEDIATE gpu_load=$load in_flight=2 extent=1x1 app_ft_us_avg=$avg app_ft_us_p50=$avg app_ft_us_p99=$avg app_ft_us_max=$avg even_us_p50=1 odd_us_p50=1 app_alt_pm=30"
  echo "SMOKE scenario=$scen result=pass reason=- dur_ms=1 val_errors=0"; } > "$out/wdb_smoke-1.log"
if [ "${WDB_ENABLE:-0}" = 1 ]; then
  {
    for k in WDB_ENABLE WDB_MODE WDB_AFR_DEPTH WDB_AFR_PACE WDB_AFR_TRANSPORT ${FAKE_KNOBS:-}; do echo "1 T1/wdb_smoke INFO config: $k= (default)"; done
    echo "2 T1/wdb_smoke INFO header: env VK_IMPLICIT_LAYER_PATH=/fake/manifest"
    echo "3 T1/wdb_smoke INFO AFR_PACE why=destroy dev=D0 mode=auto releases=10 alt_pm=$alt ft_us_p50=1 ft_us_p99=1"
    echo "4 T1/wdb_smoke INFO AFR_LAT why=destroy dev=D0 k2rel_a_us_p50=1000 k2rel_b_us_p50=1200"
    echo "5 T1/wdb_smoke INFO AFR_STATS why=destroy state=on off_reason=none frames=10 handovers=5 handover_fail=0 handover_us_p50=500"
    echo "6 T1/wdb_smoke INFO MIRROR_STATS why=destroy b_state=healthy b_failures=0 degrade_events=0"
  } > "$out/layer-wdb_smoke-1.log"
fi
[ -z "${FAKE_SLEEP:-}" ] || sleep "$FAKE_SLEEP"
exit 0
EOF
chmod +x "$kit/bin/wdb_smoke"

# sysfs: the RTX 5080 behind a root port, the AMD iGPU behind the CPU's GPP bridge
sys=$tmp/sys
dev() { # dev <bdf> <vendor> <class> <device> <parent> <pvendor>
  local d=$sys/devices/pci0000:00/$5/$1
  mkdir -p "$d" "$sys/bus/pci/devices"
  echo "$6" > "$d/../vendor"; echo 0x060400 > "$d/../class"
  echo "$2" > "$d/vendor"; echo "$3" > "$d/class"; echo "$4" > "$d/device"; echo 0 > "$d/boot_vga"
  ln -s "$d" "$sys/bus/pci/devices/$1"
}
dev 0000:01:00.0 0x10de 0x030000 0x2c02 0000:00:01.1 0x1022
dev 0000:79:00.0 0x1002 0x030000 0x13c0 0000:00:08.1 0x1022

export WDB_SYSFS_ROOT=$sys FAKE_CALLS=$tmp/calls.txt
unset WDB_GPU_A WDB_GPU_B WDB_ENABLE WDB_MODE WDB_AFR_DEPTH WDB_AFR_PACE
out=$tmp/out
"$kit/run_tune.sh" --out "$out" --width 64 --height 64 --reps 1 > "$tmp/run1.txt" 2>&1
check "exit status" 0 $?
has "rehearsal mode" "pair mode rehearsal" "$tmp/run1.txt"
check "calibrated loads" "gpuload60 4000 gpuload120 2000 gpuload200 1200" "$(tr '\n' ' ' < "$out/calib.txt" | sed 's/ $//')"
has "TUNE.md written" "Recommended configuration" "$out/TUNE.md"
has "rehearsal warning" "speed-up figures mean NOTHING" "$out/TUNE.md"
has "unknown knob skipped" "lat_low: the layer does not list WDB_AFR_LATENCY" "$out/skipped.txt"
has "depth3 recommended" "WDB_AFR_DEPTH=3" "$out/TUNE.md"
has "meat3 command" "meat3-baconator set mode=afr exec=owner pattern=ab depth=3 same_device=true" "$out/TUNE.md"
has "pace off not acceptable" "| pace_off | no |" "$out/TUNE.md"
has "env line" "WDB_TEST_SAME_DEVICE=1" "$out/TUNE.md"

# resume: a second run redoes nothing that is done
n=$(wc -l < "$FAKE_CALLS")
"$kit/run_tune.sh" --out "$out" --width 64 --height 64 --reps 1 > "$tmp/run2.txt" 2>&1
check "resume reruns nothing" "$n" "$(wc -l < "$FAKE_CALLS")"

# the budget: a zero budget measures nothing after calibration and says so
"$kit/run_tune.sh" --out "$tmp/out0" --width 64 --height 64 --reps 1 --budget-min 0 > "$tmp/run0.txt" 2>&1
has "budget warning" "time budget ran out" "$tmp/out0/warnings.txt"

# --mismatched with a layer that does not know WDB_TEST_CHAOS: refused with the reason
"$kit/run_tune.sh" --out "$tmp/outm" --width 64 --height 64 --reps 1 --mismatched > "$tmp/runm.txt" 2>&1
check "mismatched without chaos knob exits 1" 1 $?
has "mismatched reason" "does not know WDB_TEST_CHAOS" "$tmp/runm.txt"
# ... and with one: chaos knobs set, B is the iGPU
FAKE_KNOBS=WDB_TEST_CHAOS "$kit/run_tune.sh" --out "$tmp/outm2" --width 64 --height 64 --reps 1 --budget-min 0 --mismatched > "$tmp/runm2.txt" 2>&1
has "mismatched env" "WDB_GPU_B=0000:79:00.0" "$tmp/outm2/probe/env.txt"
has "mismatched warning" "only cadence and correctness" "$tmp/outm2/TUNE.md"

# interrupted: SIGTERM mid-run leaves no wdb_smoke behind
FAKE_SLEEP=30 "$kit/run_tune.sh" --out "$tmp/outi" --width 64 --height 64 --reps 1 > "$tmp/runi.txt" 2>&1 &
pid=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do [ -f "$tmp/outi/probe/env.txt" ] && break; sleep 0.5; done
sleep 1
kill -TERM "$pid"
wait "$pid"
sleep 1
check "no stand-in left after an interrupt" 0 "$(pgrep -f "$kit/bin/wdb_smoke" | wc -l | tr -d ' ')"

[ "$fail" = 0 ] && echo "test-run-tune: all ok" || echo "test-run-tune: FAILURES"
exit "$fail"
