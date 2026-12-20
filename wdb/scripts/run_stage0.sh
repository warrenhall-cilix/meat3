#!/usr/bin/env bash
# WDB Stage 0 run kit. One command:  ./run_stage0.sh
# Creates $HOME/wdb-logs/stage0-<host>-<YYYYmmdd-HHMMSS>/, runs every recon step independently (each with a
# timeout; one failure never stops the rest), records status and duration in summary.txt and tars the run
# directory to $HOME/wdb-logs/<dirname>.tar.gz.
#   ./run_stage0.sh --finish <rundir>   write REPORT.md (kit_report.py) and re-tar a run directory after the game sessions
#   ./run_stage0.sh [--single-gpu|--dual-gpu]   force the GPU mode (default: count the DISCRETE GPUs (AMD, NVIDIA, Intel) in sysfs; an enabled iGPU
#                       is logged as "igpu present: <bdf>" and never counts, see display_devices below)
# When more than one display device is present (the iGPU, or a second card) the launch lines carry WDB_GPU_A=<BDF of the
# discrete card>, so GPU A is never the iGPU whatever boot_vga says.
# Never needs root. Env: WDB_STAGE0_LOGROOT (default $HOME/wdb-logs); WDB_SYSFS_ROOT (testing only: replaces /sys
# for the GPU count).
set -u

# MangoHud is switched off for the kit's own programs, as in Stage 1 / 2 (commit ad78c96; this kit was missed then).
# MangoHud 0.8.4 aborts in its own thread while a short-lived program exits ("free(): invalid size", SIGABRT with
# libMangoHud.so frames in the core): on the RX 9070 XT machine (MANGOHUD=1 in /etc/environment) vkcheck_pv exited 134
# with and without the WDB layer, and passed with DISABLE_MANGOHUD=1 (2026-11-18). The game launch lines below still
# enable MangoHud explicitly (MANGOHUD=1 there overrides nothing: DISABLE_MANGOHUD is not passed to Steam).
export DISABLE_MANGOHUD=1

self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
here=$(dirname "$self")
bin=$here/bin
logroot=${WDB_STAGE0_LOGROOT:-$HOME/wdb-logs}
APPID=1361210   # Warhammer 40,000: Darktide

usage() {
  cat <<'EOF'
usage: run_stage0.sh [--single-gpu | --dual-gpu] [--finish RUNDIR] [--help]
  (no arguments)      run all Stage 0 recon steps, then print the manual steps
  --single-gpu        force single-GPU mode (skip bda_probe and p2p_bench; hostshare runs with --same-device)
  --dual-gpu          force the full two-GPU run
                      (default: auto-detect discrete GPUs (AMD, NVIDIA, Intel), an iGPU is not counted: 0 = inventory/install/uffd only, 1 = single, 2+ = dual)
  env WDB_KIT_SKIP=a,b  leave those steps out (each a SKIPPED row "skipped by WDB_KIT_SKIP")
  --finish RUNDIR     collect game logs into RUNDIR, write REPORT.md, re-tar it; prints the file to send back
EOF
}

# ---- Steam runtime discovery ------------------------------------------------------------------
find_sniper() {
  local c
  while IFS= read -r c; do
    if [ -x "$c/SteamLinuxRuntime_sniper/run" ] || [ -x "$c/SteamLinuxRuntime_sniper/_v2-entry-point" ]; then
      printf '%s\n' "$c/SteamLinuxRuntime_sniper"
      return 0
    fi
  done < <("$here/collect_recon.sh" --steam-common-dirs 2>/dev/null)
  return 1
}

# Run a command inside the sniper runtime (pressure-vessel).
pv_run() {
  local sniper=$1
  shift
  if [ -x "$sniper/run" ]; then
    "$sniper/run" -- "$@"
  else
    "$sniper/_v2-entry-point" --verb=run -- "$@"
  fi
}

