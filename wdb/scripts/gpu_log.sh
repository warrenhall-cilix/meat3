#!/usr/bin/env bash
# Log both GPUs while a game session runs. Start in a terminal BEFORE launching the game; Ctrl-C to stop.
# Usage: gpu_log.sh <rundir> [interval-ms]   (default 500)
# Writes <rundir>/gpu_sysfs.csv (always; the rows are amdgpu's sysfs files, so an NVIDIA card gives the header only),
# <rundir>/amdgpu_top.jsonl (when amdgpu_top is installed) and <rundir>/nvidia_smi.csv (when an NVIDIA GPU and nvidia-smi are there:
# utilisation, temperature, power, memory and clocks, one row per GPU per sample).
set -u

rundir=${1:-}
ms=${2:-500}
if [ -z "$rundir" ] || [ ! -d "$rundir" ]; then
  echo "usage: gpu_log.sh <rundir> [interval-ms]   (rundir must exist)" >&2
  exit 2
fi
case $ms in '' | *[!0-9]*) echo "gpu_log: interval must be milliseconds" >&2; exit 2 ;; esac

pids=()
stop() {
  for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  echo "gpu_log: stopped; logs in $rundir"
  exit 0
}
trap stop INT TERM

if command -v amdgpu_top >/dev/null 2>&1; then
  # JSON mode prints one object per sample covering every AMD GPU (-s: refresh period in ms).
  amdgpu_top --json -s "$ms" >> "$rundir/amdgpu_top.jsonl" 2> "$rundir/amdgpu_top.err" &
  pids+=("$!")
  echo "gpu_log: amdgpu_top --json -s $ms -> $rundir/amdgpu_top.jsonl"
else
  echo "gpu_log: amdgpu_top not found; sysfs sampling only"
fi

# NVIDIA: sysfs has none of these numbers, nvidia-smi does (-lms: loop, one sample per <ms> milliseconds).
nv=0
for v in /sys/class/drm/card[0-9]*/device/vendor; do
  [ "$(cat "$v" 2>/dev/null)" = 0x10de ] && nv=1
done
if [ "$nv" = 1 ]; then
  if command -v nvidia-smi >/dev/null 2>&1; then
    nvidia-smi --query-gpu=timestamp,index,pci.bus_id,utilization.gpu,utilization.memory,temperature.gpu,power.draw,memory.used,memory.total,clocks.sm,clocks.mem \
      --format=csv -lms "$ms" >> "$rundir/nvidia_smi.csv" 2> "$rundir/nvidia_smi.err" &
    pids+=("$!")
    echo "gpu_log: nvidia-smi -lms $ms -> $rundir/nvidia_smi.csv"
  else
    echo "gpu_log: an NVIDIA GPU is present but nvidia-smi is not installed (package nvidia-utils); no GPU numbers will be logged"
  fi
fi

csv=$rundir/gpu_sysfs.csv
echo "t_unix,card,pci,gpu_busy_pct,vram_used_b,gtt_used_b,sclk_hz,power_uw,temp_mc" > "$csv"
echo "gpu_log: sysfs sampling every ${ms} ms -> $csv (Ctrl-C to stop)"

# One shell loop; sleep accepts fractions on GNU coreutils.
interval=$(awk -v m="$ms" 'BEGIN { printf "%.3f", m / 1000 }')
rd() { cat "$1" 2>/dev/null || echo ""; }
while :; do
  now=$(date +%s.%N 2>/dev/null || date +%s)
  for c in /sys/class/drm/card[0-9]*; do
    case $c in *-*) continue ;; esac
    d=$c/device
    [ -r "$d/gpu_busy_percent" ] || continue
    hw=$(echo "$d"/hwmon/hwmon* | cut -d' ' -f1)
    pci=$(basename "$(readlink -f "$d")")
    echo "$now,${c##*/},$pci,$(rd "$d/gpu_busy_percent"),$(rd "$d/mem_info_vram_used"),$(rd "$d/mem_info_gtt_used"),$(rd "$hw/freq1_input"),$(rd "$hw/power1_average"),$(rd "$hw/temp1_input")" >> "$csv"
  done
  sleep "$interval" &
  wait $! 2>/dev/null
done
