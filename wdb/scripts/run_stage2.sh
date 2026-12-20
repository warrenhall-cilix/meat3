#!/usr/bin/env bash
# WDB Stage 2 run kit (AFR on one RX 9070 XT, RADV; also one NVIDIA card, see NVIDIA_RUNBOOK.md). One command:  ./run_stage2.sh
# Creates $HOME/wdb-logs/stage2-<host>-<YYYYmmdd-HHMMSS>/, runs every step independently (each with a timeout; one
# failure never stops the rest), writes summary.txt (step table plus the RADV-sensitive AFR outcomes: state on/off and why,
# handovers, handover_fail, verify_mismatch, handover_us p50/p99, MIRROR_B_DEGRADED) and tars the run directory to
# $HOME/wdb-logs/<dirname>.tar.gz. Method and limits: AFR_RUNBOOK.md, design: AFR.md.
#   ./run_stage2.sh --finish <rundir>   collect the game logs, kernel log, SUMMARY.md and REPORT.md (kit_report.py), re-tar
#   ./run_stage2.sh [--single-gpu|--dual-gpu]   force the GPU mode (default: count the DISCRETE GPUs (AMD, NVIDIA, Intel) in sysfs, as run_stage1.sh)
# On one card AFR runs with WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full: A and B are two VkDevices on the same GPU, B really
# executes (proxies, PRESENT_SRC on a non-swapchain image, the host handover are the real RADV paths). Nothing here proves
# anything about two cards or about a speed-up.
# The Stage 2b steps (layer_knobs, window_check, the deferred present, transport rungs, xfer variant, present queue, isolation of B) and
# their summary blocks are in kit_afr_steps.sh, shared with run_stage3.sh; scripts/test-kit-stage2.sh dry-runs both kits in Docker.
# When more than one display device is present every launch line sets WDB_GPU_A=<BDF of the discrete card>.
# Never needs root (sudo -n is tried for dmesg only). Env: WDB_STAGE2_LOGROOT (default $HOME/wdb-logs); WDB_SYSFS_ROOT
# (testing only: replaces /sys for the GPU count).
set -u

# MangoHud is switched off for the kit's own programs. MangoHud 0.8.4 crashes in its own "mangohud-amdgpu" thread while a
# short-lived program exits (glibc "free(): invalid size" / SIGSEGV from libMangoHud.so; 4 of 5 vkcheck runs without any
# WDB layer on the first RX 9070 XT machine, 2026-11-17, none with MangoHud off), which turned passing steps into exit 134.
# The game launch lines printed below still enable MangoHud: a game does not exit every few milliseconds.
export DISABLE_MANGOHUD=1

self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
here=$(dirname "$self")
bin=$here/bin
logroot=${WDB_STAGE2_LOGROOT:-$HOME/wdb-logs}
APPID=1361210   # Warhammer 40,000: Darktide
# The Stage 2b steps and their summary blocks (shared with run_stage3.sh); sourced, so it must sit next to this script.
# shellcheck source=kit_afr_steps.sh
. "$here/kit_afr_steps.sh" || { echo "run_stage2: $here/kit_afr_steps.sh is missing or broken: the kit is incomplete" >&2; exit 2; }

usage() {
  cat <<'EOT'
usage: run_stage2.sh [--single-gpu | --dual-gpu] [--with-isolation] [--finish RUNDIR] [--help]
  (no arguments)      run all Stage 2 steps (inventory, install, afr vkcheck, the layer's knob list, present_probe without the layer,
                      the window-size check, wdb_smoke afr_clear / afr_draw / afr_inflight under exec=both+verify and exec=owner with
                      patterns ab, b, a, present / present_static, afr_fullsize (2560x1440 handover timing), the deferred present at
                      depth 2 and 0, the xfer variant, each transport rung forced, the own present queue pair, vkcube, the Stage 2b
                      transport probe, self-test selection and transfer bench, single-card isolation of device B (mirror and AFR),
                      kernel log), then print the manual game steps (a D3D11 game on Proton 10.0, Darktide measure-only and through AFR)
  --single-gpu        force single-GPU mode
  --dual-gpu          force dual-GPU mode (this kit still tests one card as A and B: WDB_TEST_SAME_DEVICE=1)
                      (default: auto-detect discrete GPUs (AMD, NVIDIA, Intel), an iGPU is not counted: 0 = inventory/install/kernel log only)
  --with-isolation    also run the one-card isolation steps (WDB_TEST_ISOLATE=got; smoke_mirror_iso, smoke_afr_iso_both / _owner and the printed RUN (c) game line). OFF by default (ruling 62):
                      this mode reset two machines on 2026-11-20; use it only attended, on a machine whose owner agrees.
                      Without it those steps are SKIPPED with that reason (not failed, not passed)
  env WDB_KIT_SKIP=a,b  leave those steps out (each a SKIPPED row "skipped by WDB_KIT_SKIP")
  --finish RUNDIR     collect the game log and the kernel log into RUNDIR, write SUMMARY.md, re-tar it; prints the file to send back
EOT
}

# ---- shared with run_stage0.sh / run_stage1.sh (GPU detection; scripts/test-kit-gpus.sh tests it) -----------------------
# GPU detection (display_devices, count_gpus, gpu_a_bdf, ...) and the driver fact: kit_gpus.sh, shared by all four kits and tested by
# scripts/test-kit-gpus.sh; sourced, so it must sit next to this script.
# shellcheck source=kit_gpus.sh
. "$here/kit_gpus.sh" || { echo "run_stage2: $here/kit_gpus.sh is missing or broken: the kit is incomplete" >&2; exit 2; }
# field <record line> <key>: the value of key=<value> in a log record ("" when absent); fv: the same, "-" when absent.
field() { printf '%s\n' "$1" | grep -oE "(^| )$2=(\"[^\"]*\"|[^ ]*)" | head -1 | cut -d= -f2-; }
fv() { local v; v=$(field "$1" "$2"); printf '%s' "${v:--}"; }

skip() { echo "SKIP: $*"; exit 77; }
note() { echo "$*" >> "$rundir/.notes/$step_name"; }
gpu_required() { [ "${WDB_STAGE2_GPUS:-1}" -gt 0 ] || skip "no discrete GPU detected"; }
kit_require() { gpu_required; }   # what kit_afr_steps.sh asks before a step (run_stage3.sh: two cards)
have_display() { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }

# GPU A for every launch line: WDB_GPU_A from the environment, else gpu_a_bdf (empty on a one-GPU machine).
kit_init_min_vram
gpu_a=${WDB_GPU_A:-$(gpu_a_bdf)}
ga_opt=""
gpu_a_env=()
if [ -n "$gpu_a" ]; then
  ga_opt="WDB_GPU_A=$gpu_a "
  gpu_a_env=("WDB_GPU_A=$gpu_a")
fi
export_gpu_a() { [ -z "$gpu_a" ] || export WDB_GPU_A=$gpu_a; }

# AFR on one card: the same physical device is A and B and B executes for real (one VM shared by both devices, so nothing
# here may dereference device addresses: wdb_smoke's afr scenarios do not). afr_env <exec> <pattern> <verify 0|1>
afr_env() {
  export WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full VK_LOADER_DEBUG=layer AMD_VULKAN_ICD=RADV
  export WDB_AFR_EXEC=$1 WDB_AFR_PATTERN=$2 WDB_AFR_VERIFY=$3
  unset WDB_VERIFY WDB_HUD WDB_TEST_AFR_MARK WDB_B_FAIL WDB_TEST_B_STALL WDB_TEST_ISOLATE WDB_TEST_CHAOS
  unset WDB_AFR_TRANSPORT WDB_TEST_XFER_HANDLE WDB_TEST_XFER_MEM WDB_TEST_XFER_FAIL WDB_TEST_XFER_BENCH
  kit_unset_wave2_knobs
  export_gpu_a
}

# ---- Judging a run from the layer log (AFR.md sections 4, 6.3 and 7) --------------------------------------------------
# afr_stats_line <file>: the last AFR_STATS line of one layer log (the destroy line when the process ended cleanly).
afr_stats_line() { grep -h ' AFR_STATS ' "$1" 2>/dev/null | tail -1; }

# afr_sum <key> <files...>: the sum of key over the last AFR_STATS line of every file.
afr_sum() {
  local k=$1 f v t=0
  shift
  for f in "$@"; do
    v=$(field "$(afr_stats_line "$f")" "$k")
    case $v in '' | *[!0-9]*) ;; *) t=$((t + v)) ;; esac
  done
  echo "$t"
}

# afr_max <key> <files...>: the largest value of key over those lines (percentiles cannot be added: this is the worst process).
afr_max() {
  local k=$1 f v t=0
  shift
  for f in "$@"; do
    v=$(field "$(afr_stats_line "$f")" "$k")
    case $v in '' | *[!0-9]*) ;; *) [ "$v" -le "$t" ] || t=$v ;; esac
  done
  echo "$t"
}