# GPU detection (display_devices, count_gpus, gpu_a_bdf, ...) and the driver fact: kit_gpus.sh, shared by all four kits and tested by
# scripts/test-kit-gpus.sh; sourced, so it must sit next to this script.
# shellcheck source=kit_gpus.sh
. "$here/kit_gpus.sh" || { echo "run_stage0: $here/kit_gpus.sh is missing or broken: the kit is incomplete" >&2; exit 2; }

skip() { echo "SKIP: $*"; exit 77; }
note() { echo "$*" >> "$rundir/.notes/$step_name"; }

# GPU A for every launch line: WDB_GPU_A from the environment, else gpu_a_bdf (empty on a one-GPU machine). ga_opt is the text for
# printed launch lines ("WDB_GPU_A=<bdf> " or nothing).
kit_init_min_vram
gpu_a=${WDB_GPU_A:-$(gpu_a_bdf)}
ga_opt=""
[ -z "$gpu_a" ] || ga_opt="WDB_GPU_A=$gpu_a "

wdb_env() {
  export WDB_ENABLE=1 WDB_MODE=recon VK_LOADER_DEBUG=layer AMD_VULKAN_ICD=RADV
  [ -z "$gpu_a" ] || export WDB_GPU_A=$gpu_a
}

# ---- Steps (each runs in its own process: ./run_stage0.sh --step NAME RUNDIR) -----------------------
step_recon() {
  "$here/collect_recon.sh" "$rundir/recon"
}

step_install() {
  [ -x "$here/install.sh" ] || skip "install.sh missing from the kit"
  "$here/install.sh" || return 1
  local mf=${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d/VkLayer_wdb_afr.json
  [ -f "$mf" ] || { echo "manifest missing: $mf"; return 1; }
  local lib
  lib=$(sed -n 's/.*"library_path"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$mf")
  echo "manifest library_path: $lib"
  [ -f "$lib" ] || { echo "library_path does not exist"; return 1; }
  grep -q '"VK_LAYER_WDB_afr"' "$mf" || { echo "manifest has no VK_LAYER_WDB_afr entry"; return 1; }
  cmp -s "$lib" "$here/lib/libVkLayer_wdb_afr.so" || { echo "installed library differs from the kit's"; return 1; }
  if command -v python3 >/dev/null 2>&1; then
    python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$mf" || { echo "manifest is not valid JSON"; return 1; }
  fi
  echo "manifest verified: $mf"
}

# Common tail of the two vkcheck steps: judge the output and the recon log. $1 = output file, $2 = log dir.
judge_vkcheck() {
  local out=$1 ld=$2 rc=0
  if grep -qE 'Insert instance layer.*VK_LAYER_WDB_afr' "$out"; then
    echo "loader debug: layer inserted"; note "layer inserted per loader debug"
  else
    echo "loader debug: no 'Insert instance layer VK_LAYER_WDB_afr' line"; note "NO loader debug line for the layer"; rc=1
  fi
  local logs
  logs=$(find "$ld" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | head -1)
  if [ -n "$logs" ]; then
    echo "recon log: $logs"; note "recon log written: $(basename "$logs")"
    grep -qE ' (RECON|INSTANCE) ' "$logs" || { echo "recon log has no RECON/INSTANCE records"; rc=1; }
  else
    echo "no layer-vkcheck-*.log in $ld"; note "NO recon log in $ld"; rc=1
  fi
  return "$rc"
}

step_vkcheck_host() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  wdb_env
  export WDB_LOG_DIR=$rundir/vkcheck-host
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$rundir/vkcheck-host.out" 2>&1
  local rc=$?
  cat "$rundir/vkcheck-host.out"
  judge_vkcheck "$rundir/vkcheck-host.out" "$WDB_LOG_DIR" || rc=1
  return "$rc"
}

step_vkcheck_pv() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  local sniper
  sniper=$(find_sniper) || skip "SteamLinuxRuntime_sniper not found under any Steam library"
  note "sniper: $sniper"
  wdb_env
  export WDB_LOG_DIR=$rundir/vkcheck-pv
  mkdir -p "$WDB_LOG_DIR"
  # Is $HOME (hence the run directory) shared into the container?
  : > "$rundir/.home_marker"
  if pv_run "$sniper" test -f "$rundir/.home_marker" > "$rundir/vkcheck-pv.home" 2>&1; then
    echo "home shared into pressure-vessel: yes"; note "home_shared=yes"
  else
    echo "home shared into pressure-vessel: NO (run dir not visible inside the container)"; note "home_shared=NO"
  fi
  pv_run "$sniper" "$bin/vkcheck" > "$rundir/vkcheck-pv.out" 2>&1
  local rc=$?
  cat "$rundir/vkcheck-pv.out"
  judge_vkcheck "$rundir/vkcheck-pv.out" "$WDB_LOG_DIR" || rc=1
  return "$rc"
}

