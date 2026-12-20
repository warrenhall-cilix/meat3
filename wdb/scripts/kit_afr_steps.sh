#!/usr/bin/env bash
# shellcheck disable=SC2034,SC2154  # a sourced library: the host script owns rundir, bin and the variables it exports
# Stage 2b kit steps shared by run_stage2.sh (one card) and run_stage3.sh (two cards). SOURCED, never run: the two kits
# keep their own GPU detection, afr_env, run_afr_smoke, judge_afr, note, skip, field, fv, afr_sum and afr_max, and this file
# adds what was built since the last kit: the layer's knob list, the window-size check, the deferred present at two depths, the
# transport rungs forced one by one, the xfer variant, the own present queue pair, single-card isolation of device B, and the
# summary blocks for them. Each step is independent (its own timeout, its own verdict in summary.txt).
#
# What the host script must define before a step runs: rundir, bin, step_name, kit_require (skip unless the machine can run the step),
# afr_env <exec> <pattern> <verify 0|1>, run_afr_smoke <label> <scenarios> [wdb_smoke args] (dir $rundir/smoke-<label>, judged by
# judge_afr from the environment). Optional: kit_tp_dmabuf_strict=0 (two cards: a dmabuf request that the self-test demotes to
# hostptr is a finding, not a failure).
#
# Knobs of work that other lanes finish later (WDB_AFR_REPORT, WDB_AFR_PRESENT_QUEUE, WDB_AFR_LATENCY) are never assumed: a step
# that needs one reads the layer's own list ("config: <KNOB>=<value> (<source>)" at INFO, written once per process) from a
# vkcheck run and skips itself with the reason when the knob is not there. Docs: AFR_RUNBOOK.md, TWOCARD_RUNBOOK.md.

# Every smoke directory the wave 2 steps write (labels; the dir is smoke-<label>); the summaries and kit_report.py read them.
kit_wave2_labels="afr-deferred-d2 afr-deferred-d0 afr-xfer afr-tp-dmabuf afr-tp-dmabuf-full afr-tp-hostptr afr-tp-hostptr-full afr-tp-memcpy afr-tp-memcpy-full afr-pq-app afr-pq-own afr-iso-both afr-iso-owner"

# The knobs the steps below set; afr_env must start every run from the defaults even when the tester's shell exports one.
# (The wave 3 knobs too: a pacer policy, dependency sync, an audit, a profile or a test switch left in the shell would change
# every AFR step's figures; and wave 4's: WDB_LIVE=off would drop every run to one device, WDB_AFR_SCREEN adds helper threads.)
kit_unset_wave2_knobs() {
  unset WDB_AFR_DEPTH WDB_AFR_PRESENT_QUEUE WDB_AFR_REPORT WDB_AFR_REPORT_TOP WDB_AFR_REPORT_PERIOD_S WDB_AFR_REPORT_BUFFERS \
    WDB_AFR_LATENCY WDB_AFR_LATENCY_SITE WDB_AFR_PACE WDB_AFR_XFER WDB_AFR_RESULTS WDB_TEST_AFR_OWN_SAME_FAMILY WDB_TEST_AFR_STALE_OFF \
    WDB_AFR_PACE_POLICY WDB_AFR_DEPSYNC WDB_AFR_AUDIT WDB_AFR_AUDIT_SCOPE WDB_AFR_AUDIT_MAX_MB WDB_AFR_AUDIT_DELTA WDB_AFR_AUDIT_PPM \
    WDB_AFR_PROFILE WDB_TEST_REPLAY_PROBE WDB_TEST_AFR_BREAK \
    WDB_LIVE WDB_AFR_SCREEN WDB_AFR_BUFWRITE WDB_AFR_AUDIT_BUF_MB
}

# The layer knobs the kit reports as listed / NOT listed (layer_knobs step, the summaries, kit_report.py W2_KNOBS): the Stage 2b
# ones, then wave 3's (the pacer's policy, P6 dependency sync and audit, the dependency profile, ruling 32's replay-probe switch),
# then wave 4's (the owner's live switch, screen timing).
kit_layer_knob_list="WDB_AFR_DEPTH WDB_AFR_TRANSPORT WDB_AFR_XFER WDB_AFR_PACE WDB_AFR_PRESENT_QUEUE WDB_AFR_REPORT WDB_AFR_LATENCY WDB_TEST_ISOLATE WDB_AFR_PACE_POLICY WDB_AFR_DEPSYNC WDB_AFR_AUDIT WDB_AFR_PROFILE WDB_TEST_REPLAY_PROBE WDB_LIVE WDB_AFR_SCREEN"

kit_logs() { find "$1" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort; }