# judge_afr <dir> <pattern> <exec> <verify>: the verdict of one step from the layer logs in <dir>; 0 = pass.
# Expectations: AFR on in every process (an AFR_INIT state=off, e.g. reason=record_only, or any AFR_OFF is a FAIL), no handover
# failure, no MIRROR_B_DEGRADED / MIRROR_B_LOST; a pattern with b hands frames over (handovers > 0, frames_b > 0); the pattern
# "a" hands none over; with verify, verify_ok > 0 and verify_mismatch = 0 (AFR_VERIFY lines).
judge_afr() {
  local d=$1 pat=$2 ex=$3 ver=$4 rc=0 logs i line
  # shellcheck disable=SC2207  # file names without spaces (checked at start)
  logs=($(find "$d" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort))
  if [ ${#logs[@]} -eq 0 ]; then echo "FAIL: no layer log in $d (did the layer load? see the step log)"; note "NO layer log"; return 1; fi
  local on off
  on=$(grep -h ' AFR_INIT ' "${logs[@]}" 2>/dev/null | grep -c 'state=on')
  off=$(grep -h ' AFR_INIT ' "${logs[@]}" 2>/dev/null | grep -c 'state=off')
  grep -h ' AFR_INIT ' "${logs[@]}" 2>/dev/null | head -3 | cut -c1-260
  if [ "$on" -eq 0 ] && [ "$off" -eq 0 ]; then
    echo "FAIL: no AFR_INIT line: AFR mode did not run ($(grep -h ' MIRROR_FALLBACK ' "${logs[@]}" | head -1 | grep -oE 'reason=[^ ]+'))"
    note "no AFR_INIT"; return 1
  fi
  if [ "$off" -gt 0 ]; then
    line=$(grep -h ' AFR_INIT ' "${logs[@]}" | grep 'state=off' | head -1)
    echo "FAIL: AFR_INIT state=off reason=$(fv "$line" reason) in $off process(es)"; note "AFR off at init: reason=$(fv "$line" reason)"; rc=1
  fi
  line=$(grep -h ' AFR_OFF ' "${logs[@]}" 2>/dev/null | head -1)
  if [ -n "$line" ]; then
    echo "FAIL: ${line#* AFR_OFF }"; note "AFR_OFF reason=$(fv "$line" reason) frame=$(fv "$line" frame)"; rc=1
  fi
  line=$(grep -hoE 'MIRROR_B_(DEGRADED|LOST) reason=[^ ]+' "${logs[@]}" 2>/dev/null | head -1)
  if [ -n "$line" ]; then echo "FAIL: $line"; note "$line"; rc=1; fi
  local frames fb hand hfail vok vmm
  frames=$(afr_sum frames "${logs[@]}")
  fb=$(afr_sum frames_b "${logs[@]}")
  hand=$(afr_sum handovers "${logs[@]}")
  hfail=$(afr_sum handover_fail "${logs[@]}")
  vok=$(afr_sum verify_ok "${logs[@]}")
  vmm=$(afr_sum verify_mismatch "${logs[@]}")
  # AFR_VERIFY lines too: a mismatch line counts even if the process died before its last AFR_STATS
  i=$(grep -h ' AFR_VERIFY ' "${logs[@]}" 2>/dev/null | grep -c 'result=mismatch')
  [ "$i" -le "$vmm" ] || vmm=$i
  note "frames=$frames frames_b=$fb handovers=$hand handover_fail=$hfail verify_ok=$vok verify_mismatch=$vmm handover_us_p50=$(afr_max handover_us_p50 "${logs[@]}") p99=$(afr_max handover_us_p99 "${logs[@]}")"
  if [ "$frames" -eq 0 ]; then echo "FAIL: AFR_STATS frames=0: no frame was presented through AFR"; rc=1; fi
  if [ "$hfail" -gt 0 ]; then echo "FAIL: handover_fail=$hfail"; rc=1; fi
  if [ "$vmm" -gt 0 ]; then
    echo "FAIL: verify_mismatch=$vmm"; grep -h ' AFR_VERIFY .*result=mismatch' "${logs[@]}" | head -3 | cut -c1-260; rc=1
  fi
  case $pat in
    *b*)
      if [ "$fb" -eq 0 ] || [ "$hand" -eq 0 ]; then echo "FAIL: pattern $pat but frames_b=$fb handovers=$hand: B never owned a presented frame"; rc=1; fi ;;
    *)
      if [ "$hand" -gt 0 ]; then echo "FAIL: pattern $pat (A only) but handovers=$hand"; rc=1; fi ;;
  esac
  if [ "$ver" = 1 ]; then
    if [ "$ex" != both ]; then echo "NOTE: WDB_AFR_VERIFY is only used with exec=both"
    elif [ "$vok" -eq 0 ]; then echo "FAIL: verify requested but verify_ok=0 (no frame was compared)"; rc=1; fi
  fi
  # DEBUG evidence (smoke steps only): frames handed over from B whose texels were all equal
  local fo fu
  fo=$(grep -h ' AFR_FRAME .* owner=b ' "${logs[@]}" 2>/dev/null | wc -l | tr -d ' ')
  fu=$(grep -h ' AFR_FRAME .* owner=b .*uniform=1' "${logs[@]}" 2>/dev/null | wc -l | tr -d ' ')
  [ "$fo" -eq 0 ] || note "AFR_FRAME owner=b lines=$fo uniform=$fu"
  grep -q 'LOG_TRUNCATED' "${logs[@]}" 2>/dev/null && note "log truncated (WDB_LOG_MAX_MB)"
  return "$rc"
}

# ---- Steps (each runs in its own process: ./run_stage2.sh --step NAME RUNDIR) -----------------------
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
  cmp -s "$lib" "$here/lib/libVkLayer_wdb_afr.so" || { echo "installed library differs from the kit's"; return 1; }
  echo "manifest verified: $mf"
}

# vkcheck brings the layer up and creates a device; AFR_INIT must say state=on (no frames: no swapchain).
step_vkcheck() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  afr_env owner ab 0
  export WDB_LOG_DIR=$rundir/vkcheck WDB_LOG_LEVEL=debug
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcheck.out" | head -40
  grep -qE 'Insert instance layer.*VK_LAYER_WDB_afr' "$WDB_LOG_DIR/vkcheck.out" || { echo "loader debug: no 'Insert instance layer VK_LAYER_WDB_afr' line"; note "NO loader line for the layer"; rc=1; }
  local logs line
  logs=$(find "$WDB_LOG_DIR" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | sort)
  [ -n "$logs" ] || { echo "no layer-vkcheck-*.log in $WDB_LOG_DIR"; note "NO layer log"; return 1; }
  # shellcheck disable=SC2086
  grep -hE ' (AFR_INIT|AFR_OFF|MIRROR_ICD|MIRROR_TOPOLOGY|MIRROR_FALLBACK) ' $logs > "$WDB_LOG_DIR/afr-lines.txt" 2>/dev/null
  cut -c1-260 "$WDB_LOG_DIR/afr-lines.txt"
  line=$(grep -h ' AFR_INIT ' "$WDB_LOG_DIR/afr-lines.txt" | head -1)
  if [ -z "$line" ]; then
    echo "FAIL: no AFR_INIT ($(grep -m1 -oE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$WDB_LOG_DIR/afr-lines.txt"))"; note "no AFR_INIT"; return 1
  fi
  note "AFR_INIT state=$(fv "$line" state) reason=$(fv "$line" reason)"
  [ "$(fv "$line" state)" = on ] || { echo "FAIL: AFR_INIT state=$(fv "$line" state) reason=$(fv "$line" reason)"; rc=1; }
  return "$rc"
}

# present_probe (ruling 22): can the layer present from a queue family of its own, and does that queue run while the
# graphics queue is busy? Runs WITHOUT the layer (the probe disables implicit layers). Needs the desktop session: an xcb
# window through XWayland. present-probe.md explains the verdicts.
step_present_probe() {
  gpu_required
  [ -x "$bin/present_probe" ] || skip "bin/present_probe missing"
  [ -n "${DISPLAY:-}" ] || skip "no X display (\$DISPLAY unset): present_probe needs XWayland"
  export_gpu_a
  local d=$rundir/present-probe rc=0
  mkdir -p "$d"
  AMD_VULKAN_ICD=RADV "$bin/present_probe" --out "$d" --timeout 420 > "$d/stdout.txt" 2>&1 || rc=$?
  grep -E '^(pp_qf[0-9]+_(flags|count|present)|pp_surface(_usage|_usage_transfer_(src|dst)|_present_modes|_current_extent)?|pp_swapchain_usage|pp_tested_(format|present_mode)|pp_window_(extent_matches_request|visible)|pp_device_features_enabled|pp_present_wait|pp_t2_.*_(result|first_error|throttled|fps|sharing_modes_ok|x_only_ok|g_render_x_present_ok)|pp_t3_.*_(n|p50_ms|p95_ms|p99_ms|ratio_x_behind_over_x_alone|x_behind_over_backlog|g_behind_over_backlog|x_behind_late|backlog_slowdown_by_x_pct|batch_calibrated|batch_ms|note)|pp_validation_.*|PRESENT_PROBE_[A-Z_]*)=' "$d/stdout.txt"
  grep -q '^PRESENT_PROBE_VERDICT=' "$d/stdout.txt" || { note "present_probe: no verdict line (exit $rc)"; return 1; }
  note "$(grep -E '^PRESENT_PROBE_VERDICT=' "$d/stdout.txt" | tail -1)"
  [ "$rc" -eq 3 ] && skip "$(grep -E '^PRESENT_PROBE_VERDICT_REASON=' "$d/stdout.txt" | tail -1)"
  return "$rc"
}