step_uffd_host() {
  [ -x "$bin/uffd_probe" ] || skip "bin/uffd_probe missing"
  mkdir -p "$rundir/uffd-host"
  "$bin/uffd_probe" --out "$rundir/uffd-host" --total-timeout 240
}

step_uffd_pv() {
  [ -x "$bin/uffd_probe" ] || skip "bin/uffd_probe missing"
  local sniper
  sniper=$(find_sniper) || skip "SteamLinuxRuntime_sniper not found under any Steam library"
  note "sniper: $sniper"
  mkdir -p "$rundir/uffd-pv"
  pv_run "$sniper" "$bin/uffd_probe" --out "$rundir/uffd-pv" --total-timeout 240
}

gpu_required() { [ "${WDB_STAGE0_GPUS:-1}" -gt 0 ] || skip "no discrete GPU detected"; }

gpu_tool() {  # gpu_tool <name> <watchdog-seconds> [extra tool args]
  local name=$1 wd=$2
  shift 2
  [ -x "$bin/$name" ] || skip "bin/$name missing"
  mkdir -p "$rundir/$name"
  local rc=0 why d
  AMD_VULKAN_ICD=RADV "$bin/$name" --out "$rundir/$name" --timeout "$wd" "$@" || rc=$?
  if [ "$rc" -eq 3 ]; then
    # exit 3 is the tool's own "skip" verdict (a capability the driver lacks). On RADV it stays a failure: the reference run passed.
    d=$(kit_driver)
    case $d in
      '' | radv | unknown) ;;
      *)
        why=$(grep -rh '_REASON' "$rundir/$name" 2>/dev/null | head -1 | cut -c1-200)
        skip "$name: unavailable on this driver ($d): the tool's own verdict is skip${why:+ ($why)}; not a failure"
        ;;
    esac
  fi
  return "$rc"
}
# bda_probe: 3 scenarios x (2 x count + min(count,1000) native_first) allocations = 15000 at --count 2000 (33000
# at the tool's default 5000), each ~2 allocations + 2 shader fence waits: 0.4 ms measured on llvmpipe, estimated
# 1-6 ms on the real GPUs, so roughly 0.5-5 min here. Watchdog 900 s leaves 3x headroom; the step limit below is the hard backstop.
step_bda_probe() {
  gpu_required
  [ "${WDB_STAGE0_MODE:-dual}" = single ] && skip "needs a second GPU (same-device replay shares one GPU VM, so the result would be meaningless)"
  gpu_tool bda_probe 900 --count 2000
}
step_hostshare() { gpu_required; gpu_tool hostshare 300; }
step_hostshare_same() {
  gpu_required
  note "same-device: validates the dma-buf export/import mechanics only, NOT cross-card sharing"
  gpu_tool hostshare 300 --same-device
}
step_p2p_bench() {
  gpu_required
  [ "${WDB_STAGE0_MODE:-dual}" = single ] && skip "needs a second GPU"
  gpu_tool p2p_bench 600
}