# kit_scen_logs <smoke dir>: "<scenario> <layer log>" for each process of a multi-scenario wdb_smoke step, or nothing when the
# processes cannot be told apart. wdb_smoke runs the scenarios in order, one forked child each, and every child writes its own
# layer-<pid>.log; the parent's log has no frames. So the logs whose last AFR_STATS has frames > 0, in the order of their first
# record's monotonic time, are the scenarios of stdout.txt's `SMOKE scenario=<s> result=pass|fail` lines in order; when the counts
# differ (a scenario skipped, one that never presented) nothing is printed and the caller says it could not tell.
kit_scen_logs() {
  local d=$1 f fr scen=() logs=() i
  while read -r f; do scen+=("$f"); done < <(grep -oE '^SMOKE scenario=[A-Za-z0-9_]+ result=(pass|fail)' "$d/stdout.txt" 2>/dev/null |
    sed 's/^SMOKE scenario=//; s/ result=.*//')
  while read -r f; do [ -n "$f" ] && logs+=("$f"); done < <(for f in $(kit_logs "$d"); do
      fr=$(field "$(grep -h ' AFR_STATS ' "$f" 2>/dev/null | tail -1)" frames)
      case $fr in '' | *[!0-9]* | 0) continue ;; esac
      printf '%s %s\n' "$(head -1 "$f" | awk '{print $1 + 0}')" "$f"
    done | sort -k1,1n -k2,2 | awk '{print $2}')
  [ ${#scen[@]} -gt 0 ] && [ ${#scen[@]} -eq ${#logs[@]} ] || return 0
  for i in "${!scen[@]}"; do printf '%s %s\n' "${scen[$i]}" "${logs[$i]}"; done
}
# kit_scen_log <smoke dir> <scenario>: that scenario's layer log (kit_scen_logs), or nothing.
kit_scen_log() { kit_scen_logs "$1" | awk -v s="$2" '$1 == s {print $2; exit}'; }

# kit_tag_line <TAG> <file>: the last log record of that tag; kit_tsum / kit_tmax: sum / worst-process maximum of a field over the
# last record of every file (AFR_PACE and AFR_LAT are per device; the files are per process).
kit_tag_line() { grep -h " $1 " "$2" 2>/dev/null | tail -1; }
kit_tsum() {
  local tag=$1 k=$2 f v t=0
  shift 2
  for f in "$@"; do
    v=$(field "$(kit_tag_line "$tag" "$f")" "$k")
    case $v in '' | *[!0-9]*) ;; *) t=$((t + v)) ;; esac
  done
  echo "$t"
}
kit_tmax() {
  local tag=$1 k=$2 f v t=0
  shift 2
  for f in "$@"; do
    v=$(field "$(kit_tag_line "$tag" "$f")" "$k")
    case $v in '' | *[!0-9]*) ;; *) [ "$v" -le "$t" ] || t=$v ;; esac
  done
  echo "$t"
}
# kit_premortem_lines <indent-label> <files...>: the fields the layer appended after the pre-mortem (AFR.md, MIRROR_LOG_FORMAT.md),
# only those the logs carry: AFR_STATS handover_diag_us (diagnostics left out of handover_us), handover_host_leg_us (the transport's
# host step alone) and stage2a_held_us (Stage 2a's hold on A's queue); MIRROR_MEM rebar_* / host_* (what each memory class really
# got) and the shadow totals; MIRROR_BUDGET pct_host (host heaps on two cards); MIRROR_ICD_TOLERATED (identity differences let pass).
kit_premortem_lines() {
  local lab=$1 x tol
  shift
  [ $# -gt 0 ] || return 0
  for x in handover_diag_us handover_host_leg_us stage2a_held_us; do
    grep -qh " AFR_STATS .* ${x}_p50=" "$@" 2>/dev/null || continue
    printf '  %-20s %s p50=%s p99=%s max=%s (worst process, exact)\n' "$lab" "$x" "$(kit_tmax AFR_STATS "${x}_p50" "$@")" \
      "$(kit_tmax AFR_STATS "${x}_p99" "$@")" "$(kit_tmax AFR_STATS "${x}_max" "$@")"
  done
  # AFR.md 12.9 (lane w7-handover): the deferred handover's legs, averages in us. B still rendering is not a handover cost; the
  # transfer itself is B's copy-out + B's fence to A's copy-in + A's copy-in. TWO_CARD_DAY.md row 11 reads it. One process with
  # handovers: its legs. Several: one line per process, named by its scenario (kit_scen_logs) or its log, never a maximum of each
  # field over the processes (that mixes processes: 2026-11-23 printed afr_gpuload's total with afr_fullsize's copy-out).
  if grep -qh ' AFR_STATS .* handover_split=' "$@" 2>/dev/null; then
    local hf=() map="" nm
    for x in "$@"; do
      case $(field "$(kit_tag_line AFR_STATS "$x")" handover_split) in '' | *[!0-9]* | 0) ;; *) hf+=("$x") ;; esac
    done
    if [ ${#hf[@]} -le 1 ]; then
      [ ${#hf[@]} -eq 1 ] || hf=("$@")
      printf '  %-20s handover legs avg us: total=%s queued=%s b_render=%s b_copyout=%s after_b=%s copyin=%s xfer=%s (handover_split=%s handover_ts=%s; %s)\n' "$lab" \
        "$(kit_tmax AFR_STATS handover_us_avg "${hf[@]}")" "$(kit_tmax AFR_STATS handover_queued_us_avg "${hf[@]}")" \
        "$(kit_tmax AFR_STATS handover_b_render_us_avg "${hf[@]}")" "$(kit_tmax AFR_STATS handover_b_copyout_us_avg "${hf[@]}")" \
        "$(kit_tmax AFR_STATS handover_after_b_us_avg "${hf[@]}")" "$(kit_tmax AFR_STATS handover_copyin_us_avg "${hf[@]}")" \
        "$(kit_tmax AFR_STATS handover_xfer_us_avg "${hf[@]}")" "$(kit_tsum AFR_STATS handover_split "$@")" "$(kit_tsum AFR_STATS handover_ts "$@")" \
        "$([ ${#hf[@]} -eq 1 ] && [ $# -gt 1 ] && echo "the one process with split handovers" || echo "one process")"
    else
      map=$(kit_scen_logs "$(dirname "${hf[0]}")")
      for x in "${hf[@]}"; do
        nm=$(printf '%s\n' "$map" | awk -v f="$x" '$2 == f {print $1; exit}')
        [ -n "$nm" ] || nm="process $(basename "$x" .log | sed 's/^layer-//')"
        printf '  %-20s handover legs avg us (%s): total=%s queued=%s b_render=%s b_copyout=%s after_b=%s copyin=%s xfer=%s (handover_split=%s handover_ts=%s)\n' "$lab" "$nm" \
          "$(kit_tmax AFR_STATS handover_us_avg "$x")" "$(kit_tmax AFR_STATS handover_queued_us_avg "$x")" \
          "$(kit_tmax AFR_STATS handover_b_render_us_avg "$x")" "$(kit_tmax AFR_STATS handover_b_copyout_us_avg "$x")" \
          "$(kit_tmax AFR_STATS handover_after_b_us_avg "$x")" "$(kit_tmax AFR_STATS handover_copyin_us_avg "$x")" \
          "$(kit_tmax AFR_STATS handover_xfer_us_avg "$x")" "$(kit_tsum AFR_STATS handover_split "$x")" "$(kit_tsum AFR_STATS handover_ts "$x")"
      done
    fi
  fi
  if grep -qh ' MIRROR_MEM .* rebar_shared=' "$@" 2>/dev/null; then
    printf '  %-20s MIRROR_MEM rebar shared/shadowed/fallbacks/other=%s/%s/%s/%s host=%s/%s/%s/%s shadows_created=%s shadow_created_mib=%s shadow_mib_hwm=%s init_zero_b_us_max=%s\n' "$lab" \
      "$(kit_tsum MIRROR_MEM rebar_shared "$@")" "$(kit_tsum MIRROR_MEM rebar_shadowed "$@")" "$(kit_tsum MIRROR_MEM rebar_fallbacks "$@")" \
      "$(kit_tsum MIRROR_MEM rebar_other "$@")" "$(kit_tsum MIRROR_MEM host_shared "$@")" "$(kit_tsum MIRROR_MEM host_shadowed "$@")" \
      "$(kit_tsum MIRROR_MEM host_fallbacks "$@")" "$(kit_tsum MIRROR_MEM host_other "$@")" "$(kit_tsum MIRROR_MEM shadows_created "$@")" \
      "$(kit_tsum MIRROR_MEM shadow_created_mib "$@")" "$(kit_tmax MIRROR_MEM shadow_mib_hwm "$@")" "$(kit_tmax MIRROR_MEM init_zero_b_us_max "$@")"
  fi
  x=$(grep -h ' MIRROR_BUDGET ' "$@" 2>/dev/null | grep -oE ' pct_host=[0-9]+' | sort -u | cut -d= -f2 | paste -sd, -)
  [ -z "$x" ] || printf '  %-20s MIRROR_BUDGET pct_host=%s (host heaps the application sees; 50 on two cards unless WDB_BUDGET_PCT_HOST)\n' "$lab" "$x"
  tol=$(grep -h ' MIRROR_ICD_TOLERATED ' "$@" 2>/dev/null | grep -oE ' diff=[^ ]+' | sort -u | cut -d= -f2 | paste -sd, -)
  [ -z "$tol" ] || printf '  %-20s MIRROR_ICD_TOLERATED diff=%s (heap sizes within 2%%: identical cards accepted)\n' "$lab" "$tol"
  return 0
}

# kit_kstr <key> <files...>: the distinct values of a string field over the last AFR_STATS line of every file, comma-joined.
kit_kstr() {
  local k=$1 f v out=""
  shift
  for f in "$@"; do
    v=$(field "$(afr_stats_line "$f")" "$k")
    [ -n "$v" ] || continue
    case ",$out," in *",$v,"*) ;; *) out=${out:+$out,}$v ;; esac
  done
  printf '%s' "${out:--}"
}
# kit_hist <files...>: depth_hist (FIFO size after each deferred enqueue: 1/2/3/4+) summed over the processes.
kit_hist() {
  local f v
  for f in "$@"; do
    v=$(field "$(afr_stats_line "$f")" depth_hist)
    [ -z "$v" ] || echo "$v"
  done | awk -F/ '{for (i = 1; i <= 4; i++) s[i] += $i} END {printf "%d/%d/%d/%d", s[1], s[2], s[3], s[4]}'
}

# ---- The layer's knob list -------------------------------------------------------------------------------------------------
# $rundir/knobs.txt: one knob name per line, from the "config: WDB_X=value (source)" lines of the layer's own log (a vkcheck run
# under afr; the layer writes one such line per known knob per process at INFO). Made once per run, by the layer_knobs step or by
# the first step that needs it.
kit_ensure_knobs() {
  local f=$rundir/knobs.txt d=$rundir/layer-knobs
  [ -s "$f" ] && return 0
  [ -x "$bin/vkcheck" ] || return 1
  mkdir -p "$d"
  (
    afr_env owner ab 0
    export WDB_LOG_DIR=$d WDB_LOG_LEVEL=info
    "$bin/vkcheck" > "$d/vkcheck.out" 2>&1
  )
  cat "$d"/layer-vkcheck-*.log 2>/dev/null | grep -oE ' config: WDB_[A-Z0-9_]+=' | sed 's/.* config: //; s/=$//' | sort -u > "$f"
  [ -s "$f" ]
}
kit_knob() { kit_ensure_knobs && grep -qx "$1" "$rundir/knobs.txt"; }
# need_knob <KNOB> <what>: skip the step, with the reason, when the layer in this kit does not list the knob.
need_knob() {
  kit_ensure_knobs || skip "cannot read the layer's knob list (bin/vkcheck missing, or no 'config:' lines in its log): $2 not run"
  kit_knob "$1" || skip "this layer does not list $1 in its knob list (kit built before $2); step not run"
}

step_layer_knobs() {
  kit_require
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  rm -f "$rundir/knobs.txt"
  kit_ensure_knobs || { echo "FAIL: no 'config:' lines in the layer log (see $rundir/layer-knobs/vkcheck.out)"; note "no knob list"; return 1; }
  local k have="" miss=""
  for k in $kit_layer_knob_list; do
    if grep -qx "$k" "$rundir/knobs.txt"; then have="$have $k"; else miss="$miss $k"; fi
  done
  echo "knobs in the layer's list: $(wc -l < "$rundir/knobs.txt" | tr -d ' ')"
  echo "stage 2b / wave 3 knobs listed:${have:- none}"
  echo "stage 2b / wave 3 knobs NOT listed (their steps SKIP):${miss:- none}"
  note "listed:${have:- none}; not listed:${miss:- none}"
}

# ---- The window the scenarios run in -------------------------------------------------------------------------------------------
# wdb_smoke sets size hints on its window (the first real run got 2560x2 swapchains without them and nobody noticed: the handover
# timings were those of a 20 KB frame). SMOKE_EXTENT says requested / window / surface and flags a mismatch.
# kit_extent_loud <label> <stdout file>: a loud warning (and return 1) when the surface did not give the size that was asked for.
kit_extent_loud() {
  local line
  line=$(grep -m1 '^SMOKE_EXTENT .* MISMATCH' "$2" 2>/dev/null) || return 0
  echo "################################################################################"
  echo "WARNING: $1: THE SURFACE DID NOT GIVE THE REQUESTED SIZE: ${line#SMOKE_EXTENT }"
  echo "         Every handover figure of this run is for a smaller (or odd-shaped) frame than 2560x1440."
  echo "################################################################################"
  note "EXTENT MISMATCH: $(field "$line" requested) asked, surface $(field "$line" surface)"
  return 1
}

# Without the layer: does a 2560x1440 window come out at 2560x1440 on this desktop? Cheap (seconds); the full-size steps follow.
step_window_check() {
  kit_require
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  "$bin/wdb_smoke" --list 2>/dev/null | awk '{print $1}' | grep -qx afr_fullsize || skip "this wdb_smoke has no scenario afr_fullsize"
  local d=$rundir/window-check rc line
  mkdir -p "$d"
  # No layer: the scenario then checks its own pixels (readback) and reports the extent; WDB_ENABLE=0 keeps the layer out.
  WDB_ENABLE=0 "$bin/wdb_smoke" --scenario afr_fullsize --windowed --frames 10 --width 2560 --height 1440 --out "$d" --timeout 90 \
    --global-timeout 120 > "$d/stdout.txt" 2> "$d/stderr.txt"
  rc=$?
  grep -E '^(SMOKE|AFR_FULLSIZE|FAIL)' "$d/stdout.txt" | cut -c1-300
  line=$(grep -m1 '^SMOKE_EXTENT ' "$d/stdout.txt")
  if [ -z "$line" ]; then echo "FAIL: no SMOKE_EXTENT line (exit $rc): the scenario did not reach its swapchain"; tail -5 "$d/stderr.txt"; return 1; fi
  note "window requested=$(field "$line" requested) window=$(field "$line" window) surface=$(field "$line" surface) kind=$(field "$line" surface_kind)"
  kit_extent_loud window-check "$d/stdout.txt" || { echo "FAIL: window size"; return 1; }
  echo "ok: the surface gave $(field "$line" surface), as asked"
  return "$rc"
}

# kit_fullsize_block <label> <dir>: the extent, megabytes per frame, the layer's handover_us percentiles in milliseconds and the
# transfer speed only from exact times. Those percentiles are upper edges of log2 buckets (a p50 of 2.05 ms means a median in
# [1.02, 2.05) ms, clamped to the maximum) and time the whole handover (B wait, verification, queueing behind earlier records), so no
# speed is derived from them: the speed is frame size over the median AFR_FRAME total_us (DEBUG lines; a timed step at the default
# log level has none) or the layer's AFR_XFER_BENCH gbps (the xfer_bench step: exact percentiles, produce / host / consume split).
kit_fullsize_block() {
  local v=$1 d=$2 out line ext bytes frames files p50 p99 mx want
  out=$d/stdout.txt
  if [ ! -f "$out" ]; then printf '  %-18s (no output: step skipped or failed before wdb_smoke ran)\n' "$v"; return 0; fi
  line=$(grep -m1 '^AFR_FULLSIZE ' "$out")
  if [ -z "$line" ]; then printf '  %-18s no AFR_FULLSIZE line (the scenario did not reach its swapchain)\n' "$v"; return 0; fi
  ext=$(field "$line" extent); bytes=$(field "$line" bytes_per_frame); frames=$(field "$line" frames)
  want=$(grep -m1 '^SMOKE_EXTENT ' "$out" | grep -oE 'requested=[0-9]+x[0-9]+' | cut -d= -f2)
  printf '  %-18s extent=%s (asked for %s)%s frames=%s MB_per_frame=%s\n' "$v" "$ext" "${want:--}" \
    "$(grep -q '^SMOKE_EXTENT .* MISMATCH' "$out" && echo ' EXTENT MISMATCH: the surface is not the size that was asked for')" "$frames" \
    "$(awk -v b="$bytes" 'BEGIN { printf "%.2f", b / 1048576 }')"
  files=$(ls "$d"/layer-*.log 2>/dev/null)
  # shellcheck disable=SC2086
  p50=$(afr_max handover_us_p50 $files); p99=$(afr_max handover_us_p99 $files); mx=$(afr_max handover_us_max $files)
  # shellcheck disable=SC2086
  printf '  %-18s handovers=%s handover_ms p50<=%s p99<=%s max=%s (log2 bucket edges: the whole handover, not a transfer speed); %s\n' "" \
    "$(afr_sum handovers $files)" "$(awk -v u="$p50" 'BEGIN { printf "%.2f", u / 1000 }')" "$(awk -v u="$p99" 'BEGIN { printf "%.2f", u / 1000 }')" \
    "$(awk -v u="$mx" 'BEGIN { printf "%.2f", u / 1000 }')" "$(kit_speed "$bytes" $files)"
  return 0
}

# kit_speed <bytes per frame> <layer logs...>: the transfer speed from exact times only. "MB_per_s=<n> (median AFR_FRAME total_us=<us>,
# <n> frames)" from the DEBUG per-frame lines (owner=b), else the layer's AFR_XFER_BENCH lines, else a statement that there is none.
kit_speed() {
  local bytes=$1 med n
  shift
  [ $# -gt 0 ] || { echo "speed: -"; return 0; }
  med=$(grep -h ' AFR_FRAME .*owner=b ' "$@" 2>/dev/null | grep -oE ' total_us=[0-9]+' | cut -d= -f2 | sort -n | awk '{ a[NR] = $1 } END { if (NR) print a[int((NR + 1) / 2)], NR }')
  if [ -n "$med" ]; then
    n=${med#* }; med=${med%% *}
    awk -v b="$bytes" -v u="$med" -v n="$n" 'BEGIN { if (u > 0 && b > 0) printf "MB_per_s=%.0f (frame size over the median AFR_FRAME total_us=%d, %d frames)", b / 1048576 / (u / 1e6), u, n; else printf "speed: -" }'
    return 0
  fi
  n=$(grep -h ' AFR_XFER_BENCH ' "$@" 2>/dev/null | grep -v 'result=fail' | head -3 | awk '{ r = ""; e = ""; g = ""; for (i = 1; i <= NF; i++) { split($i, kv, "="); if (kv[1] == "rung") r = kv[2]; if (kv[1] == "extent") e = kv[2]; if (kv[1] == "gbps") g = kv[2] } printf "%s%s %s %s GB/s", (NR > 1 ? ", " : ""), r, e, g }')
  if [ -n "$n" ]; then echo "AFR_XFER_BENCH: $n"; return 0; fi
  echo "speed: - (no AFR_FRAME or AFR_XFER_BENCH line: a timed step runs at the default log level; handover_ms are bucket edges, not a speed)"
}

# The full-size handover steps (2560x1440, 300 frames): the existing smoke_afr_fullsize_b / _ab call this after the run.
# (run_afr_smoke has already printed the loud warning.) A mismatch fails the step: the measurement is void.
kit_fullsize_after() {  # kit_fullsize_after <label>
  grep -q '^SMOKE_EXTENT .* MISMATCH' "$rundir/smoke-$1/stdout.txt" 2>/dev/null || return 0
  echo "FAIL: $1: the surface is not the size that was asked for, so the handover figures are void"
  return 1
}

# ---- The deferred present (AFR.md section 12) ---------------------------------------------------------------------------------
# kit_judge_deferred <dir> <depth>: on top of judge_afr. At depth > 0 the present thread must have started and stopped with nothing
# queued; no stuck thread, no B-submit watchdog trip, no error from the real present. Stale presents and depth overflow are named,
# not failed (AFR_RUNBOOK.md: a finding about the surface or the scenario, not by itself a defect).
kit_judge_deferred() {
  local d=$1 depth=$2 rc=0 lg started stopped left bad trips perr stale ovf
  mapfile -t lg < <(kit_logs "$d")
  [ ${#lg[@]} -gt 0 ] || return 0
  started=$(grep -h ' AFR_PRESENT_THREAD .*state=started' "${lg[@]}" | wc -l | tr -d ' ')
  stopped=$(grep -h ' AFR_PRESENT_THREAD .*state=stopped' "${lg[@]}" | wc -l | tr -d ' ')
  left=$(grep -h ' AFR_PRESENT_THREAD .*state=stopped' "${lg[@]}" | grep -oE 'records_left=[0-9]+' | cut -d= -f2 | awk '{s += $1} END {print s + 0}')
  bad=$(grep -hE ' AFR_PRESENT_THREAD .*state=(stuck|start_failed)' "${lg[@]}" | wc -l | tr -d ' ')
  trips=$(afr_sum b_submit_watch_trips "${lg[@]}")
  perr=$(afr_sum pt_present_errors "${lg[@]}")
  stale=$(afr_sum presents_stale "${lg[@]}")
  ovf=$(afr_sum depth_overflow "${lg[@]}")
  note "depth=$depth present_thread started=$started stopped=$stopped records_left=$left stale=$stale depth_overflow=$ovf watch_trips=$trips"
  if [ "$depth" -gt 0 ]; then
    [ "$started" -gt 0 ] || { echo "FAIL: depth $depth but no 'AFR_PRESENT_THREAD state=started': the deferred present did not run"; rc=1; }
    [ "$stopped" -ge "$started" ] || { echo "FAIL: present thread started $started time(s), stopped $stopped"; rc=1; }
  elif [ "$started" -gt 0 ]; then
    echo "NOTE: WDB_AFR_DEPTH=0 but a present thread started ($started)"
  fi
  [ "$left" -eq 0 ] || { echo "FAIL: present thread stopped with records_left=$left"; rc=1; }
  [ "$bad" -eq 0 ] || { echo "FAIL: AFR_PRESENT_THREAD state=stuck/start_failed ($bad)"; grep -hE ' AFR_PRESENT_THREAD .*state=(stuck|start_failed)' "${lg[@]}" | head -2 | cut -c1-240; rc=1; }
  [ "$trips" -eq 0 ] || { echo "FAIL: b_submit_watch_trips=$trips (the timed B-queue lock expired)"; rc=1; }
  [ "$perr" -eq 0 ] || { echo "FAIL: pt_present_errors=$perr (the real present returned an error)"; rc=1; }
  [ "$stale" -eq 0 ] || echo "NOTE: presents_stale=$stale (a frame was shown stale; the kit does not fail on it)"
  [ "$ovf" -eq 0 ] || echo "NOTE: depth_overflow=$ovf"
  return "$rc"
}

# step_deferred <depth>: afr_deep / afr_recreate / afr_idle / afr_acquire / afr_late under exec=owner at WDB_AFR_DEPTH=<depth>.
kit_step_deferred() {
  local depth=$1 rc=0
  need_knob WDB_AFR_DEPTH "the deferred present"
  afr_env owner ab 0
  export WDB_AFR_DEPTH=$depth
  run_afr_smoke "afr-deferred-d$depth" afr_deep,afr_recreate,afr_idle,afr_acquire,afr_late --windowed --frames 120 || rc=1
  kit_judge_deferred "$rundir/smoke-afr-deferred-d$depth" "$depth" || rc=1
  return "$rc"
}

# kit_deferred_block <label> <dir>: late results, records queued, the present thread's statistics and the A-queue waits.
kit_deferred_block() {
  local label=$1 d=$2 lg late_n by_p by_a
  mapfile -t lg < <(kit_logs "$d")
  if [ ${#lg[@]} -eq 0 ]; then printf '  %-20s (no output: step skipped or failed before the layer ran)\n' "$label"; return 0; fi
  late_n=$(grep -h ' AFR_LATE_RESULT ' "${lg[@]}" 2>/dev/null | wc -l | tr -d ' ')
  by_p=$(grep -h ' AFR_LATE_RESULT .*delivered_by=present' "${lg[@]}" 2>/dev/null | wc -l | tr -d ' ')
  by_a=$(grep -h ' AFR_LATE_RESULT .*delivered_by=acquire' "${lg[@]}" 2>/dev/null | wc -l | tr -d ' ')
  printf '  %-20s depth=%s pt=%s frames=%s presents: deferred_b=%s deferred_a=%s inline=%s stage2a=%s stale=%s blocked=%s depth_overflow=%s not_deferrable=%s\n' \
    "$label" "$(kit_kstr depth "${lg[@]}")" "$(kit_kstr pt "${lg[@]}")" "$(afr_sum frames "${lg[@]}")" "$(afr_sum presents_deferred_b "${lg[@]}")" \
    "$(afr_sum presents_deferred_a "${lg[@]}")" "$(afr_sum presents_inline "${lg[@]}")" "$(afr_sum presents_stage2a "${lg[@]}")" \
    "$(afr_sum presents_stale "${lg[@]}")" "$(afr_sum present_blocked "${lg[@]}")" "$(afr_sum depth_overflow "${lg[@]}")" \
    "$(afr_sum presents_not_deferrable "${lg[@]}")"
  printf '  %-20s records queued (FIFO size after each enqueue, 1/2/3/4+)=%s; late_results=%s (AFR_LATE_RESULT lines %s: by present %s, by acquire %s); acquire_polls=%s drains=%s drain_us_max=%s\n' \
    "" "$(kit_hist "${lg[@]}")" "$(afr_sum late_results "${lg[@]}")" "$late_n" "$by_p" "$by_a" "$(afr_sum acquire_polls "${lg[@]}")" \
    "$(afr_sum drains "${lg[@]}")" "$(afr_max drain_us_max "${lg[@]}")"
  printf '  %-20s present thread: started=%s stopped=%s records_left=%s; pt_wait_b_us p50=%s p99=%s max=%s; release_lat_us p50=%s p99=%s max=%s\n' "" \
    "$(grep -h ' AFR_PRESENT_THREAD .*state=started' "${lg[@]}" | wc -l | tr -d ' ')" \
    "$(grep -h ' AFR_PRESENT_THREAD .*state=stopped' "${lg[@]}" | wc -l | tr -d ' ')" \
    "$(grep -h ' AFR_PRESENT_THREAD .*state=stopped' "${lg[@]}" | grep -oE 'records_left=[0-9]+' | cut -d= -f2 | awk '{s += $1} END {print s + 0}')" \
    "$(afr_max pt_wait_b_us_p50 "${lg[@]}")" "$(afr_max pt_wait_b_us_p99 "${lg[@]}")" "$(afr_max pt_wait_b_us_max "${lg[@]}")" \
    "$(afr_max release_lat_us_p50 "${lg[@]}")" "$(afr_max release_lat_us_p99 "${lg[@]}")" "$(afr_max release_lat_us_max "${lg[@]}")"
  printf '  %-20s app_present_us p50=%s p99=%s max=%s; aq_wait_us (A-queue mutex) app p99=%s max=%s, present thread p99=%s max=%s; b_submit_watch_trips=%s pt_present_errors=%s\n' "" \
    "$(afr_max app_present_us_p50 "${lg[@]}")" "$(afr_max app_present_us_p99 "${lg[@]}")" "$(afr_max app_present_us_max "${lg[@]}")" \
    "$(afr_max aq_wait_app_us_p99 "${lg[@]}")" "$(afr_max aq_wait_app_us_max "${lg[@]}")" "$(afr_max aq_wait_pt_us_p99 "${lg[@]}")" \
    "$(afr_max aq_wait_pt_us_max "${lg[@]}")" "$(afr_sum b_submit_watch_trips "${lg[@]}")" "$(afr_sum pt_present_errors "${lg[@]}")"
  return 0
}

# ---- The transport (AFR.md section 13): each rung forced, with verification, with megabytes per second --------------------------
# The rung chosen by the device-creation self-test is the xfer_select step (run_stage2.sh); here WDB_AFR_TRANSPORT caps the ladder.
# kit_selftest_word <logs...> <rung>: what the layer's device-creation self-test said about a rung (AFR_XFER dmabuf= / hostptr=: ok, fail or skipped).
kit_selftest_word() {
  local rung=${*: -1} l
  l=$(grep -h ' AFR_XFER dev=' "${@:1:$#-1}" 2>/dev/null | head -1)
  fv "$l" "$rung"
}

# kit_rung_unavailable <logs...> <rung>: true on a driver other than RADV when the self-test says the rung (dmabuf or hostptr) does not work.
# On RADV a rung that does not run is a FAIL as before.
kit_rung_unavailable() {
  local rung=${*: -1}
  # a chaos pair (run_stage3.sh --chaos-pair): the two GPUs may not share dmabuf or host memory at all; a forced rung that the transport
  # did not take is "unavailable on this pair", whatever the driver
  if [ "${mode:-}" = chaos ]; then case $rung in dmabuf | hostptr) return 0 ;; *) return 1 ;; esac; fi
  case $(kit_driver) in '' | radv | unknown) return 1 ;; esac
  case $rung in dmabuf | hostptr) ;; *) return 1 ;; esac
  case $(kit_selftest_word "$@") in fail | skipped) return 0 ;; esac
  return 1
}

# kit_judge_transport <dir> <rung>: the live rung in AFR_STATS must be the one asked for; no channel failure.
kit_judge_transport() {
  local d=$1 want=$2 rc=0 lg live fb cf
  mapfile -t lg < <(kit_logs "$d")
  [ ${#lg[@]} -gt 0 ] || return 0
  live=$(kit_kstr transport "${lg[@]}")
  fb=$(afr_sum xfer_fallbacks "${lg[@]}")
  cf=$(afr_sum xfer_channel_fail "${lg[@]}")
  note "asked=$want live=$live channels=$(afr_sum xfer_channels "${lg[@]}") fallbacks=$fb channel_fail=$cf xfer_bytes=$(afr_sum xfer_bytes "${lg[@]}")"
  if [ "$live" != "$want" ]; then
    if kit_rung_unavailable "${lg[@]}" "$want"; then
      # a forced rung the driver cannot do is an answer, not a failure: the step ends SKIPPED with this reason (kit_step_transport)
      echo "UNAVAILABLE on this $([ "${mode:-}" = chaos ] && echo pair || echo "driver ($(kit_driver))"): WDB_AFR_TRANSPORT=$want was asked for; the layer's self-test says $want=$(kit_selftest_word "${lg[@]}" "$want"), so the transport ran on '$live'"
      kit_tp_unavail="$want"
    elif [ "$want" = dmabuf ] && [ "${kit_tp_dmabuf_strict:-1}" = 0 ] && [ "$live" != - ]; then
      echo "NOTE: asked for dmabuf, the transport ran on $live (the self-test demoted it; on two cards this is a finding, not a failure)"
    else
      echo "FAIL: WDB_AFR_TRANSPORT=$want but the transport ran on '$live'"; rc=1
    fi
  fi
  [ "$cf" -eq 0 ] || { echo "FAIL: xfer_channel_fail=$cf"; rc=1; }
  [ "$(afr_sum xfer_misuse "${lg[@]}")" -eq 0 ] || { echo "FAIL: xfer_misuse=$(afr_sum xfer_misuse "${lg[@]}")"; rc=1; }
  return "$rc"
}

# kit_step_transport <rung>: exec=both with verification (every handed-over frame compared with A's own rendering), then exec=owner
# pattern b at 2560x1440 for the megabytes per second.
kit_step_transport() {
  local rung=$1 rc=0
  kit_tp_unavail=""
  need_knob WDB_AFR_TRANSPORT "the transport ladder"
  afr_env both ab 1
  export WDB_AFR_TRANSPORT=$rung
  note "== verify run (exec=both)"
  run_afr_smoke "afr-tp-$rung" afr_clear,afr_draw,afr_inflight --windowed --frames 120 || rc=1
  kit_judge_transport "$rundir/smoke-afr-tp-$rung" "$rung" || rc=1
  if [ "${mode:-}" = chaos ]; then
    note "chaos pair: no full-size timed run (the megabytes per second of an iGPU say nothing about two identical cards)"
    [ "$rc" -ne 0 ] || [ -z "$kit_tp_unavail" ] || skip "the $rung rung is unavailable on this pair: the transport ran on another rung (see the step log); not a failure"
    return "$rc"
  fi
  afr_env owner b 0
  export WDB_AFR_TRANSPORT=$rung
  note "== full-size run (exec=owner pattern b, timed: default log level, no verify; the verify run above is the untimed check)"
  smoke_log_level=info run_afr_smoke "afr-tp-$rung-full" afr_fullsize --windowed --width 2560 --height 1440 || rc=1
  kit_judge_transport "$rundir/smoke-afr-tp-$rung-full" "$rung" || rc=1
  kit_fullsize_after "afr-tp-$rung-full" || rc=1
  [ "$rc" -ne 0 ] || [ -z "$kit_tp_unavail" ] || skip "the $rung rung is $([ "${mode:-}" = chaos ] && echo 'unavailable on this pair' || echo "unavailable on this driver ($(kit_driver))"): the layer's self-test says it does not work here and the transport ran on another rung; not a failure"
  return "$rc"
}

kit_transport_block() {  # kit_transport_block <rundir>
  local r=$1 rung d lg line
  line=$(grep -h ' AFR_XFER dev=' "$r"/xfer-select/layer-*.log 2>/dev/null | head -1)
  [ -n "$line" ] && echo "  chosen by the self-test (xfer_select): rung=$(fv "$line" rung) basis=$(fv "$line" basis) handle=$(fv "$line" handle) export_mem=$(fv "$line" export_mem) dmabuf=$(fv "$line" dmabuf) hostptr=$(fv "$line" hostptr)"
  for rung in dmabuf hostptr memcpy; do
    d=$r/smoke-afr-tp-$rung
    if [ ! -d "$d" ]; then printf '  %-10s (no output: step skipped or failed before the layer ran)\n' "$rung"; continue; fi
    mapfile -t lg < <(kit_logs "$d")
    printf '  %-10s verify run: transport=%s verify_ok=%s verify_mismatch=%s handovers=%s handover_fail=%s xfer_channels=%s channel_fail=%s fallbacks=%s xfer_host_us_avg=%s\n' "$rung" \
      "$(kit_kstr transport "${lg[@]}")" "$(afr_sum verify_ok "${lg[@]}")" "$(afr_sum verify_mismatch "${lg[@]}")" "$(afr_sum handovers "${lg[@]}")" \
      "$(afr_sum handover_fail "${lg[@]}")" "$(afr_sum xfer_channels "${lg[@]}")" "$(afr_sum xfer_channel_fail "${lg[@]}")" "$(afr_sum xfer_fallbacks "${lg[@]}")" \
      "$(afr_max xfer_host_us_avg "${lg[@]}")"
    kit_fullsize_block "$rung full-size" "$r/smoke-afr-tp-$rung-full" | sed 's/^/  /'
  done
}

# ---- The pacer under a GPU-bound load (AFR.md, AFR_PACE): afr_gpuload with IMMEDIATE present -----------------------------------
# The other AFR scenarios are bound by the display (120 Hz), so the pacer never meters there. afr_gpuload draws a heavy full-screen
# pass (--gpu-load iterations per pixel) and presents with IMMEDIATE (FIFO if the surface lacks it), so the frames are GPU-bound and
# the pacer holds releases. The step reports AFR_PACE hr_* (what the pacer learnt) and img_* (the cadence of the images on screen);
# it is a measurement, not a gate: it fails only on what fails any AFR smoke run. Skipped by a wdb_smoke without afr_gpuload.
kit_step_gpuload() {
  local rc=0 lg
  need_knob WDB_AFR_PACE "the pacer"
  afr_env owner ab 0
  export WDB_AFR_DEPTH=2 WDB_AFR_PACE=auto
  run_afr_smoke afr-gpuload afr_gpuload --windowed --frames 300 --present-mode immediate || rc=1
  mapfile -t lg < <(kit_logs "$rundir/smoke-afr-gpuload")
  if [ ${#lg[@]} -gt 0 ]; then
    note "AFR_PACE releases=$(kit_tsum AFR_PACE releases "${lg[@]}") held=$(kit_tsum AFR_PACE held "${lg[@]}") alt_pm=$(kit_tmax AFR_PACE alt_pm "${lg[@]}") hr_I_us=$(kit_tmax AFR_PACE hr_I_us "${lg[@]}") hr_svc_a_us=$(kit_tmax AFR_PACE hr_svc_a_us "${lg[@]}") hr_svc_b_us=$(kit_tmax AFR_PACE hr_svc_b_us "${lg[@]}") img_n=$(kit_tsum AFR_PACE img_n "${lg[@]}") img_ft_us_p50=$(kit_tmax AFR_PACE img_ft_us_p50 "${lg[@]}") img_ft_us_p99=$(kit_tmax AFR_PACE img_ft_us_p99 "${lg[@]}") img_alt_pm=$(kit_tmax AFR_PACE img_alt_pm "${lg[@]}")"
    grep -qh ' AFR_PACE why=' "${lg[@]}" 2>/dev/null || echo "NOTE: no AFR_PACE line: the pacer did not run (exec=owner and WDB_AFR_PACE=auto were asked)"
  fi
  grep -h '^AFR_GPULOAD ' "$rundir/smoke-afr-gpuload/stdout.txt" 2>/dev/null | head -1 | sed 's/^/NOTE: /'
  return "$rc"
}

# ---- The xfer variant (AFR.md section 5.3): afr_mixed and afr_layout under exec=owner ---------------------------------------------
kit_step_xfer() {
  local rc=0 lg
  afr_env owner ab 0
  run_afr_smoke afr-xfer afr_mixed,afr_layout --windowed --frames 120 || rc=1
  mapfile -t lg < <(kit_logs "$rundir/smoke-afr-xfer")
  if [ ${#lg[@]} -gt 0 ]; then
    note "xfer=$(kit_kstr xfer "${lg[@]}") xfer_cbs=$(afr_sum xfer_cbs "${lg[@]}") xfer_bad=$(afr_sum xfer_bad "${lg[@]}") xfer_partial=$(afr_sum xfer_partial "${lg[@]}") xfer_misuse=$(afr_sum xfer_misuse "${lg[@]}") cbs_xfer_lost=$(afr_sum cbs_xfer_lost "${lg[@]}")"
    [ "$(afr_sum xfer_bad "${lg[@]}")" -eq 0 ] || { echo "FAIL: xfer_bad=$(afr_sum xfer_bad "${lg[@]}") (a command buffer's xfer variant was recorded wrongly)"; rc=1; }
    [ "$(afr_sum xfer_misuse "${lg[@]}")" -eq 0 ] || { echo "FAIL: xfer_misuse=$(afr_sum xfer_misuse "${lg[@]}")"; rc=1; }
    case $(kit_kstr xfer "${lg[@]}") in on) ;; *) echo "FAIL: the xfer variant was not on (xfer=$(kit_kstr xfer "${lg[@]}")) under exec=owner"; rc=1 ;; esac
    [ "$(afr_sum cbs_xfer_lost "${lg[@]}")" -eq 0 ] || echo "NOTE: cbs_xfer_lost=$(afr_sum cbs_xfer_lost "${lg[@]}")"
  fi
  return "$rc"
}

kit_xfer_block() {  # kit_xfer_block <dir>
  local lg
  mapfile -t lg < <(kit_logs "$1")
  if [ ${#lg[@]} -eq 0 ]; then echo "  (no output: step skipped or failed before the layer ran)"; return 0; fi
  printf '  xfer=%s xfer_cbs=%s xfer_empty=%s xfer_bad=%s xfer_partial=%s xfer_cmds=%s a_cbs_xfer=%s b_cbs_xfer=%s cbs_xfer_partial=%s cbs_xfer_full=%s cbs_xfer_lost=%s xfer_misuse=%s\n' \
    "$(kit_kstr xfer "${lg[@]}")" "$(afr_sum xfer_cbs "${lg[@]}")" "$(afr_sum xfer_empty "${lg[@]}")" "$(afr_sum xfer_bad "${lg[@]}")" \
    "$(afr_sum xfer_partial "${lg[@]}")" "$(afr_sum xfer_cmds "${lg[@]}")" "$(afr_sum a_cbs_xfer "${lg[@]}")" "$(afr_sum b_cbs_xfer "${lg[@]}")" \
    "$(afr_sum cbs_xfer_partial "${lg[@]}")" "$(afr_sum cbs_xfer_full "${lg[@]}")" "$(afr_sum cbs_xfer_lost "${lg[@]}")" "$(afr_sum xfer_misuse "${lg[@]}")"
}

# ---- The present queue (ruling 22): WDB_AFR_PRESENT_QUEUE=app and =own as a pair -------------------------------------------------
kit_step_pq() {  # kit_step_pq <app|own>
  local q=$1 rc=0 lg
  need_knob WDB_AFR_PRESENT_QUEUE "the layer's own present queue (ruling 22)"
  afr_env owner ab 0
  export WDB_AFR_PRESENT_QUEUE=$q
  run_afr_smoke "afr-pq-$q" afr_draw,afr_inflight,afr_deep --windowed --frames 240 || rc=1
  mapfile -t lg < <(kit_logs "$rundir/smoke-afr-pq-$q")
  if [ ${#lg[@]} -gt 0 ]; then
    # The layer's own words about which queue it used (the line is the present lane's; not parsed here, quoted).
    grep -hiE 'present_?queue|own present queue' "${lg[@]}" 2>/dev/null | grep -v ' config: ' | head -3 | cut -c1-260 | sed 's/^/  layer: /'
    note "present_queue=$q lines=$(grep -hiE 'present_?queue' "${lg[@]}" 2>/dev/null | grep -vc ' config: ')"
    # AFR_INIT present_queue= is the queue the device took (P9, docs/AFR.md 12.8); present_queue_why= says why not when it fell back.
    if [ "$q" = own ] && ! grep -qh 'AFR_INIT .* present_queue=own ' "${lg[@]}" 2>/dev/null; then
      note "own queue not taken: $(grep -ohE 'present_queue_why=[a-z_]+' "${lg[@]}" 2>/dev/null | sort -u | tr '\n' ' ')"
    fi
  fi
  return "$rc"
}

# ---- Pacer (AFR_PACE) and latency (AFR_LAT) lines, when present -------------------------------------------------------------------
kit_pace_lat_block() {  # kit_pace_lat_block <label> <dir>
  local label=$1 d=$2 lg np nl
  mapfile -t lg < <(kit_logs "$d")
  [ ${#lg[@]} -gt 0 ] || return 0
  np=$(grep -hc ' AFR_PACE why=' "${lg[@]}" 2>/dev/null | awk '{s += $1} END {print s + 0}')
  nl=$(grep -hc ' AFR_LAT why=' "${lg[@]}" 2>/dev/null | awk '{s += $1} END {print s + 0}')
  if [ "$np" -eq 0 ]; then
    printf '  %-20s AFR_PACE: no lines (no pacer in this layer, or exec=both / AFR off)\n' "$label"
  else
    printf '  %-20s AFR_PACE mode=%s releases=%s held=%s late=%s runts=%s; hold_us p50=%s p99=%s; frame interval ft_us p50=%s p95=%s p99=%s; alt_pm=%s (0 = even pacing); I_us=%s svc_a_us=%s svc_b_us=%s\n' \
      "$label" "$(field "$(kit_tag_line AFR_PACE "${lg[0]}")" mode)" "$(kit_tsum AFR_PACE releases "${lg[@]}")" "$(kit_tsum AFR_PACE held "${lg[@]}")" \
      "$(kit_tsum AFR_PACE late "${lg[@]}")" "$(kit_tsum AFR_PACE runts "${lg[@]}")" "$(kit_tmax AFR_PACE hold_us_p50 "${lg[@]}")" \
      "$(kit_tmax AFR_PACE hold_us_p99 "${lg[@]}")" "$(kit_tmax AFR_PACE ft_us_p50 "${lg[@]}")" "$(kit_tmax AFR_PACE ft_us_p95 "${lg[@]}")" \
      "$(kit_tmax AFR_PACE ft_us_p99 "${lg[@]}")" "$(kit_tmax AFR_PACE alt_pm "${lg[@]}")" "$(kit_tmax AFR_PACE I_us "${lg[@]}")" \
      "$(kit_tmax AFR_PACE svc_a_us "${lg[@]}")" "$(kit_tmax AFR_PACE svc_b_us "${lg[@]}")"
    # The gauges above are current, so the why=destroy line (written after the swapchain's hard reset) reads 0; hr_* (2026-11-18)
    # are the estimator as the last hard reset of a non-empty one found it: what the pacer had learnt (AFR.md, AFR_PACE).
    if grep -qh ' AFR_PACE why=.* hr_I_us=' "${lg[@]}" 2>/dev/null; then
      printf '  %-20s AFR_PACE learnt (hr_*, at the last reset): I_us=%s svc_a_us=%s svc_b_us=%s samples a/b=%s/%s c_app_us=%s\n' "" \
        "$(kit_tmax AFR_PACE hr_I_us "${lg[@]}")" "$(kit_tmax AFR_PACE hr_svc_a_us "${lg[@]}")" "$(kit_tmax AFR_PACE hr_svc_b_us "${lg[@]}")" \
        "$(kit_tsum AFR_PACE hr_samples_a "${lg[@]}")" "$(kit_tsum AFR_PACE hr_samples_b "${lg[@]}")" "$(kit_tmax AFR_PACE hr_c_app_us "${lg[@]}")"
    else
      printf '  %-20s AFR_PACE has no hr_* fields (a layer before 2026-11-18): I_us / svc_* at destroy are 0 after the reset\n' ""
    fi
    if grep -qh ' AFR_PACE why=.* img_n=' "${lg[@]}" 2>/dev/null; then
      printf '  %-20s AFR_PACE images on screen (img_*): n=%s ft_us p50=%s p99=%s img_alt_pm=%s (0 = even cadence)\n' "" \
        "$(kit_tsum AFR_PACE img_n "${lg[@]}")" "$(kit_tmax AFR_PACE img_ft_us_p50 "${lg[@]}")" "$(kit_tmax AFR_PACE img_ft_us_p99 "${lg[@]}")" \
        "$(kit_tmax AFR_PACE img_alt_pm "${lg[@]}")"
    fi
  fi
  if [ "$nl" -eq 0 ]; then
    printf '  %-20s AFR_LAT: no lines (no latency accounting in this layer, or exec=both / AFR off)\n' ""
  else
    printf '  %-20s AFR_LAT frames=%s rec_a=%s rec_b=%s unready=%s; kick-to-release us A p50=%s p99=%s, B p50=%s p99=%s; added by AFR p50/p99 A %s/%s B %s/%s; ahead_avg_pm=%s\n' \
      "" "$(kit_tsum AFR_LAT frames "${lg[@]}")" "$(kit_tsum AFR_LAT rec_a "${lg[@]}")" "$(kit_tsum AFR_LAT rec_b "${lg[@]}")" "$(kit_tsum AFR_LAT unready "${lg[@]}")" \
      "$(kit_tmax AFR_LAT k2rel_a_us_p50 "${lg[@]}")" "$(kit_tmax AFR_LAT k2rel_a_us_p99 "${lg[@]}")" "$(kit_tmax AFR_LAT k2rel_b_us_p50 "${lg[@]}")" \
      "$(kit_tmax AFR_LAT k2rel_b_us_p99 "${lg[@]}")" "$(kit_tmax AFR_LAT added_a_us_p50 "${lg[@]}")" "$(kit_tmax AFR_LAT added_a_us_p99 "${lg[@]}")" \
      "$(kit_tmax AFR_LAT added_b_us_p50 "${lg[@]}")" "$(kit_tmax AFR_LAT added_b_us_p99 "${lg[@]}")" "$(kit_tmax AFR_LAT ahead_avg_pm "${lg[@]}")"
  fi
  return 0
}

# ---- Single-card isolation of device B (ruling 26 context; WP12): can a D3D12 game run AFR on this one card? -------------------------
# kit_step_iso_afr <exec> <verify>: AFR with WDB_TEST_ISOLATE=got and the layer deciding b_exec alone (WDB_TEST_B_EXEC is NOT set, as for
# a game), on `bda` (buffer device addresses through push constants and a pointer table, with a swapchain) plus the AFR scenarios.
# The verdict goes to $rundir/iso-afr-<exec>.verdict ("yes ..." or "no ...") and to the summary in plain words.
kit_step_iso_afr() {
  local ex=$1 ver=$2 rc=0 d why="" lg f iso topo st
  kit_require
  kit_iso_gate
  afr_env "$ex" ab "$ver"
  export WDB_TEST_ISOLATE=got
  unset WDB_TEST_B_EXEC
  note "scenarios: bda,afr_draw,afr_inflight; WDB_TEST_ISOLATE=got, b_exec decided by the layer"
  run_afr_smoke "afr-iso-$ex" bda,afr_draw,afr_inflight --windowed --frames 120 || rc=1
  d=$rundir/smoke-afr-iso-$ex
  mapfile -t lg < <(kit_logs "$d")
  if [ ${#lg[@]} -eq 0 ]; then why="no layer log"; fi
  for f in "${lg[@]}"; do
    grep -q ' AFR_INIT ' "$f" || continue   # a process that never brought AFR up (the scenario list's non-layer helpers)
    iso=$(grep -h ' MIRROR_ISOLATE ' "$f" | head -1)
    topo=$(grep -h ' MIRROR_TOPOLOGY ' "$f" | head -1)
    st=$(grep -h ' MIRROR_STATS ' "$f" | tail -1)
    if [ -z "$iso" ]; then why="$why no MIRROR_ISOLATE line in ${f##*/};"; continue; fi
    [ "$(field "$iso" result)" = ok ] || why="$why isolation result=$(fv "$iso" result) reason=$(fv "$iso" reason) in ${f##*/};"
    [ "$(field "$topo" topology)" = SameIso ] || why="$why topology=$(fv "$topo" topology) (not SameIso) in ${f##*/};"
    if [ -n "$st" ]; then [ "$(field "$st" b_exec)" = full ] || why="$why final b_exec=$(fv "$st" b_exec) in ${f##*/};"; fi
  done
  [ "$rc" -eq 0 ] || why="$why the run itself failed (see the step log);"
  if [ -z "$why" ]; then
    echo "yes exec=$ex: B executed in its own VM, the bda scenario and AFR ran, no handover failure" > "$rundir/iso-afr-$ex.verdict"
    echo "ISOLATED AFR (exec=$ex): yes. A D3D12 game can be tried on this one card."
  else
    echo "no exec=$ex:$why" > "$rundir/iso-afr-$ex.verdict"
    echo "ISOLATED AFR (exec=$ex): NO:$why"
    rc=1
  fi
  note "isolated afr exec=$ex: $(cut -c1-200 "$rundir/iso-afr-$ex.verdict")"
  return "$rc"
}

# The overall answer for the manual game step: both runs "yes".
kit_iso_afr_ok() { [ "$(cut -d' ' -f1 "$1/iso-afr-both.verdict" 2>/dev/null)" = yes ]; }

kit_iso_block() {  # kit_iso_block <rundir>
  local r=$1 v ex
  kit_iso_note
  echo "  mirror isolation (smoke_mirror_iso, run_stage1.sh's step): $(grep -h ' MIRROR_ISOLATE ' "$r"/smoke-iso/layer-*.log 2>/dev/null | head -1 | sed 's/.* MIRROR_ISOLATE //' | cut -c1-200)"
  [ -f "$r/smoke-iso/iso-verdict.txt" ] && echo "    verdict: $(cat "$r/smoke-iso/iso-verdict.txt")"
  for ex in both owner; do
    v=$(cat "$r/iso-afr-$ex.verdict" 2>/dev/null)
    if [ -z "$v" ]; then echo "  AFR with WDB_TEST_ISOLATE=got, exec=$ex: not run (step skipped or failed before a verdict)"; continue; fi
    echo "  AFR with WDB_TEST_ISOLATE=got, exec=$ex: $v"
  done
  if kit_iso_afr_ok "$r"; then
    echo "  => A D3D12 game CAN run AFR on this one card (B has its own VM; exec=both with verification passed on bda). The Darktide step (c) applies."
  else
    echo "  => A D3D12 game can NOT be shown to run AFR on this one card by this run: see the first reason above. Step (c) is not worth running."
  fi
}

# ---- Summary blocks and the one-line meaning of the present probe's verdict ---------------------------------------------------------
kit_probe_meaning() {
  case $1 in
    own_queue_ok) echo "ruling 22 holds on this driver: a queue of its own on another family presents, and runs while the graphics queue is busy" ;;
    own_queue_concurrent_but_slowed) echo "the own queue runs concurrently but its copy is slowed (shader-engine contention): it may not meet a frame budget" ;;
    own_queue_presents_but_serialised) echo "the own queue presents but waits for the graphics queue: ruling 22's benefit is not there on this driver" ;;
    no_second_family) echo "no queue family besides the graphics one supports transfer: the own-queue path cannot exist here" ;;
    present_refused) echo "the driver refused to present from the other family: the own queue is not possible on this surface" ;;
    fail) echo "the probe could not decide (read PRESENT_PROBE_VERDICT_REASON)" ;;
    skip) echo "no window surface: not measured" ;;
    *) echo "unknown verdict" ;;
  esac
}

kit_wave2_outcomes() {  # kit_wave2_outcomes <rundir> <with isolation 1|0>
  local r=$1 iso=${2:-0} k v
  echo
  echo "Layer knob list (the layer's own 'config:' lines; a step for a knob the layer does not list SKIPs):"
  if [ -s "$r/knobs.txt" ]; then
    for k in $kit_layer_knob_list; do
      if grep -qx "$k" "$r/knobs.txt"; then v=listed; else v="NOT listed"; fi
      printf '  %-26s %s\n' "$k" "$v"
    done
  else
    echo "  [not read: bin/vkcheck missing or the layer_knobs step did not run]"
  fi
  echo
  echo "Window size check (wdb_smoke asks for 2560x1440 with size hints; without the layer):"
  if [ -f "$r/window-check/stdout.txt" ]; then
    v=$(grep -m1 '^SMOKE_EXTENT ' "$r/window-check/stdout.txt")
    if [ -z "$v" ]; then echo "  no SMOKE_EXTENT line"
    elif grep -q '^SMOKE_EXTENT .* MISMATCH' "$r/window-check/stdout.txt"; then
      echo "  !!! WARNING: THE SURFACE DID NOT GIVE THE REQUESTED SIZE: ${v#SMOKE_EXTENT } !!!"
      echo "  !!! the full-size handover figures below are for a smaller frame than 2560x1440 !!!"
    else echo "  ${v#SMOKE_EXTENT }"; fi
  else echo "  [not run]"; fi
  echo
  echo "Deferred present (AFR.md section 12; exec=owner pattern ab; depth 2 against WDB_AFR_DEPTH=0, Stage 2a's blocking handover):"
  kit_deferred_block "depth 2" "$r/smoke-afr-deferred-d2"
  kit_deferred_block "depth 0" "$r/smoke-afr-deferred-d0"
  echo
  echo "Transport rungs (AFR.md section 13; WDB_AFR_TRANSPORT caps the ladder; handover times are log2 bucket edges of the whole handover,"
  echo "not a transfer speed: speed only from AFR_FRAME total_us or the xfer_bench table (AFR_XFER_BENCH)):"
  kit_transport_block "$r"
  echo
  echo "xfer variant (afr_mixed, afr_layout under exec=owner):"
  kit_xfer_block "$r/smoke-afr-xfer"
  echo
  echo "Pacer and latency lines (AFR_PACE / AFR_LAT, per run; worst process for percentiles) and the present-queue pair (WDB_AFR_PRESENT_QUEUE=app / own):"
  for v in afr-deferred-d2 afr-gpuload afr-pq-app afr-pq-own afr-fullsize-b afr-fullsize-ab; do kit_pace_lat_block "$v" "$r/smoke-$v"; done
  for v in app own; do
    if [ -d "$r/smoke-afr-pq-$v" ]; then kit_deferred_block "present queue $v" "$r/smoke-afr-pq-$v"; else printf '  %-20s [not run: step skipped, e.g. the layer does not list WDB_AFR_PRESENT_QUEUE]\n' "present queue $v"; fi
  done
  if [ "$iso" = 1 ]; then
    echo
    echo "Single-card isolation of device B (can a D3D12 game run AFR on this one card?):"
    kit_iso_block "$r"
  fi
  return 0
}