# wdb_smoke <label> <scenarios> [--windowed ...] with the environment the caller exported. Judged on SMOKE_RESULT, then
# on the AFR lines (judge_afr <pattern> <exec> <verify> from the environment).
run_afr_smoke() {
  local label=$1 scen=$2
  shift 2
  gpu_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  local s missing=""
  for s in $(echo "$scen" | tr , ' '); do
    "$bin/wdb_smoke" --list 2>/dev/null | awk '{print $1}' | grep -qx "$s" || missing="$missing $s"
  done
  [ -z "$missing" ] || skip "this wdb_smoke has no scenario:$missing (kit built before the AFR scenarios)"
  local d=$rundir/smoke-$label
  mkdir -p "$d"
  # Timed steps set smoke_log_level=info: at debug the layer's pixel scan (and with verify the compare) runs inside the handover
  # and is measured with it (200-400 ms per full-size frame on NVIDIA). The untimed verify steps keep debug.
  export WDB_LOG_DIR=$d WDB_LOG_LEVEL=${smoke_log_level:-debug} WDB_LOG_MAX_MB=256
  echo "wdb_smoke --scenario $scen $* (WDB_LOG_LEVEL=$WDB_LOG_LEVEL WDB_MODE=afr WDB_AFR_EXEC=$WDB_AFR_EXEC WDB_AFR_PATTERN=$WDB_AFR_PATTERN WDB_AFR_VERIFY=$WDB_AFR_VERIFY WDB_TEST_B_EXEC=${WDB_TEST_B_EXEC:-auto}${WDB_TEST_ISOLATE:+ WDB_TEST_ISOLATE=$WDB_TEST_ISOLATE})"
  "$bin/wdb_smoke" --scenario "$scen" --out "$d" --timeout 240 --global-timeout 500 "$@" > "$d/stdout.txt" 2> "$d/stderr.txt"
  local rc=$?
  grep -E '^(SMOKE|DIAG|FAIL|  mismatch|  device)' "$d/stdout.txt" | cut -c1-300
  kit_extent_loud "$label" "$d/stdout.txt" || true   # loud, not a failure here: only the full-size steps depend on the size
  local res
  res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" | tail -1)
  [ -n "$res" ] || { echo "FAIL: no SMOKE_RESULT line (exit $rc)"; tail -5 "$d/stderr.txt"; return 1; }
  note "$res"
  local fails
  fails=$(grep -oE '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
  [ -n "$fails" ] && note "failed: $fails"
  judge_afr "$d" "$WDB_AFR_PATTERN" "$WDB_AFR_EXEC" "$WDB_AFR_VERIFY" || rc=1
  return "$rc"
}

afr_scenarios=afr_clear,afr_draw,afr_inflight

step_smoke_afr_both() { afr_env both ab 1; run_afr_smoke afr-both $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_ab() { afr_env owner ab 0; run_afr_smoke afr-owner-ab $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_b() { afr_env owner b 0; run_afr_smoke afr-owner-b $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_a() { afr_env owner a 0; run_afr_smoke afr-owner-a $afr_scenarios --windowed --frames 120; }
step_smoke_afr_present_both() { afr_env both ab 1; run_afr_smoke afr-present-both present,present_static --windowed --frames 120; }
step_smoke_afr_present_owner() { afr_env owner ab 0; run_afr_smoke afr-present-owner present,present_static --windowed --frames 120; }

# Handover measurement: afr_fullsize asks for a 2560x1440 window and presents 300 frames. Under exec=owner pattern b every frame
# is handed over from B to A; under pattern ab every second one. The extent actually obtained is in the step's output (SMOKE_EXTENT,
# AFR_FULLSIZE) and in the summary's "full-size handover" block. --width / --height can be added by hand to try another size.
# A surface that is not the size asked for voids the measurement: the step FAILs with a loud warning (window_check says so first).
step_smoke_afr_fullsize_b() {
  local rc=0 smoke_log_level=info   # timed: default log level, no verify (smoke_afr_both is the verify step)
  afr_env owner b 0
  run_afr_smoke afr-fullsize-b afr_fullsize --windowed --width 2560 --height 1440 || rc=1
  kit_fullsize_after afr-fullsize-b || rc=1
  return "$rc"
}
step_smoke_afr_fullsize_ab() {
  local rc=0 smoke_log_level=info
  afr_env owner ab 0
  run_afr_smoke afr-fullsize-ab afr_fullsize --windowed --width 2560 --height 1440 || rc=1
  kit_fullsize_after afr-fullsize-ab || rc=1
  return "$rc"
}

# ---- Stage 2b wave 2 (kit_afr_steps.sh): the deferred present, the xfer variant, the transport rungs, the present queue, isolation ----
step_smoke_afr_deferred_d2() { kit_step_deferred 2; }
step_smoke_afr_deferred_d0() { kit_step_deferred 0; }
step_smoke_afr_xfer() { kit_step_xfer; }
step_smoke_afr_gpuload() { kit_step_gpuload; }
step_smoke_afr_tp_dmabuf() { kit_step_transport dmabuf; }
step_smoke_afr_tp_hostptr() { kit_step_transport hostptr; }
step_smoke_afr_tp_memcpy() { kit_step_transport memcpy; }
step_smoke_afr_pq_app() { kit_step_pq app; }
step_smoke_afr_pq_own() { kit_step_pq own; }
# Single-card isolation (WP12): run_stage1.sh's own smoke_mirror_iso step (mirror, every scenario including bda, B in its own VM), then AFR
# on a bda scenario with the same isolation, exec=both with verification and exec=owner: the answer to "can a D3D12 game run AFR on this
# one card". The two summary lines come from kit_iso_block.
step_smoke_mirror_iso() {
  kit_iso_gate
  [ -x "$here/run_stage1.sh" ] || skip "run_stage1.sh missing from the kit"
  WDB_STAGE1_GPUS=${WDB_STAGE2_GPUS:-1} "$here/run_stage1.sh" --step smoke_mirror_iso "$rundir"
}
step_smoke_afr_iso_both() { kit_step_iso_afr both 1; }
step_smoke_afr_iso_owner() { kit_step_iso_afr owner 0; }

step_vkcube_afr() {
  gpu_required
  command -v vkcube >/dev/null 2>&1 || skip "vkcube not installed (package vulkan-tools)"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  afr_env owner ab 0
  export WDB_LOG_DIR=$rundir/vkcube-afr
  mkdir -p "$WDB_LOG_DIR"
  vkcube --c 600 > "$WDB_LOG_DIR/vkcube.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcube.out" | tail -20
  judge_afr "$WDB_LOG_DIR" ab owner 0 || rc=1
  return "$rc"
}

# ---- Stage 2b transport (docs/stage2b/P2-transport.md 10.4) -----------------------------------------------------------
# xfer_probe: the transport protocol outside the layer on two VkDevices of the discrete card (dmabuf, opaque_fd, hostptr,
# both directions, FOREIGN ownership), under VK_LAYER_KHRONOS_validation when it is installed.
step_xfer_probe() {
  gpu_required
  [ -x "$bin/xfer_probe" ] || skip "bin/xfer_probe missing (kit built before the Stage 2b transport)"
  local d=$rundir/xfer-probe rc=0 r dir
  mkdir -p "$d"
  AMD_VULKAN_ICD=RADV "$bin/xfer_probe" --validation > "$d/xfer_probe.out" 2>&1 || rc=$?
  grep -E '^XFER_PROBE|^VALIDATION' "$d/xfer_probe.out" | cut -c1-240
  local radv=1 unavail=""
  case $(kit_driver) in '' | radv | unknown) ;; *) radv=0 ;; esac
  for r in dmabuf opaque_fd hostptr; do
    for dir in b2a a2b; do
      grep -q "^XFER_PROBE rung=$r dir=$dir result=ok " "$d/xfer_probe.out" && continue
      # setup_failed on another driver: the rung cannot be set up there (an answer); a data mismatch is a FAIL everywhere
      if [ "$radv" = 0 ] && grep -qE "^XFER_PROBE rung=$r dir=($dir|-) result=setup_failed " "$d/xfer_probe.out"; then
        echo "UNAVAILABLE on this driver ($(kit_driver)): $r $dir ($(grep -m1 -E "^XFER_PROBE rung=$r dir=($dir|-) result=setup_failed " "$d/xfer_probe.out" | grep -oE 'step=[^ ]+ vk=[^ ]+'))"
        unavail="$unavail $r/$dir"
      else
        echo "FAIL: $r $dir not ok"; rc=1
      fi
    done
  done
  [ -z "$unavail" ] || note "unavailable on this driver:$unavail"
  # the memory types each rung used (p_type= exporter / producer, c_type= importer / consumer; appended 2026-11-18, '-' if never set)
  local types
  types=$(grep -E '^XFER_PROBE rung=[a-z_]+ dir=(b2a|a2b) ' "$d/xfer_probe.out" | grep ' p_type=' |
    sed -E 's/^XFER_PROBE rung=([^ ]+) dir=([^ ]+) .* p_type=([^ ]+) c_type=([^ ]+).*/\1 \2 \3\/\4/' | tr '\n' ',' | sed 's/,$//; s/,/, /g')
  [ -z "$types" ] || note "memory types p/c: $types"
  local sum
  sum=$(grep '^XFER_PROBE_SUMMARY' "$d/xfer_probe.out" | tail -1)
  note "${sum#XFER_PROBE_SUMMARY }"
  case $sum in
    *validation=1*) case $sum in *" vuids=0 "* | *" vuids=0") ;; *) echo "FAIL: validation messages: $sum"; rc=1 ;; esac ;;
    *) note "validation layer not installed: protocol not validated" ;;
  esac
  return "$rc"
}