# ---- Manual steps -----------------------------------------------------------------------------
manual_steps() {
  local r=$1
  cat <<EOF
================================================================================
NEXT: manual Darktide sessions (Steam app id $APPID). Full text: RECON_RUNBOOK.md
Each run logs into its own sub-directory of
  $r
so the Proton log (steam-$APPID.log) of one run never overwrites another's.

RUN 1  baseline, ONE GPU (the discrete card: $([ -n "$gpu_a" ] && echo "WDB_GPU_A=$gpu_a, the iGPU is not A" || echo "the only GPU"))
  a) In a terminal, before launching:   $bin/gpu_log.sh $r/run1-baseline
  b) Steam > Darktide > Properties > Launch Options (one line):
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/run1-baseline AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=$r/run1-baseline,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/run1-baseline VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%
  c) Play 2-3 minutes in the Mourningstar hub, then a Psykhanium session (2-3 minutes).
     MangoHud logs 180 s per log; press Shift_L+F2 to start another log.
     The MangoHud overlay (both GPUs) comes from $bin/MangoHud-wdb.conf; read_cfg must stay first in MANGOHUD_CONFIG,
     otherwise MangoHud ignores the config file.
  d) Quit the game, Ctrl-C the gpu_log.sh terminal.
  e) Write the video settings you played with into $r/run1-baseline/settings.txt
     (resolution, render scale, quality preset, upscaler, V-Sync, frame-rate cap).

RUN 1b  GPU-load test: same as RUN 1, rendered at >= 150 % scale, into run1b-scale
  Purpose: Darktide is likely CPU-bound at native 2560x1440; this run shows whether pushing more work onto the GPU
  leaves room for a second GPU (AFR headroom).
  a) In Darktide: Options > Video. Turn the upscaler (FSR / DLSS / XeSS) off. Set the render / resolution scale to
     150 % or more (the highest value it offers). If the scale cannot reach 150 %, set it to its maximum AND select the
     highest graphics quality preset. Change nothing else: same resolution, V-Sync and frame-rate cap as RUN 1.
  b) $bin/gpu_log.sh $r/run1b-scale
  c) Launch Options (one line):
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/run1b-scale AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=$r/run1b-scale,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/run1b-scale VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%
  d) Repeat RUN 1's route exactly: the same hub walk and the same Psykhanium session, same durations (2-3 minutes each).
  e) Quit, Ctrl-C gpu_log.sh, and write the settings used into $r/run1b-scale/settings.txt
     (render scale in %, or "scale capped at N %, preset <name>"; upscaler off; V-Sync; frame-rate cap).
  f) Set the video options back to your normal settings.

RUN 2  hidden-list test: same, with WDB_HIDE=policy,sparse added, into run2-hide
  $bin/gpu_log.sh $r/run2-hide
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_HIDE=policy,sparse WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/run2-hide AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=$r/run2-hide,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/run2-hide VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%
  Note whether the game still starts and runs; vkd3d errors land in the Proton log.

RUN 3  (optional) command-buffer trace of 4 frames, into run3-cmds
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_RECON_CMDS=1 WDB_RECON_FRAMES=600-603 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/run3-cmds AMD_VULKAN_ICD=RADV PROTON_LOG=1 PROTON_LOG_DIR=$r/run3-cmds %command%

FINISH (re-tars the run directory with the game logs; prints the file to send back):
  $self --finish $r
================================================================================
EOF
}

# ---- Tar --------------------------------------------------------------------------------------
make_tarball() {  # make_tarball <rundir>: prints the tarball path
  local r=${1%/}
  local parent base tb
  parent=$(dirname "$r")
  base=$(basename "$r")
  tb=$parent/$base.tar.gz   # beside the run directory (--finish <rundir> may name one outside the log root)
  tar -C "$parent" -czf "$tb" "$base" || return 1
  printf '%s\n' "$tb"
}