# xfer_select: vkcheck under afr: the device-creation self-test must choose dmabuf on RADV, from a cached system-memory exporter
# (HOST_VISIBLE|HOST_CACHED, not DEVICE_LOCAL: type 5 on RADV, 3 on NVIDIA; checked by flags on every driver).
kit_memflag() { case "|$1|" in *"|$2|"*) return 0 ;; esac; return 1; }  # kit_memflag <A flags as logged, e.g. HV|HC|HCH> <flag>
step_xfer_select() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  afr_env owner ab 0
  export WDB_LOG_DIR=$rundir/xfer-select WDB_LOG_LEVEL=debug
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$? logs line
  logs=$(find "$WDB_LOG_DIR" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | sort)
  [ -n "$logs" ] || { echo "no layer-vkcheck-*.log in $WDB_LOG_DIR"; note "NO layer log"; return 1; }
  # shellcheck disable=SC2086
  grep -hE ' (AFR_XFER|AFR_XFER_SELFTEST|AFR_XFER_CHANNEL|AFR_INIT|MIRROR_DEVICE_CREATE) ' $logs | cut -c1-300
  # shellcheck disable=SC2086
  line=$(grep -h ' AFR_XFER dev=' $logs | head -1)
  [ -n "$line" ] || { echo "FAIL: no AFR_XFER line (kit built before the Stage 2b transport, or AFR off)"; note "no AFR_XFER"; return 1; }
  note "rung=$(fv "$line" rung) basis=$(fv "$line" basis) handle=$(fv "$line" handle) dmabuf=$(fv "$line" dmabuf) hostptr=$(fv "$line" hostptr) host_align=$(fv "$line" host_align)"
  local radv=1
  case $(kit_driver) in '' | radv | unknown) ;; *) radv=0 ;; esac
  if [ "$radv" = 1 ]; then
    for kv in rung=dmabuf basis=dmabuf_selftest handle=dma_buf foreign=1 export_mem=cached dmabuf=ok hostptr=ok; do
      case " $line " in *" $kv "*) ;; *) echo "FAIL: AFR_XFER lacks $kv"; rc=1 ;; esac
    done
  else
    # the RADV expectation (dmabuf from a cached GTT exporter) is not this driver's: what the self-test chose IS the answer
    echo "driver $(kit_driver): the self-test's choice is recorded, not judged (RADV expects rung=dmabuf basis=dmabuf_selftest export_mem=cached): ${line#* AFR_XFER }" | cut -c1-300
    case " $line " in *" dmabuf=ok "*) ;; *) echo "UNAVAILABLE on this driver ($(kit_driver)): dmabuf=$(fv "$line" dmabuf), the transport uses rung $(fv "$line" rung)" ;; esac
  fi
  # shellcheck disable=SC2086
  line=$(grep -h ' AFR_XFER_SELFTEST .*rung=dmabuf ' $logs | head -1)
  # The exporter must be a cached system-memory type: HOST_VISIBLE and HOST_CACHED, not DEVICE_LOCAL (RADV 9070 XT: type 5, GTT
  # cached; NVIDIA 615: type 3). Judged on the type's flags from the run's own MIRROR_ICD_DIAG memtype line, never on its index.
  local pt flags
  pt=$(fv "$line" p_type)
  # shellcheck disable=SC2086
  flags=$(grep -h " MIRROR_ICD_DIAG memtype idx=$pt " $logs 2>/dev/null | head -1 | grep -oE ' A=[^ /]*' | cut -d= -f2)
  note "selftest dmabuf: result=$(fv "$line" result) p_type=$pt (A flags ${flags:-?}) c_type=$(fv "$line" c_type) us=$(fv "$line" us)"
  if [ "$(fv "$line" result)" = ok ]; then
    if [ -z "$flags" ]; then
      echo "FAIL: no MIRROR_ICD_DIAG memtype idx=$pt line: the exporter type's flags are unknown"; rc=1
    elif kit_memflag "$flags" DL; then
      echo "FAIL: dmabuf exporter type $pt is DEVICE_LOCAL ($flags); expected a cached system-memory type (HV|HC|HCH)"; rc=1
    elif kit_memflag "$flags" HV && kit_memflag "$flags" HCH; then
      echo "ok: dmabuf exporter type $pt is cached system memory ($flags)"
    else
      echo "FAIL: dmabuf exporter type $pt is $flags, expected HOST_VISIBLE and HOST_CACHED (HV|HC|HCH)"; rc=1
    fi
  elif [ "$radv" = 1 ]; then
    echo "FAIL: the dmabuf self-test did not pass (result=$(fv "$line" result))"; rc=1
  fi
  # shellcheck disable=SC2086
  grep -h ' MIRROR_DEVICE_CREATE ' $logs | head -1 | grep -qE 'internal_added=[^ ]*VK_EXT_queue_family_foreign( |$)' \
    || { echo "FAIL: MIRROR_DEVICE_CREATE internal_added does not end with VK_EXT_queue_family_foreign"; rc=1; }
  return "$rc"
}

# dep_recon (Stage 2b P5, docs/AFR.md section 14): the dependency recon on its fixture, on the real card. dep_history under
# mirror (b_exec=full: the scenario has no device addresses) and under afr exec=owner pattern ab, WDB_AFR_REPORT=1: every
# DEP_EXPECT key must equal the layer's AFR_DEP of the same frame (dep_expect_check.py, the bench's comparison; the scenario
# computes RADV's requirement sizes and memory types itself), no unresolved or dropped events, the destroy-time classes. The
# measure-only run on a real game is a manual step (AFR_RUNBOOK.md).
step_dep_recon() {
  gpu_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  "$bin/wdb_smoke" --list 2>/dev/null | awk '{print $1}' | grep -qx dep_history || skip "this wdb_smoke has no dep_history (kit built before Stage 2b P5)"
  command -v python3 >/dev/null 2>&1 && [ -f "$here/dep_expect_check.py" ] || skip "python3 or dep_expect_check.py missing"
  local rc=0 label mode d out t n c
  for label in mirror owner-ab; do
    if [ "$label" = mirror ]; then
      afr_env both ab 0
      export WDB_MODE=mirror
    else
      afr_env owner ab 0
    fi
    export WDB_AFR_REPORT=1 WDB_AFR_REPORT_PERIOD_S=0
    d=$rundir/dep-recon-$label
    mkdir -p "$d"
    export WDB_LOG_DIR=$d WDB_LOG_LEVEL=info
    "$bin/wdb_smoke" --scenario dep_history --windowed --frames 60 --out "$d" --timeout 240 > "$d/stdout.txt" 2> "$d/stderr.txt" || { echo "FAIL: $label: wdb_smoke exited non-zero"; rc=1; }
    grep -E '^(SMOKE|dep_history:)' "$d/stdout.txt" | cut -c1-200
    out=$(python3 "$here/dep_expect_check.py" "$d/stdout.txt" "$d"/layer-*.log 2>&1) || { echo "FAIL: $label: DEP_EXPECT differs from AFR_DEP"; rc=1; }
    printf '%s\n' "$out" | head -10
    note "$label: $(printf '%s\n' "$out" | tail -1)"
    t=$(grep -h ' AFR_DEP_TOTAL .*why=destroy' "$d"/layer-*.log | tail -1)
    [ -n "$t" ] || { echo "FAIL: $label: no AFR_DEP_TOTAL why=destroy"; rc=1; }
    [ "$(fv "$t" unresolved)" = 0 ] && [ "$(fv "$t" dropped_ev)" = 0 ] || { echo "FAIL: $label: unresolved=$(fv "$t" unresolved) dropped_ev=$(fv "$t" dropped_ev)"; rc=1; }
    for n in dep_hist0:persistent dep_acc:persistent dep_partial:persistent dep_uav:uav dep_unknown:unknown dep_baked:cache; do
      c=$(grep -h " AFR_DEP_TOP .*why=destroy .* name=\"${n%%:*}\" " "$d"/layer-*.log | head -1)
      [ "$(fv "$c" class)" = "${n##*:}" ] || { echo "FAIL: $label: ${n%%:*} class=$(fv "$c" class), expected ${n##*:}"; rc=1; }
    done
    grep -h ' AFR_DEP_FEND ' "$d"/layer-*.log | cut -c1-200
  done
  unset WDB_AFR_REPORT WDB_AFR_REPORT_PERIOD_S
  return "$rc"
}

# xfer_bench: the in-layer transfer benchmark at 1440p and 2160p, cached exporter then write-combined (T3's measurement).
step_xfer_bench() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  local rc=0 mem d logs
  for mem in cached wc; do
    afr_env owner ab 0
    d=$rundir/xfer-bench-$mem
    export WDB_LOG_DIR=$d WDB_LOG_LEVEL=info WDB_TEST_XFER_BENCH=2560x1440,3840x2160 WDB_TEST_XFER_MEM=$mem
    mkdir -p "$d"
    "$bin/vkcheck" > "$d/vkcheck.out" 2>&1 || { echo "vkcheck exited $? ($mem)"; rc=1; }
    logs=$(find "$d" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | sort)
    [ -n "$logs" ] || { echo "FAIL: no layer log ($mem)"; rc=1; continue; }
    echo "-- export_mem=$mem"
    # shellcheck disable=SC2086
    grep -h ' AFR_XFER_BENCH ' $logs | sed 's/.* AFR_XFER_BENCH //' | awk '{
      for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
      printf "  %-8s %-4s %-10s %-28s total_p50_us=%-7s p99=%-7s produce=%-6s host=%-6s consume=%-6s gbps=%-6s check=%s\n",
             v["rung"], v["dir"], v["extent"], v["format"], v["total_p50_us"], v["total_p99_us"], v["produce_p50_us"], v["host_p50_us"],
             v["consume_p50_us"], v["gbps"], v["check"] }' | tee "$d/table.txt"
    # shellcheck disable=SC2086
    if grep -hE ' AFR_XFER_BENCH .*(result=fail|check=mismatch)' $logs | cut -c1-240 | grep .; then
      # on another driver a transfer that cannot be set up (result=fail) is an answer; a data mismatch is a FAIL everywhere
      if case $(kit_driver) in '' | radv | unknown) false ;; *) ! grep -qh ' AFR_XFER_BENCH .*check=mismatch' $logs ;; esac; then
        echo "UNAVAILABLE on this driver ($(kit_driver)): the $mem transfer bench could not run (lines above); not a failure"
      else
        echo "FAIL: a bench transfer failed ($mem)"; rc=1
      fi
    fi
    # shellcheck disable=SC2086
    note "$mem: $(grep -h ' AFR_XFER_BENCH .*rung=dmabuf dir=b2a extent=2560x1440 format=VK_FORMAT_R8G8B8A8_UNORM' $logs | grep -oE 'total_p50_us=[0-9]+' | head -1 | sed 's/^/dmabuf b2a 1440p rgba8 /')"
  done
  return "$rc"
}

# Kernel messages for the session window: dmesg (sudo -n, else unprivileged when dmesg_restrict allows) and journalctl -k.
collect_kernel() {  # collect_kernel <rundir> <tag>
  local r=$1 tag=$2 d since how="" nvl=""
  d=$r/kernel
  mkdir -p "$d"
  since=$(cat "$r/.started_epoch" 2>/dev/null || echo "")
  # The redirect is meant to run as the user: only dmesg itself is privileged.
  # shellcheck disable=SC2024
  if command -v sudo >/dev/null 2>&1 && timeout 20 sudo -n dmesg > "$d/dmesg-$tag.raw" 2>/dev/null; then
    how="sudo -n"
  elif timeout 20 dmesg > "$d/dmesg-$tag.raw" 2>/dev/null; then
    how="unprivileged"
  else
    how="not permitted (dmesg_restrict and no passwordless sudo)"
    : > "$d/dmesg-$tag.raw"
  fi
  kit_kernel_amdgpu "$d/dmesg-$tag.raw" "$d" "$tag" "$since"
  nvl=$(kit_kernel_nvidia "$d/dmesg-$tag.raw" "$d" "$tag" "$since")
  rm -f "$d/dmesg-$tag.raw"
  # not permitted: nothing was read, and "0 lines" would read as clean (the journal lines below are the evidence then)
  case $how in
    "not permitted"*) echo "[$tag] dmesg: $how; amdgpu lines: unreadable (see journalctl -k below)$nvl" | tee -a "$d/README.txt" ;;
    *) echo "[$tag] dmesg: $how; amdgpu lines: $(wc -l < "$d/dmesg-amdgpu-$tag.txt" | tr -d ' ')$nvl" | tee -a "$d/README.txt" ;;
  esac
  if ! command -v journalctl >/dev/null 2>&1; then
    echo "[$tag] journalctl: not available" | tee -a "$d/README.txt"
  elif [ -n "$since" ] && timeout 60 journalctl -k --no-pager -o short-iso-precise --since "@$since" > "$d/journal-kernel-$tag.txt" 2>"$d/journal-kernel-$tag.err"; then
    echo "[$tag] journalctl -k since $(date -d "@$since" 2>/dev/null || echo "@$since"): $(wc -l < "$d/journal-kernel-$tag.txt" | tr -d ' ') lines" | tee -a "$d/README.txt"
  else
    echo "[$tag] journalctl -k: failed ($(head -1 "$d/journal-kernel-$tag.err" 2>/dev/null))" | tee -a "$d/README.txt"
  fi
}

step_kernel() {
  collect_kernel "$rundir" auto
  note "$(grep -m1 '^\[auto\] dmesg:' "$rundir/kernel/README.txt")"
}