do_finish() {
  local r=${1%/}
  [ -d "$r" ] || { echo "run_stage0: $r is not a directory" >&2; exit 2; }
  # Proton honours PROTON_LOG_DIR; an older Proton or a missing option leaves the log in $HOME.
  if [ -f "$HOME/steam-$APPID.log" ] && [ ! -e "$r/run1-baseline/steam-$APPID.log" ]; then
    mkdir -p "$r/stray"
    cp "$HOME/steam-$APPID.log" "$r/stray/" && echo "copied stray \$HOME/steam-$APPID.log into $r/stray/"
  fi
  # The game's log is the one where the layer's process filter was ACTIVE (its file name carries the matched
  # WDB_PROCESS token, but do not rely on it). The line is logged at start-up, so only the head is scanned.
  local n=0 total=0 f
  while IFS= read -r f; do
    total=$((total + 1))
    if head -c 4194304 "$f" 2>/dev/null | grep -q 'process filter: ACTIVE'; then
      n=$((n + 1))
      echo "layer log (process filter ACTIVE): $f"
    fi
  done < <(find "$r" -name 'layer-*.log' 2>/dev/null | sort)
  echo "layer logs in the run dir: $total, with the process filter ACTIVE: $n"
  [ "$n" -gt 0 ] || echo "WARNING: no layer log in $r has 'process filter: ACTIVE': did the layer load in the game (WDB_PROCESS / WDB_LOG_DIR)?"
  find "$r" -name 'steam-*.log' | sed 's/^/proton log: /'
  find "$r" -name '*.csv' | sed 's|^|csv: |'
  # REPORT.md (kit_gpus.sh kit_write_report), after summary.txt is complete.
  kit_write_report "$r" "$here"
  du -sh "$r" | sed 's/^/run dir size: /'
  local tb
  tb=$(make_tarball "$r") || { echo "run_stage0: tar failed" >&2; exit 1; }
  echo
  echo "SEND THIS FILE BACK: $tb ($(du -h "$tb" | cut -f1))"
}

# ---- Dispatch ---------------------------------------------------------------------------------
gpu_mode_flag=""
while [ "${1:-}" = --single-gpu ] || [ "${1:-}" = --dual-gpu ]; do gpu_mode_flag=${1#--}; shift; done
case ${1:-} in
  -h | --help) usage; exit 0 ;;
  --finish) [ -n "${2:-}" ] || { usage >&2; exit 2; }; do_finish "$2"; exit 0 ;;
  --step)  # internal: run one step in this process
    step_name=$2
    rundir=$3
    kit_skip_requested "$step_name"  # WDB_KIT_SKIP (kit_gpus.sh)
    case $step_name in
      recon) step_recon ;;
      install) step_install ;;
      vkcheck_host) step_vkcheck_host ;;
      vkcheck_pv) step_vkcheck_pv ;;
      uffd_host) step_uffd_host ;;
      uffd_pv) step_uffd_pv ;;
      bda_probe) step_bda_probe ;;
      hostshare) step_hostshare ;;
      hostshare_same) step_hostshare_same ;;
      p2p_bench) step_p2p_bench ;;
      *) echo "unknown step $step_name" >&2; exit 2 ;;
    esac
    exit $?
    ;;
  '') ;;
  *) usage >&2; exit 2 ;;
esac

gpus=$(count_gpus)
case $gpu_mode_flag in
  single-gpu) mode=single; how=forced ;;
  dual-gpu) mode=dual; how=forced ;;
  *)
    how=auto
    if [ "$gpus" -eq 0 ]; then mode=zero; elif [ "$gpus" -eq 1 ]; then mode=single; else mode=dual; fi
    ;;
esac
export WDB_STAGE0_MODE=$mode WDB_STAGE0_GPUS=$gpus

host=$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
stamp=$(date +%Y%m%d-%H%M%S)
rundir=$logroot/stage0-$host-$stamp
mkdir -p "$rundir/.notes" "$rundir/run1-baseline" "$rundir/run1b-scale" "$rundir/run2-hide" "$rundir/run3-cmds" || {
  echo "run_stage0: cannot create $rundir" >&2; exit 1; }
export WDB_LOG_DIR=$rundir
exec > >(tee -a "$rundir/stage0-console.log") 2>&1