# ---- summary: the RADV-sensitive outcomes ----------------------------------------------------------
# afr_outcome <label> <files...>: one block of key=value facts from the AFR lines of a run (see AFR_RUNBOOK.md "summary.txt").
afr_outcome() {
  local label=$1
  shift
  local files=() f
  for f in "$@"; do [ -f "$f" ] && files+=("$f"); done
  if [ ${#files[@]} -eq 0 ]; then
    printf '  %-20s (no output: step skipped or failed before the layer ran)\n' "$label"
    return
  fi
  local init icd topo st state reason n_on n_off
  init=$(grep -h ' AFR_INIT ' "${files[@]}" 2>/dev/null | head -1)
  icd=$(grep -h ' MIRROR_ICD ' "${files[@]}" 2>/dev/null | head -1)
  topo=$(grep -h ' MIRROR_TOPOLOGY ' "${files[@]}" 2>/dev/null | head -1)
  if [ -z "$init" ]; then
    printf '  %-20s no AFR_INIT (%s)\n' "$label" "$(grep -h ' MIRROR_FALLBACK ' "${files[@]}" 2>/dev/null | head -1 | grep -oE 'reason=[^ ]+' || true)"
    return
  fi
  n_on=$(grep -h ' AFR_INIT ' "${files[@]}" | grep -c 'state=on')
  n_off=$(grep -h ' AFR_INIT ' "${files[@]}" | grep -c 'state=off')
  st=$(afr_stats_line "${files[0]}")
  # the state AFR ended in: any process with an AFR_OFF line, else the last AFR_STATS
  state=on reason=-
  if [ "$n_off" -gt 0 ]; then
    state=off reason=$(fv "$(grep -h ' AFR_INIT ' "${files[@]}" | grep 'state=off' | head -1)" reason)
  elif grep -qh ' AFR_OFF ' "${files[@]}" 2>/dev/null; then
    state=off reason=$(fv "$(grep -h ' AFR_OFF ' "${files[@]}" | head -1)" reason)
  fi
  printf '  %-20s afr=%s reason=%s pattern=%s exec=%s handover=%s verify=%s (AFR_INIT on=%s off=%s)\n' "$label" "$state" "$reason" \
    "$(fv "$init" pattern)" "$(fv "$init" exec)" "$(fv "$init" handover)" "$(fv "$init" verify)" "$n_on" "$n_off"
  printf '  %-20s frames=%s frames_a=%s frames_b=%s owner_forced_a=%s swapchains=%s\n' "" "$(afr_sum frames "${files[@]}")" \
    "$(afr_sum frames_a "${files[@]}")" "$(afr_sum frames_b "${files[@]}")" "$(afr_sum owner_forced_a "${files[@]}")" "$(afr_sum swapchains "${files[@]}")"
  printf '  %-20s handovers=%s handover_fail=%s verify_ok=%s verify_mismatch=%s\n' "" "$(afr_sum handovers "${files[@]}")" \
    "$(afr_sum handover_fail "${files[@]}")" "$(afr_sum verify_ok "${files[@]}")" "$(afr_sum verify_mismatch "${files[@]}")"
  printf '  %-20s handover_us p50=%s p99=%s max=%s (worst process); wait_us_avg=%s copy_us_avg=%s\n' "" "$(afr_max handover_us_p50 "${files[@]}")" \
    "$(afr_max handover_us_p99 "${files[@]}")" "$(afr_max handover_us_max "${files[@]}")" "$(afr_max handover_wait_us_avg "${files[@]}")" "$(afr_max handover_copy_us_avg "${files[@]}")"
  printf '  %-20s a_cbs_skipped=%s b_cbs_skipped=%s cbs_both=%s cbs_b_incomplete=%s\n' "" "$(afr_sum a_cbs_skipped "${files[@]}")" \
    "$(afr_sum b_cbs_skipped "${files[@]}")" "$(afr_sum cbs_both "${files[@]}")" "$(afr_sum cbs_b_incomplete "${files[@]}")"
  kit_premortem_lines "" "${files[@]}"
  grep -h ' AFR_OFF ' "${files[@]}" 2>/dev/null | head -2 | cut -c1-200 | sed "s/^[0-9]* T[^ ]* [A-Z]* /  $(printf '%-20s' '') /"
  grep -hoE 'MIRROR_B_(DEGRADED|LOST) reason=[^ ]+ what=[^ ]+' "${files[@]}" 2>/dev/null | head -2 | sed "s/^/  $(printf '%-20s' '') /"
  [ -n "$topo" ] && printf '  %-20s topology=%s b_exec=%s icd_path=%s build_id=%s\n' "" "$(fv "$topo" topology)" "$(fv "$topo" b_exec)" \
    "$(fv "$icd" icd_path)" "$(fv "$icd" build_id)"
  kit_addr_space "${files[@]}" | sed "s/^/  $(printf '%-20s' '') /"
  return 0
}

write_outcomes() {  # write_outcomes <rundir>
  local r=$1 v
  echo
  echo "AFR outcomes on $(kit_driver_label) (one card: A and B are two VkDevices on the same GPU; counts are summed over the processes of a step,"
  echo "percentiles are the worst process; 'afr=off' with its reason is the first thing to read):"
  afr_outcome vkcheck "$r"/vkcheck/layer-vkcheck-*.log
  for v in afr-both afr-owner-ab afr-owner-b afr-owner-a afr-present-both afr-present-owner afr-fullsize-b afr-fullsize-ab ${kit_wave2_labels:-}; do
    afr_outcome "smoke-$v" "$r/smoke-$v"/layer-*.log
  done
  afr_outcome vkcube-afr "$r"/vkcube-afr/layer-*.log
  v=$(grep -h ' AFR_XFER dev=' "$r"/xfer-select/layer-*.log 2>/dev/null | head -1 | sed 's/.* AFR_XFER //')
  echo "  transport (xfer_select): ${v:-no AFR_XFER line}"
  [ -f "$r/xfer-bench-cached/table.txt" ] && { echo "  transport bench, cached exporter:"; cat "$r/xfer-bench-cached/table.txt"; }
  [ -f "$r/xfer-bench-wc/table.txt" ] && { echo "  transport bench, write-combined exporter:"; cat "$r/xfer-bench-wc/table.txt"; }
  echo
  echo "wdb_smoke results (failed and skipped scenarios, then each distinct failure reason with its count):"
  local d res
  for v in afr-both afr-owner-ab afr-owner-b afr-owner-a afr-present-both afr-present-owner afr-fullsize-b afr-fullsize-ab ${kit_wave2_labels:-}; do
    d=$r/smoke-$v
    [ -d "$d" ] || continue
    res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" 2>/dev/null | tail -1)
    printf '  %-20s %s\n' "$v" "${res:-no result}"
    res=$(grep -oE '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" 2>/dev/null | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
    [ -n "$res" ] && printf '  %-20s failed: %s\n' "" "$res"
    grep -E '^SMOKE scenario=[a-z_]+ result=skip' "$d/stdout.txt" 2>/dev/null | sed -E 's/^SMOKE scenario=([a-z_]+) result=skip reason=("[^"]*"|[^ ]*).*/\1 \2/' \
      | sed "s/^/  $(printf '%-20s' '') skipped: /" | cut -c1-200
    grep -E '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" 2>/dev/null | grep -oE 'reason=("[^"]*"|[^ ]*)' | cut -c1-160 | sort | uniq -c | sort -rn | head -3 \
      | sed "s/^ */  $(printf '%-20s' '') x/"
  done
  echo
  echo "present_probe (ruling 22: the layer's own present queue on A; no WDB layer; compositor latency not measured):"
  if [ -s "$r/present-probe/stdout.txt" ]; then
    grep -E '^PRESENT_PROBE_(VERDICT|VERDICT_REASON|SUMMARY)=' "$r/present-probe/stdout.txt" | cut -c1-2000 | sed 's/^/  /'
    v=$(sed -n 's/^PRESENT_PROBE_VERDICT=//p' "$r/present-probe/stdout.txt" | tail -1)
    echo "  => $(kit_probe_meaning "$v")"
  else
    echo "  [not run]"
  fi
  fullsize_summary "$r"
  kit_wave2_outcomes "$r" 1
  return 0
}

# fullsize_summary <rundir>: one block per afr_fullsize step: the extent the swapchain got (flagged when it is not the size that was
# asked for), megabytes per frame, the layer's handover_us percentiles in milliseconds, and megabytes per second (the frame size
# over the p50 / p99 / max handover time: what the handover moved, not what the link can do).
fullsize_summary() {
  local r=$1 v
  echo
  echo "Full-size handover (afr_fullsize at 2560x1440: 300 frames; every frame is handed over under pattern b, every second one under ab; MB = 2^20 bytes):"
  for v in afr-fullsize-b afr-fullsize-ab; do kit_fullsize_block "$v" "$r/smoke-$v"; done
  return 0
}

# ---- Manual steps ------------------------------------------------------------------------------
# Real games on one card. Each run has its own log directory below the run directory and its own launch line (one line each, into
# Steam > the game > Properties > General > Launch Options). Which of them are worth running depends on the automatic steps: the
# layer's knob list (knobs.txt) and the isolation verdict (iso-afr-both.verdict) are read here.
manual_steps() {
  local r=$1 mh="MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf" common rep="" iso=""
  common="WDB_ENABLE=1 ${ga_opt}WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 AMD_VULKAN_ICD=RADV"
  if [ ! -s "$r/knobs.txt" ]; then rep="unknown (the layer_knobs step did not run): try it; if the layer does not know WDB_AFR_REPORT the run only measures mirror mode"
  elif grep -qx WDB_AFR_REPORT "$r/knobs.txt"; then rep=yes
  else rep=no; fi
  case $(kit_driver) in '' | radv | unknown) ;; *) iso=driver ;; esac
  kit_with_isolation || iso=off  # ruling 62: no isolation line without --with-isolation
  if [ "$iso" = driver ] || [ "$iso" = off ]; then :
  elif kit_iso_afr_ok "$r"; then iso=yes
  elif [ -f "$r/iso-afr-both.verdict" ]; then iso=no
  else iso=unknown; fi
  cat <<EOT
================================================================================
NEXT (optional): real games on ONE card. Four runs, each with its own log directory below $r and its own launch line.
Before each run, in a terminal:   $bin/gpu_log.sh <that run's directory>   (Ctrl-C after quitting the game). Steam > the game >
Properties > General > Launch Options (one line). Run each game once WITHOUT the layer first (note its frame rate), then with it.
What to write down for every run, in $r/notes.txt: the game and the run name, frame rate without the layer and with it (Steam's
in-game FPS counter is enough), any artefact (flicker, stale or ghosting textures, black frames, wrong lighting), any crash or
hang and the time. Unusual lines to look for are named below.

--------------------------------------------------------------------------------
RUN 0 (the original step, optional): Darktide (Steam app $APPID) in plain AFR: on RADV expected AFR_OFF reason=record_only (B only records
on one card), the game on A as in mirror mode; on another driver read MIRROR_TOPOLOGY (SameIso b_exec=full: AFR may stay on). Directory $r/d1-afr. Reach the Mourningstar and play 2 minutes.
WDB_ENABLE=1 ${ga_opt}WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/d1-afr AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/d1-afr,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/d1-afr VKD3D_DEBUG=warn %command%
Do NOT add WDB_TEST_B_EXEC=full for the game: with B executing in one VM, buffer-device-address work would write into A's buffers.

--------------------------------------------------------------------------------
RUN (a): a 64-bit Direct3D 11 game on Proton 10.0 (ruling 26; docs/stage2b/background/dxvk-on-wdb.md section 7).
Game: single player, DX11 renderer selected, an older forward renderer without TAA / DLSS / FSR 2+ / motion blur, ideally standing in a
static scene (pause menu over the 3D world, a benchmark scene); no anti-cheat. It must be 64-bit: 'file <game dir>/<Game>.exe' says
PE32+ (a PE32 game runs 32-bit and never loads the layer; then no layer-*.log has 'process filter: ACTIVE').
Steam > the game > Properties > Compatibility > Force "Proton 10.0-4" (any 10.0-x, or 9.0-x: its DXVK has no buffer device addresses either;
NOT 11.0 or Experimental: their DXVK needs device addresses and cannot run AFR on one card). Neither installed: Steam > Library > Tools >
"Proton 10.0" > Install, or skip RUN (a) (optional). Replace <Game>.exe with the executable's name as it shows in ps under Proton.
Run (a1), $r/g1-dx11-both: AFR with both devices executing everything and every B frame compared with A's (the oracle), 2-3 minutes in the scene:
$common WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab WDB_PROCESS=<Game>.exe WDB_LOG_DIR=$r/g1-dx11-both DXVK_LOG_LEVEL=info DXVK_LOG_PATH=$r/g1-dx11-both PROTON_LOG=1 PROTON_LOG_DIR=$r/g1-dx11-both %command%
Run (a2), $r/g1-dx11-owner: real AFR, B renders every second frame alone (only if (a1) showed verify_mismatch=0):
$common WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_PROCESS=<Game>.exe WDB_LOG_DIR=$r/g1-dx11-owner DXVK_LOG_LEVEL=info DXVK_LOG_PATH=$r/g1-dx11-owner PROTON_LOG=1 PROTON_LOG_DIR=$r/g1-dx11-owner %command%
Do NOT add WDB_TEST_B_EXEC (the point is what the layer decides: expect 'bda_app=0 b_exec=full' in MIRROR_TOPOLOGY) or WDB_TEST_MEM. MangoHud
is left off (it crashes at exit on this machine). If (a2) flickers, also try WDB_AFR_PATTERN=b for 30 seconds: stale data is then obvious.
Look for, in the game's layer log: AFR_INIT state=on; AFR_SWAPCHAIN with proxy=ok and the game's extent; the last AFR_STATS (frames_b > 0,
handovers = frames_b, handover_fail=0, cbs_b_incomplete=0; (a1) verify_ok > 0 and verify_mismatch=0 with the first AFR_VERIFY ... result=mismatch
line if not; (a2) a_cbs_skipped / b_cbs_skipped, handover_us_p50 / p99, app_present_us_p99); any AFR_OFF; MIRROR_DROPS, MIRROR_B_DEGRADED; DXVK's own
log ($r/g1-dx11-*/<Game>_d3d11.log: DXVK version, 'Enabled device extensions', any 'err:' line). Say in notes.txt what the screen showed
(steady, flicker in textures, flicker in lighting or exposure, black frames).

--------------------------------------------------------------------------------
RUN (b): Darktide, measure only: the dependency report (B only records on one card; nothing is routed). Directory $r/g2-report.
EOT
  case $rep in
    yes)
      cat <<EOT
The layer in this kit knows WDB_AFR_REPORT. Reach the Mourningstar and play 5 minutes on a fixed route (the same route each time if you repeat it).
WDB_ENABLE=1 ${ga_opt}WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_AFR_REPORT=1 WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/g2-report AMD_VULKAN_ICD=RADV PROTON_LOG=1 PROTON_LOG_DIR=$r/g2-report VKD3D_DEBUG=warn %command%
Look for AFR_DEP_INIT, AFR_DEP_TOTAL (periodic and at exit: dropped_ev and unresolved near 0) and AFR_DEP_TOP (the largest persistent resources) in the
layer log; --finish runs tools/log2summary.py over the logs (SUMMARY.md: its dependency section and verdict, when this kit's version has one). Write down the frame rate against the same
scene without the layer (the report must cost under about 5 %), and whether TAA or an upscaler was on.
EOT
      ;;
    no)
      cat <<EOT
SKIPPED: the layer in this kit does not list WDB_AFR_REPORT in its knob list (it was built before the dependency recon). Use a newer kit.
EOT
      ;;
    *)
      cat <<EOT
Not known whether this kit's layer has WDB_AFR_REPORT (the layer_knobs step did not run). If it does, add WDB_AFR_REPORT=1 to the Run 0 line with
WDB_MODE=mirror in place of afr and WDB_LOG_DIR=$r/g2-report; if the layer ignores the unknown name nothing is lost.
EOT
      ;;
  esac
  if [ "$iso" = off ]; then
    cat <<EOT

--------------------------------------------------------------------------------
RUN (c): SKIPPED: $kit_iso_off_reason. No launch line is printed for it.
EOT
  else
    cat <<EOT

--------------------------------------------------------------------------------
$(kit_isolation_warning)
RUN (c): Darktide (a Direct3D 12 game) through AFR on one card with B in its own VM (WDB_TEST_ISOLATE=got), both devices executing
everything and every B frame compared. Directory $r/g3-d3d12-iso.
EOT
  fi
  case $iso in
    off) ;;
    yes)
      cat <<EOT
The automatic isolation steps passed (iso-afr-both.verdict: $(cut -c1-150 "$r/iso-afr-both.verdict")). Play 3 minutes in the Mourningstar.
WDB_ENABLE=1 ${ga_opt}WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab WDB_TEST_ISOLATE=got WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/g3-d3d12-iso AMD_VULKAN_ICD=RADV PROTON_LOG=1 PROTON_LOG_DIR=$r/g3-d3d12-iso VKD3D_DEBUG=warn %command%
Do NOT add WDB_TEST_B_EXEC: isolation is what lets the layer run B for a game that uses device addresses. Look for MIRROR_ISOLATE result=ok,
MIRROR_TOPOLOGY topology=SameIso b_exec=full, AFR_INIT state=on, then the last AFR_STATS (verify_ok > 0, verify_mismatch=0, handover_fail=0)
and any AFR_OFF reason. Write the frame rate down after the first minute. Only if this run is clean, repeat with WDB_AFR_EXEC=owner (no verify) in $r/g3-d3d12-owner.
EOT
      ;;
    driver)
      cat <<EOT
NOT POSSIBLE on this driver: $(kit_iso_meaning "$(kit_driver)"). Do RUN 0 for this game instead and read its MIRROR_TOPOLOGY line: SameIso b_exec=full means the layer's replay probe said yes and AFR stays on; SameShared means measure-only and AFR switches itself off (AFR_OFF reason=record_only). Either is a valid answer; write down which.
EOT
      ;;
    no)
      cat <<EOT
NOT RECOMMENDED: the automatic isolation steps did not pass ($(cut -c1-200 "$r/iso-afr-both.verdict")). Read the 'Single-card isolation' block of
summary.txt first; without isolation B only records for this game and AFR switches itself off (RUN 0).
EOT
      ;;
    *)
      cat <<EOT
Not decided: the isolation steps (smoke_afr_iso_both) did not produce a verdict in this run (skipped or not reached). If you want it anyway, the line
is the one above for isolation 'yes' (WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab WDB_TEST_ISOLATE=got, no WDB_TEST_B_EXEC).
EOT
      ;;
  esac
  cat <<EOT

--------------------------------------------------------------------------------
FINISH (collects the game logs and the kernel log, writes SUMMARY.md and REPORT.md (tools/kit_report.py: one verdict per step), re-tars;
prints the file to send back):
  $self --finish $r
Then remove the launch option (the layer stays inactive without WDB_ENABLE=1); ./uninstall.sh removes it completely.
================================================================================
EOT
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

game_outcomes() {  # game_outcomes <rundir>: what the game run logged (process filter ACTIVE logs only)
  local r=$1 f st
  echo
  echo "Game runs (layer logs with 'process filter: ACTIVE'):"
  while IFS= read -r f; do
    head -c 4194304 "$f" 2>/dev/null | grep -q 'process filter: ACTIVE' || continue
    echo "  ${f#"$r"/}"
    afr_outcome game "$f" | sed 's/^/  /'
    st=$(grep -h 'MIRROR_STATS ' "$f" | tail -1)
    [ -n "$st" ] && echo "    final MIRROR_STATS: b_state=$(field "$st" b_state) b_exec=$(field "$st" b_exec) a_submits=$(field "$st" a_submits) b_submits=$(field "$st" b_submits) device_lost_a=$(field "$st" device_lost_a) device_lost_b=$(field "$st" device_lost_b)"
    grep -q 'LOG_TRUNCATED' "$f" && echo "    log truncated (WDB_LOG_MAX_MB)"
  done < <(find "$r" -name 'layer-*.log' 2>/dev/null | sort)
  return 0
}

do_finish() {
  local r=${1%/}
  [ -d "$r" ] || { echo "run_stage2: $r is not a directory" >&2; exit 2; }
  if [ -f "$HOME/steam-$APPID.log" ]; then
    mkdir -p "$r/stray"
    cp "$HOME/steam-$APPID.log" "$r/stray/" && echo "copied \$HOME/steam-$APPID.log into $r/stray/ (a Proton log outside the run dirs)"
  fi
  local n=0 total=0 f
  while IFS= read -r f; do
    total=$((total + 1))
    if head -c 4194304 "$f" 2>/dev/null | grep -q 'process filter: ACTIVE'; then
      n=$((n + 1))
      echo "game layer log (process filter ACTIVE): $f"
    fi
  done < <(find "$r" -name 'layer-*.log' 2>/dev/null | sort)
  echo "layer logs in the run dir: $total, with the process filter ACTIVE: $n"
  find "$r" -name 'steam-*.log' | sed 's/^/proton log: /'
  collect_kernel "$r" finish
  if command -v python3 >/dev/null 2>&1 && [ -f "$here/log2summary.py" ]; then
    if timeout -k 10 600 python3 "$here/log2summary.py" "$r" -o "$r/SUMMARY.md" > "$r/log2summary.out" 2>&1; then
      echo "SUMMARY.md written ($(wc -l < "$r/SUMMARY.md" | tr -d ' ') lines)"
    else
      echo "log2summary.py failed (see $r/log2summary.out)"
    fi
  else
    echo "python3 (or log2summary.py) not available: SUMMARY.md not written; the logs are in the tarball"
  fi
  {
    echo
    echo "finish: $(date -u +%Y-%m-%dT%H:%M:%SZ) (layer logs $total, game logs $n)"
    game_outcomes "$r"
    echo "kernel:"
    awk '!seen[$0]++ {print "  " $0}' "$r/kernel/README.txt" 2>/dev/null
    kit_xid_alert "$r"
  } >> "$r/summary.txt"
  # REPORT.md: one verdict per step and the numbers that matter (tools/kit_report.py ships in the kit; python 3 standard library only).
  # After the game outcomes are in summary.txt, so the report sees them.
  kit_write_report "$r" "$here"
  du -sh "$r" | sed 's/^/run dir size: /'
  local tb
  tb=$(make_tarball "$r") || { echo "run_stage2: tar failed" >&2; exit 1; }
  echo
  echo "SEND THIS FILE BACK: $tb ($(du -h "$tb" | cut -f1))"
}

# ---- Dispatch ---------------------------------------------------------------------------------
gpu_mode_flag=""
while :; do
  case ${1:-} in
    --single-gpu | --dual-gpu) gpu_mode_flag=${1#--} ;;
    --with-isolation) export KIT_WITH_ISOLATION=1 ;;  # ruling 62: the isolation steps run only with this option
    *) break ;;
  esac
  shift
done
if [ "${KIT_WITH_ISOLATION:-0}" = 1 ] && [ "${1:-}" != --step ]; then kit_isolation_warning; fi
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
      vkcheck) step_vkcheck ;;
      present_probe) step_present_probe ;;
      smoke_afr_both) step_smoke_afr_both ;;
      smoke_afr_owner_ab) step_smoke_afr_owner_ab ;;
      smoke_afr_owner_b) step_smoke_afr_owner_b ;;
      smoke_afr_owner_a) step_smoke_afr_owner_a ;;
      smoke_afr_present_both) step_smoke_afr_present_both ;;
      smoke_afr_present_owner) step_smoke_afr_present_owner ;;
      smoke_afr_fullsize_b) step_smoke_afr_fullsize_b ;;
      smoke_afr_fullsize_ab) step_smoke_afr_fullsize_ab ;;
      layer_knobs) step_layer_knobs ;;
      window_check) step_window_check ;;
      smoke_afr_deferred_d2) step_smoke_afr_deferred_d2 ;;
      smoke_afr_deferred_d0) step_smoke_afr_deferred_d0 ;;
      smoke_afr_xfer) step_smoke_afr_xfer ;;
      smoke_afr_gpuload) step_smoke_afr_gpuload ;;
      smoke_afr_tp_dmabuf) step_smoke_afr_tp_dmabuf ;;
      smoke_afr_tp_hostptr) step_smoke_afr_tp_hostptr ;;
      smoke_afr_tp_memcpy) step_smoke_afr_tp_memcpy ;;
      smoke_afr_pq_app) step_smoke_afr_pq_app ;;
      smoke_afr_pq_own) step_smoke_afr_pq_own ;;
      smoke_mirror_iso) step_smoke_mirror_iso ;;
      smoke_afr_iso_both) step_smoke_afr_iso_both ;;
      smoke_afr_iso_owner) step_smoke_afr_iso_owner ;;
      vkcube_afr) step_vkcube_afr ;;
      xfer_probe) step_xfer_probe ;;
      xfer_select) step_xfer_select ;;
      xfer_bench) step_xfer_bench ;;
      dep_recon) step_dep_recon ;;
      kernel) step_kernel ;;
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
export WDB_STAGE2_MODE=$mode WDB_STAGE2_GPUS=$gpus