# The Vulkan driver of this run, decided once (kit_gpus.sh: vkcheck without the layer, else vulkaninfo, else the kernel driver in sysfs)
# and written to facts.txt; every step process inherits KIT_DRIVER and the RADV-specific steps skip themselves on any other driver.
kit_decide_driver "$rundir" "$bin"
version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
summary=$rundir/summary.txt
{
  echo "WDB Stage 0 summary"
  echo "run_dir: $rundir"
  echo "kit: $version"
  echo "started: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "gpu_mode: $mode ($how; discrete GPUs detected: $gpus)"
  display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
  [ -n "$gpu_a" ] && echo "gpu_a: $gpu_a (WDB_GPU_A in every launch line of this kit)"
  kit_driver_summary
  [ "$mode" = single ] && echo "note: single-GPU mode: bda_probe and p2p_bench skipped; hostshare_same validates the dma-buf export/import mechanics only, not cross-card sharing"
  printf '%-14s %-8s %-5s %-6s %s\n' step status exit secs note
} > "$summary"
echo "WDB Stage 0: run directory $rundir"
echo "GPU mode: $mode ($how; discrete GPUs detected: $gpus)"
display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
[ -n "$gpu_a" ] && echo "GPU A: $gpu_a (WDB_GPU_A is set in every launch line)"
case $rundir in *" "*) echo "WARNING: run dir contains spaces; Steam launch options will break" ;; esac

# name timeout-seconds
if [ "$mode" = single ]; then
  steps="recon:300 install:60 vkcheck_host:120 vkcheck_pv:600 uffd_host:300 uffd_pv:600 bda_probe:960 hostshare_same:420 p2p_bench:720"
else
  steps="recon:300 install:60 vkcheck_host:120 vkcheck_pv:600 uffd_host:300 uffd_pv:600 bda_probe:960 hostshare:420 p2p_bench:720"
fi
n=0
total=$(echo "$steps" | wc -w | tr -d ' ')
for spec in $steps; do
  name=${spec%%:*}
  limit=${spec##*:}
  n=$((n + 1))
  start=$(date +%s)
  timeout -k 10 "$limit" "$self" --step "$name" "$rundir" > "$rundir/step-$name.log" 2>&1 < /dev/null
  rc=$?
  secs=$(($(date +%s) - start))
  case $rc in
    0) status=ok ;;
    77) status=SKIPPED ;;
    124 | 137) status=TIMEOUT ;;
    *) status=FAIL ;;
  esac
  reason=""
  if [ "$status" = SKIPPED ]; then reason=$(sed -n 's/^SKIP: //p' "$rundir/step-$name.log" | tail -1); fi
  if [ "$status" = FAIL ]; then
    reason=$(grep -m1 -iE 'fail|cannot|error' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -v '^[[:space:]]*$' "$rundir/step-$name.log" | tail -1 | cut -c1-160)
  fi
  extra=""
  [ -f "$rundir/.notes/$name" ] && extra=$(tr '\n' ';' < "$rundir/.notes/$name")
  printf '%-14s %-8s %-5s %-6s %s\n' "$name" "$status" "$rc" "$secs" "$reason $extra" >> "$summary"
  printf '[%d/%d] %-14s %-8s (exit %s, %ss) %s\n' "$n" "$total" "$name" "$status" "$rc" "$secs" "$reason"
done
rm -rf "$rundir/.notes" "$rundir/.home_marker"

{
  echo ""
  echo "Display (desktop's view, from recon/display-summary.txt; the game's own present pacing is PRESENT_TIMING in the layer log):"
  if [ -s "$rundir/recon/display-summary.txt" ]; then
    sed 's/^/  /' "$rundir/recon/display-summary.txt"
  else
    echo "  [no recon/display-summary.txt: see step-recon.log]"
  fi
} >> "$summary"
echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "$summary"
echo
cat "$summary"
echo
manual_steps "$rundir" | tee "$rundir/NEXT_STEPS.txt"

[ "$mode" = single ] && echo "NOTE: single-GPU run. Re-run ./run_stage0.sh after installing the second card to complete the two-GPU probes."
tb=$(make_tarball "$rundir") && echo && echo "Run directory archived: $tb (re-run with --finish after the game sessions)"
kit_exit_status run_stage0 "$summary" || exit 1
exit 0