host=$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
stamp=$(date +%Y%m%d-%H%M%S)
rundir=$logroot/stage2-$host-$stamp
mkdir -p "$rundir/.notes" "$rundir/d1-afr" || { echo "run_stage2: cannot create $rundir" >&2; exit 1; }
date +%s > "$rundir/.started_epoch"
export WDB_LOG_DIR=$rundir
# tee ignores Ctrl-C (it reaches the whole foreground group) so the interrupt trap's last lines are still shown and logged
exec > >(trap '' INT; exec tee -a "$rundir/stage2-console.log") 2>&1

# The Vulkan driver of this run, decided once (kit_gpus.sh: vkcheck without the layer, else vulkaninfo, else the kernel driver in sysfs)
# and written to facts.txt; every step process inherits KIT_DRIVER and the RADV-specific steps skip themselves on any other driver.
kit_decide_driver "$rundir" "$bin"
kit_with_isolation && echo with_isolation=1 >> "$rundir/facts.txt"  # ruling 62: --with-isolation, for --finish and the report
version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
summary=$rundir/summary.txt
display="none"
case $here in *" "*) kitwarn="WARNING: kit path $here contains spaces; the printed launch option will break
" ;; *) kitwarn="" ;; esac
case $here/ in "$HOME"/*) ;; *) kitwarn="${kitwarn}WARNING: kit at $here is outside \$HOME; unpack under \$HOME
" ;; esac
have_display && display="${WAYLAND_DISPLAY:+wayland:$WAYLAND_DISPLAY }${DISPLAY:+x11:$DISPLAY}"
{
  echo "WDB Stage 2 summary"
  echo "run_dir: $rundir"
  echo "kit: $version"
  echo "started: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "gpu_mode: $mode ($how; discrete GPUs detected: $gpus)"
  display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
  [ -n "$gpu_a" ] && echo "gpu_a: $gpu_a (WDB_GPU_A in every launch line of this kit)"
  kit_driver_summary
  if kit_with_isolation; then kit_isolation_warning; else echo "isolation: off (ruling 62): the isolation steps are SKIPPED; --with-isolation runs them"; fi
  [ -n "$kit_iso_env_dropped" ] && echo "note: WDB_TEST_ISOLATE=$kit_iso_env_dropped from the environment was removed (ruling 62; only --with-isolation keeps it)"
  echo "display: $display"
  [ "$mode" = dual ] && echo "note: dual-GPU machine (two discrete cards); this kit still runs AFR on one card (WDB_TEST_SAME_DEVICE=1)"
  [ "$mode" = zero ] && echo "note: no discrete GPU detected: the Vulkan steps are SKIPPED"
  [ "$display" = none ] && echo "note: no display: the windowed AFR steps and vkcube are SKIPPED (AFR needs a swapchain)"
  [ -n "$kitwarn" ] && printf '%s' "$kitwarn"
  printf '%-24s %-8s %-5s %-6s %s\n' step status exit secs note
} > "$summary"
echo "WDB Stage 2: run directory $rundir"
echo "GPU mode: $mode ($how; discrete GPUs detected: $gpus); display: $display"
display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
[ -n "$gpu_a" ] && echo "GPU A: $gpu_a (WDB_GPU_A is set in every launch line)"
case $rundir in *" "*) echo "WARNING: run dir contains spaces; Steam launch options will break" ;; esac
[ -n "$kitwarn" ] && printf '%s' "$kitwarn"

# name:timeout-seconds
steps="recon:300 install:60 vkcheck:180 layer_knobs:120 present_probe:480 window_check:150"
steps="$steps smoke_afr_both:900 smoke_afr_owner_ab:900 smoke_afr_owner_b:900 smoke_afr_owner_a:900"
steps="$steps smoke_afr_present_both:600 smoke_afr_present_owner:600"
steps="$steps smoke_afr_fullsize_b:900 smoke_afr_fullsize_ab:900"
steps="$steps smoke_afr_deferred_d2:900 smoke_afr_deferred_d0:900 smoke_afr_xfer:600 smoke_afr_gpuload:600"
steps="$steps smoke_afr_tp_dmabuf:1200 smoke_afr_tp_hostptr:1200 smoke_afr_tp_memcpy:1200 smoke_afr_pq_app:600 smoke_afr_pq_own:600"
steps="$steps vkcube_afr:240 xfer_probe:60 xfer_select:180 xfer_bench:300 dep_recon:600"
steps="$steps smoke_mirror_iso:2400 smoke_afr_iso_both:900 smoke_afr_iso_owner:900 kernel:120"
n=0
total=$(echo "$steps" | wc -w | tr -d ' ')

# tree_pids <pid>: the process and all its descendants (from /proc), parents first.
# shellcheck disable=SC2329  # used by on_interrupt
tree_pids() {
  local f s pid ppid i=0
  local -a pids=("$1") kids=() pars=()
  for f in /proc/[0-9]*/stat; do
    read -r s 2>/dev/null < "$f" || continue
    pid=${s%% *}
    s=${s##*) }  # after the command name, which may contain spaces: "<state> <ppid> ..."
    ppid=${s#* }
    kids+=("$pid"); pars+=("${ppid%% *}")
  done
  while [ "$i" -lt ${#pids[@]} ]; do
    for f in "${!kids[@]}"; do [ "${pars[$f]}" = "${pids[$i]}" ] && pids+=("${kids[$f]}"); done
    i=$((i + 1))
  done
  printf '%s\n' "${pids[@]}"
}

# any_alive <pid>...: true while one of them runs (a zombie, e.g. our own unreaped child, does not count).
# shellcheck disable=SC2329  # used by on_interrupt
any_alive() {
  local p s
  for p; do
    read -r s 2>/dev/null < "/proc/$p/stat" || continue
    s=${s##*) }
    [ "${s%% *}" = Z ] || return 0
  done
  return 1
}

# Ctrl-C reaches only this shell (and tee): timeout puts the step in its own process group, and nested timeouts in a step
# (collect_recon.sh, vkcube) make groups of their own. Stop the whole tree of the step, record the interruption, still
# archive what was collected, exit 130.
tpid=""
# shellcheck disable=SC2329  # invoked by the traps below
on_interrupt() {
  trap '' INT TERM PIPE
  if [ -n "$tpid" ]; then
    local -a tree
    mapfile -t tree < <(tree_pids "$tpid")  # taken before signalling: orphans are re-parented and drop out of the tree
    kill -TERM -- "-$tpid" "${tree[@]}" 2>/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do any_alive "${tree[@]}" || break; sleep 0.5; done
    kill -KILL -- "-$tpid" "${tree[@]}" 2>/dev/null
    wait "$tpid" 2>/dev/null
  fi
  printf '%-24s %-8s %-5s %-6s %s\n' "$name" INTERRUPTED 130 "$(($(date +%s) - start))" "$1 during this step" >> "$summary"
  echo "INTERRUPTED: run stopped by $1 during step $name ($n/$total); the remaining steps did not run" >> "$summary"
  rm -rf "$rundir/.notes"
  write_outcomes "$rundir" >> "$summary"
kit_xid_alert "$rundir" >> "$summary"
  echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ) (interrupted)" >> "$summary"
  local t
  t=$(make_tarball "$rundir") && echo "run_stage2: interrupted ($1); partial run archived: $t"
  exit 130
}
name=- start=$(date +%s)
trap 'on_interrupt SIGINT' INT
trap 'on_interrupt SIGTERM' TERM
for spec in $steps; do
  name=${spec%%:*}
  limit=${spec##*:}
  n=$((n + 1))
  start=$(date +%s)
  # in the background so the INT/TERM trap runs at once (wait returns on a trapped signal)
  timeout -k 10 "$limit" "$self" --step "$name" "$rundir" > "$rundir/step-$name.log" 2>&1 < /dev/null &
  tpid=$!
  wait "$tpid"
  rc=$?
  tpid=""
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
    # a "FAIL:" line first (the SMOKE lines of a passing scenario contain "val_errors"), then anything that looks like one
    reason=$(grep -m1 -E '^FAIL' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -m1 -E '[Ff]ail|cannot|rror' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -v '^[[:space:]]*$' "$rundir/step-$name.log" | tail -1 | cut -c1-160)
  fi
  [ "$status" = TIMEOUT ] && reason="hit the ${limit}s step limit"
  extra=""
  [ -f "$rundir/.notes/$name" ] && extra=$(tr '\n' ';' < "$rundir/.notes/$name")
  printf '%-24s %-8s %-5s %-6s %s\n' "$name" "$status" "$rc" "$secs" "$reason $extra" >> "$summary"
  printf '[%d/%d] %-24s %-8s (exit %s, %ss) %s\n' "$n" "$total" "$name" "$status" "$rc" "$secs" "$reason"
done
trap - INT TERM
rm -rf "$rundir/.notes"

write_outcomes "$rundir" >> "$summary"
kit_xid_alert "$rundir" >> "$summary"
echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "$summary"
echo
cat "$summary"
echo
manual_steps "$rundir" | tee "$rundir/NEXT_STEPS.txt"

tb=$(make_tarball "$rundir") && echo && echo "Run directory archived: $tb (re-run with --finish after the game session)"
kit_exit_status run_stage2 "$summary" || exit 1
exit 0
