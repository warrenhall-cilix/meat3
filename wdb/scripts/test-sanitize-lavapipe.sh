#!/usr/bin/env bash
# Sanitizer and validation bench on lavapipe (docs/SANITIZE.md): the layer's mirror and AFR paths under AddressSanitizer +
# UndefinedBehaviorSanitizer (with leak checking), under ThreadSanitizer, and under the Khronos validation layer, which in
# the normal layer order sits below WDB and so sees what WDB sends to device A (its own handover work included). Same arm64
# Debian trixie base as scripts/test-afr-lavapipe.sh, plus Debian's debug symbols for Mesa, the loader, libX11 and libxcb (the reports
# then name driver functions); own build directories (build-san-asan, build-san-tsan, build-san-plain).
#   scripts/test-sanitize-lavapipe.sh [--steps 1,2,3] [--only 1.3,2.5] [--rebuild-image]
#
#   Step 1  ASan + UBSan (WDB_SANITIZE=address,undefined; LSan on, scripts/sanitize/lsan.supp):
#           1.1 build, ctest; 1.2 no layer (baseline: what the driver / loader / tool report on their own);
#           1.3 mirror, b_exec=full: the full smoke list, one process per scenario (+ windowed present);
#           1.4 afr exec=both + WDB_AFR_VERIFY=1: afr_clear / afr_draw / afr_inflight;
#           1.5 afr exec=owner, patterns ab / b / aab: the three afr scenarios each; afr_draw with WDB_HUD=full and
#               WDB_TEST_AFR_MARK=1 (the HUD's pass behind the copy-in); afr_draw with WDB_AFR_TRUE_DONE=1 (the watchers);
#           1.6 swapchain recreation under afr (present_static --present-case recreate, and two_swapchains);
#           1.7 B stalls: mirror degrade (compute, after_degrade, after_degrade_mt), mirror lost (compute), the AFR bench's
#               handover stall (afr_clear, afr_draw), and B abandoned at teardown (WDB_TEST_B_ABANDON=hold: compute, afr_clear);
#           1.8 teardown and fallback paths: vkcube under afr (an uninstrumented program: the runtime is LD_PRELOADed),
#               a bogus WDB_GPU_B (pass-through), mirror record_only;
#           1.9 the deferred present (Stage 2b P1 and the wave 2 present lane), depth 2: afr_deep / afr_recreate / afr_idle /
#               afr_acquire with the present thread delayed 20 ms, afr_late, the B stall, the frame-start gate at its opt-in site;
#           1.10 the overlapped dependency copy (ruling 57, WDB_AFR_DEPSYNC_WAIT=gpu): afr_dep_pingpong / afr_dep_accum, a late
#               copy with vkQueueWaitIdle / vkDeviceWaitIdle after every present, a failed copy (its helper thread and shared state),
#               vkDestroyDevice with no idle call and a copy in flight (WDB_SMOKE_EXIT_NO_IDLE=1, gpu and cpu).
#   Step 2  ThreadSanitizer (WDB_SANITIZE=thread): 2.1-2.10 as step 1 (the full list includes mt_record and mt_submit,
#           2.7 after_degrade_mt). Every report with a layer frame in an access stack fails the step; driver reports are
#           sorted by scripts/sanitize/tsan-driver.supp (applied by the classifier, never at run time: see that file);
#           a report no rule names, or one with an access stack TSan could not restore, is class=other (WARN).
#   Step 3  Khronos validation layer (build-san-plain, no sanitizer; synchronisation validation on). The loader puts the
#           implicit WDB ABOVE a VVL named in VK_INSTANCE_LAYERS, so the normal arrangement already validates what WDB sends
#           to device A, its own work included. 3.1 build; 3.2 the normal chain is application, WDB, VVL, driver, and VVL
#           reports the layer's own failed dma-buf probe allocation on A (positive control, best-practices on); 3.3 the
#           "oracle" chain (WDB as an explicit layer listed after VVL: application, VVL, WDB) does not see it; 3.4-3.8 in the
#           normal chain: mirror full list, afr exec=both + verify, exec=owner ab / b / aab and with the HUD, swapchain
#           recreation, the B stalls (the afr handover stall at depth 0 and 2, and at depth 0 with the xfer variant off:
#           ruling 28's transitions). Every normal-chain run has VK_LAYER_WDB_sync_trace between WDB and VVL (the call trace),
#           and scripts/sanitize/vvl_check.py judges its messages against scripts/sanitize/vvl-exceptions.tsv, the list the
#           AFR bench's step 17 uses too: a listed message whose conditions hold in the run is a documented exception
#           (VVL_EXCEPTION, not an error). Every other message goes to the oracle: the same run with VVL above WDB. A VUID both
#           report as often is the application's (WARN), one only the normal chain reports is the layer's (FAIL), one both report
#           but the normal chain more often is a WARN (VVL_MIXED). Every run must print DIAG vvl_loaded=1.
#
# Results: a sub-check FAILs on any hard check (a layer report, a crash, a timeout, a missing SMOKE line, a wrong AFR state);
# it is a WARN only when nothing hard failed and something needs a look: an application's VUID, a sanitizer report of
# class=other (nobody's yet), in N.2 a sanitizer stopping a process with no layer loaded. WARN does not fail the bench.
#
# Every sanitizer run uses --no-fork (wdb_smoke's forked children leave through _exit, which skips the leak check), its own
# directory (build-san-logs/<asan|tsan|vvl>/<label>/: stdout, stderr, layer log, san.<pid> reports, vvl.txt), and is classified by
# scripts/sanitize/classify.py: class=layer (a layer frame in a relevant stack: a finding), suppressed, other. The final
# table lists every distinct layer signature; build-san-logs/findings-<asan|tsan>.txt has the full reports.
# Docker rules as the other benches: always --rm, a hard timeout on every in-container command, a named container that is
# killed on timeout / interrupt. Env: WDB_LAVAPIPE_PLATFORM (linux/arm64), WDB_LAVAPIPE_BASE (debian:trixie),
# WDB_SAN_TIMEOUT (total seconds, 10800), WDB_SMOKE_STEP_TIMEOUT (seconds per run, 900), WDB_LAVAPIPE_DOCKER_ARGS,
# WDB_SAN_JOBS (build jobs, 4), LP_NUM_THREADS (lavapipe threads, 2).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
total_timeout=${WDB_SAN_TIMEOUT:-10800}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-900}
jobs=${WDB_SAN_JOBS:-4}
lp_threads=${LP_NUM_THREADS:-2}

# The smoke list as the mirror bench runs it (all = 16 scenarios), and the scenarios that must pass.
full_list="compute render_dynamic render_renderpass timeline binary_chain fences queries descriptors secondary mt_record mt_submit churn bda hostmem upload_readback"
must_pass="compute render_dynamic render_renderpass timeline binary_chain fences queries descriptors secondary mt_record mt_submit churn hostmem upload_readback"
afr_scenarios="afr_clear afr_draw afr_inflight"
afr_frames=${WDB_AFR_FRAMES:-12}

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps="1,2,3"; only=""
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
      --only) shift; only=$1 ;;
    esac
    shift
  done
  cd /src
  export HOME=/root
  logs=/src/build-san-logs
  classify=/src/scripts/sanitize/classify.py
  lsan_supp=/src/scripts/sanitize/lsan.supp
  tsan_rules=/src/scripts/sanitize/tsan-driver.supp
  failed=0
  declare -A step_result
  rows=()
  # A sub-check is FAIL when anything called bad() (sub_hard) or its function returned non-zero; WARN when only warn() was
  # called (an application's validation error, a sanitizer report that is nobody's yet); else PASS.
  sub_ok=1; sub_note=""; sub_warn=0; sub_hard=0
  soft_stop=0  # N.2 only: a sanitizer stopping a process with no layer loaded is the driver's / tool's (WARN)
  san=none; B=""; smoke=""; layer_so=""; runtime_so=""; stdcxx_so=""
  stack_fmt='    #%n %p %F %L {%m}'

  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; step_ok=0; sub_ok=0; sub_hard=1; }
  warn() { printf 'WARN: %s\n' "$*"; sub_ok=0; sub_warn=1; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1 "LP_NUM_THREADS=$lp_threads")
  xvfb=(xvfb-run -a -s "-screen 0 1280x720x24")
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  run_step() {
    local n=$1 title=$2 fn=$3
    case ",$steps," in *",$n,"*) ;; *) return 0 ;; esac
    say "STEP $n: $title"
    step_ok=1
    local row=${#rows[@]}
    rows+=("")
    "$fn" || step_ok=0
    if [ "$step_ok" -eq 1 ]; then step_result[$n]="PASS $title"; else step_result[$n]="FAIL $title"; failed=1; fi
    rows[$row]="$n|${step_result[$n]%% *}|$title|"
  }
  run_sub() {
    local id=$1 title=$2; shift 2
    if [ -n "$only" ]; then case ",$only," in *",$id,"*) ;; *) return 0 ;; esac; fi
    say "$id: $title"
    sub_ok=1; sub_note=""; sub_warn=0; sub_hard=0
    "$@" || { sub_ok=0; sub_hard=1; }
    local res=PASS
    if [ "$sub_ok" -ne 1 ]; then
      if [ "$sub_hard" -eq 0 ] && [ "$sub_warn" -eq 1 ]; then res=WARN; else res=FAIL; failed=1; step_ok=0; fi
    fi
    rows+=("  $id|$res|$title|$sub_note")
  }

  # ---- builds and manifests ----------------------------------------------------------------------------------------
  # build <dir> <WDB_SANITIZE value>
  build() {
    local dir=$1 sz=$2
    say "configure + build $dir (WDB_SANITIZE=${sz:-none}, -j$jobs)"
    to 1500 cmake -S . -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo "-DWDB_SANITIZE=$sz" >"/tmp/cmake-${dir##*/}.log" 2>&1 \
      || { tail -30 "/tmp/cmake-${dir##*/}.log"; bad "cmake configure failed ($dir)"; return 1; }
    to 5400 cmake --build "$dir" -- -j"$jobs" >"/tmp/build-${dir##*/}.log" 2>&1 \
      || { grep -E 'error|FAILED' -B2 -A6 "/tmp/build-${dir##*/}.log" | head -60; bad "build failed ($dir)"; return 1; }
    [ -x "$dir/tools/wdb_smoke/wdb_smoke" ] || { bad "$dir: wdb_smoke was not built"; return 1; }
  }
  # use_build <dir>: the implicit manifest points at this build's layer (steps 1 and 2; 3.2).
  use_build() {
    B=$1; smoke=$B/tools/wdb_smoke/wdb_smoke; layer_so=$B/libVkLayer_wdb_afr.so
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$layer_so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
    runtime_so=$(ldd "$layer_so" | awk '/libasan|libtsan/ {print $3; exit}')
    stdcxx_so=$(ldd "$layer_so" | awk '/libstdc\+\+/ {print $3; exit}')
  }
  drop_implicit() { rm -f "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json"; }
  # The layer as an EXPLICIT layer (no enable / disable environment) for step 3's oracle: listed after VVL in
  # VK_INSTANCE_LAYERS, the loader puts it below VVL, which then sees the application's calls only.
  explicit_dir=/tmp/wdb-explicit
  make_explicit() {
    mkdir -p "$explicit_dir"
    sed "s|@WDB_LIBRARY_PATH@|$layer_so|" layer/VkLayer_wdb_afr.json.in | python3 -c '
import json, sys
d = json.load(sys.stdin)
d["layer"].pop("enable_environment", None)
d["layer"].pop("disable_environment", None)
print(json.dumps(d, indent=2))' >"$explicit_dir/VkLayer_wdb_afr.json"
  }

  # ---- one run ------------------------------------------------------------------------------------------------------
  # senv for the current $san, reports into <dir>/san.<pid>.
  make_senv() {
    local dir=$1
    case $san in
      asan) senv=("ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:exitcode=86:detect_odr_violation=2:check_initialization_order=1:log_path=$dir/san:stack_trace_format='$stack_fmt'"
                  "LSAN_OPTIONS=suppressions=$lsan_supp:print_suppressions=1"
                  "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1:exitcode=86:log_path=$dir/san:stack_trace_format='$stack_fmt'") ;;
      tsan) senv=("TSAN_OPTIONS=halt_on_error=0:exitcode=0:second_deadlock_stack=1:history_size=7:log_path=$dir/san:stack_trace_format='$stack_fmt'") ;;
      *) senv=() ;;
    esac
  }
  # srun <label> [ENV=VAL...] -- <command...>: one process (tree) with the sanitizer options; sets run_rc, run_dir and
  # run_san_stopped, then classifies its reports: class=layer fails the sub-check, class=other makes it a WARN (a report kind
  # or a module no rule names: someone must look at it).
  srun() {
    local label=$1; shift
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    run_dir=$logs/$san/$label; rm -rf "$run_dir"; mkdir -p "$run_dir"
    make_senv "$run_dir"
    run_rc=0; run_san_stopped=0
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$run_dir" "${senv[@]}" "${envs[@]}" "$@" >"$run_dir/stdout.txt" 2>"$run_dir/stderr.txt" || run_rc=$?
    [ "$run_rc" -eq 124 ] || [ "$run_rc" -eq 137 ] && bad "$label: timed out after ${run_timeout}s"
    if [ "$san" = asan ] || [ "$san" = tsan ]; then
      local files=() out lay oth nrep
      for f in "$run_dir"/san.*; do [ -f "$f" ] && files+=("$f"); done
      out=$(python3 "$classify" --run "$san/$label" --layer libVkLayer_wdb_afr.so --rules "$tsan_rules" --findings "$logs/findings-$san.txt" ${files[@]+"${files[@]}"})
      printf '%s\n' "$out" >>"$logs/reports-$san.txt"
      printf '%s\n' "$out" | grep -E '^SAN_REPORT .* class=layer' | cut -c1-260 || true
      printf '%s\n' "$out" | grep '^SAN_SUMMARY'
      lay=$(printf '%s\n' "$out" | grep '^SAN_SUMMARY' | grep -oE 'layer=[0-9]+' | cut -d= -f2)
      oth=$(printf '%s\n' "$out" | grep '^SAN_SUMMARY' | grep -oE 'other=[0-9]+' | cut -d= -f2)
      nrep=$(printf '%s\n' "$out" | grep '^SAN_SUMMARY' | grep -oE 'reports=[0-9]+' | cut -d= -f2)
      [ "${lay:-0}" -eq 0 ] || bad "$label: ${lay} sanitizer report(s) with a layer frame"
      [ "${oth:-0}" -eq 0 ] || { warn "$label: ${oth} sanitizer report(s) of class=other (nobody's yet: see $logs/reports-$san.txt)"; sub_note="${sub_note:+$sub_note; }other: $label"; }
      if [ "$run_rc" -eq 86 ]; then
        run_san_stopped=1
        if [ "$soft_stop" -eq 1 ] && [ "${lay:-0}" -eq 0 ] && [ "${nrep:-0}" -gt 0 ]; then warn "$label: the sanitizer stopped the process (exit 86) on a report that is not the layer's"
        else bad "$label: the sanitizer stopped the process (exit 86)"; fi
      fi
      tot_layer=$((tot_layer + ${lay:-0}))
      tot_runs=$((tot_runs + 1))
    fi
    return 0
  }
  tot_layer=0; tot_runs=0; run_san_stopped=0; run_rc=0; run_dir=""

  # smoke1 <label> <scenario> <want: pass|degrade|lost> [ENV=VAL...] [-- wdb_smoke args...]: one scenario in its own
  # process (windowed under xvfb when the args say --windowed).
  smoke1() {
    local label=$1 scen=$2 want=$3; shift 3
    local envs=() args=() runner=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && { shift; args=("$@"); }
    case " ${args[*]-} " in *" --windowed "*) runner=("${xvfb[@]}") ;; esac
    srun "$label" ${envs[@]+"${envs[@]}"} -- ${runner[@]+"${runner[@]}"} "$smoke" --no-fork --out "$logs/$san/$label" --timeout 300 --scenario "$scen" ${args[@]+"${args[@]}"}
    local out=$run_dir/stdout.txt line res
    # Every VVL run must really have the validation layer (an empty vvl.txt otherwise reads as "no errors").
    if [ "$san" = vvl ]; then grep -q '^DIAG vvl_loaded=1' "$out" || bad "$label: the Khronos validation layer is not loaded (DIAG vvl_loaded=1 missing)"; fi
    # A sanitizer that stopped the process already decided the run (srun); the scenario's own result was never printed.
    [ "$run_san_stopped" -eq 1 ] && return 0
    line=$(grep -E "^SMOKE scenario=$scen " "$out" | tail -1 || true)
    res=$(field "$line" result)
    case $want in
      pass|degrade)
        if [ -z "$line" ]; then bad "$label: no SMOKE line for $scen (rc=$run_rc; $(tail -2 "$run_dir/stderr.txt" | tr '\n' ' ' | cut -c1-200))"
        elif [ "$res" = fail ]; then
          if [ "$san" = vvl ] && printf '%s' "$line" | grep -q 'validation error(s) with the Khronos validation layer loaded'; then :
          else bad "$label: $(printf '%s' "$line" | cut -c1-240)"; fi
        elif [ "$res" = skip ]; then case " $must_pass " in *" $scen "*) bad "$label: $scen skipped: $(printf '%s' "$line" | cut -c1-200)" ;; *) echo "  skip: $(printf '%s' "$line" | cut -c1-200)" ;; esac
        fi
        if [ "$want" = degrade ]; then grep -q 'MIRROR_B_DEGRADED ' "$run_dir"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_B_DEGRADED"; fi ;;
      lost)
        printf '%s' "$line" | grep -q 'result=fail reason=.*VK_ERROR_DEVICE_LOST' || bad "$label: $scen did not fail with VK_ERROR_DEVICE_LOST: $(printf '%s' "$line" | cut -c1-200)"
        grep -q 'MIRROR_B_LOST ' "$run_dir"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_B_LOST" ;;
    esac
    # WDB_SMOKE_EXIT_NO_IDLE leaves the program's objects to vkDestroyDevice on purpose: the layer names them (MIRROR_LEAK), which is
    # the expected report there; the sanitizers still judge what the layer itself leaks or races.
    case $label in
      ov-exit-noidle-*) ;;
      *) if grep -h 'MIRROR_LEAK ' "$run_dir"/layer-*.log 2>/dev/null | head -3; then bad "$label: MIRROR_LEAK"; fi ;;
    esac
    local ms
    for f in "$run_dir"/layer-*.log; do
      [ -f "$f" ] || continue
      ms=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -z "$ms" ] && continue
      case " $ms " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: ${f##*/}: $(printf '%s' "$ms" | grep -oE 'b_calls_after_degrade=[^ ]*' || echo 'no b_calls_after_degrade')" ;; esac
    done
  }

  # afr_check <label> <kind: on|handover|verify|off_handover>: the AFR state of the scenario's process (the one with
  # AFR_SWAPCHAIN), from the layer log. The AFR bench asserts much more; here it proves the path under test really ran.
  afr_check() {
    local label=$1 kind=$2 f st n=0
    for f in "$run_dir"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_SWAPCHAIN ' "$f" || continue
      n=$((n + 1))
      grep -q 'AFR_INIT .*state=on' "$f" || bad "$label: no AFR_INIT state=on"
      st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
      [ -n "$st" ] || { bad "$label: no AFR_STATS"; continue; }
      local ho hf vm vo
      ho=$(field "$st" handovers); hf=$(field "$st" handover_fail); vm=$(field "$st" verify_mismatch); vo=$(field "$st" verify_ok)
      case $kind in
        on|verify) [ "${ho:-0}" -gt 0 ] || bad "$label: handovers=${ho:-?}"; [ "${hf:-1}" -eq 0 ] || bad "$label: handover_fail=$hf"
                   [ "${vm:-1}" -eq 0 ] || bad "$label: verify_mismatch=$vm"
                   if [ "$kind" = verify ]; then [ "${vo:-0}" -gt 0 ] || bad "$label: verify_ok=${vo:-?}"; fi ;;
        off_handover) grep -q 'AFR_OFF .*reason=handover' "$f" || bad "$label: no AFR_OFF reason=handover" ;;
      esac
      sub_note="${sub_note:+$sub_note }${label##*/}:ho=${ho:-?}"
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log with AFR_SWAPCHAIN"
  }

  # ---- the suite (steps 1 and 2) ------------------------------------------------------------------------------------
  menv=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1)
  aenv=(WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug)
  wargs=(--windowed --frames "$afr_frames")

  s_build() {  # N.1
    build "$1" "$2" || return 1
    use_build "$1"
    local n; n=$(nm -D "$layer_so" | grep -c " U __${san}_" || true)
    echo "layer: $(nm -D "$layer_so" | grep -c ' T ') exported symbols, $n __${san}_ imports, runtime $runtime_so"
    [ "$n" -gt 0 ] || bad "the layer is not instrumented (no __${san}_ imports)"
    [ -n "$runtime_so" ] || bad "the layer does not link the $san runtime"
    [ "$(nm -D "$layer_so" | grep -c ' T ')" -eq 3 ] || bad "the sanitizer build exports more than the three loader entry points"
    # Every target must take its runtime link flags from ${WDB_STATIC_RUNTIME} (cmake/flags.cmake), which is empty in a
    # sanitizer build: a target with a literal -static-libstdc++ / -static-libgcc gets a private C++ runtime the sanitizer
    # does not see (alloc-dealloc mismatches missed, exceptions split across two runtimes).
    local st; st=$(awk '/^build /{t=$2} /-static-lib(stdc\+\+|gcc)/{print t}' "$B/build.ninja" | sort -u | head -5 | tr '\n' ' ')
    [ -z "$st" ] || bad "targets link the C++ runtime statically in the sanitizer build (use \${WDB_STATIC_RUNTIME}): $st"
    # The unit tests under the sanitizer (doctest); reports land in the ctest log.
    make_senv "$logs/$san/ctest"; mkdir -p "$logs/$san/ctest"
    to 1800 env "${senv[@]}" LP_NUM_THREADS="$lp_threads" ctest --test-dir "$B" --output-on-failure >"$logs/$san/ctest/ctest.txt" 2>&1 \
      || { tail -30 "$logs/$san/ctest/ctest.txt"; bad "ctest failed under $san"; }
    grep -E 'tests passed|tests failed' "$logs/$san/ctest/ctest.txt" || true
    local files=() out
    for f in "$logs/$san/ctest"/san.*; do [ -f "$f" ] && files+=("$f"); done
    out=$(python3 "$classify" --run "$san/ctest" --rules "$tsan_rules" ${files[@]+"${files[@]}"})
    printf '%s\n' "$out" | tail -5
    # Reports the classifier put under a rule of tsan-driver.supp (class=suppressed: each rule says why) are listed above
    # and do not fail the step; every other report does (class=layer or class=other).
    local sum nrep; sum=$(printf '%s\n' "$out" | grep '^SAN_SUMMARY' | tail -1)
    nrep=$(( $(printf '%s' "$sum" | grep -oE ' layer=[0-9]+' | cut -d= -f2 || echo 0) + $(printf '%s' "$sum" | grep -oE ' other=[0-9]+' | cut -d= -f2 || echo 0) ))
    [ "${nrep:-0}" -eq 0 ] || bad "ctest: $nrep sanitizer report(s) in the unit tests (see $logs/$san/ctest)"
    sub_note="$n __${san}_ imports; $(grep -oE '[0-9]+% tests passed.*' "$logs/$san/ctest/ctest.txt" | head -1)"
  }
  s_baseline() {  # N.2: no layer at all. Only "the driver / tool reported something" is a WARN; a crash, a missing SMOKE line
    # or a failed scenario stays a FAIL.
    local before=$tot_layer
    drop_implicit
    soft_stop=1
    smoke1 nolayer-compute compute pass
    smoke1 nolayer-afr_draw afr_draw pass -- "${wargs[@]}"
    soft_stop=0
    use_build "$B"
    [ "$tot_layer" -eq "$before" ] || bad "a report classified as the layer's without the layer loaded (classifier bug)"
    sub_note="$(grep -h '^SAN_SUMMARY run=[a-z]*/nolayer' "$logs/reports-$san.txt" | sed 's/^SAN_SUMMARY run=//' | tr '\n' ' ')"
  }
  s_mirror() {  # N.3
    local s
    for s in $full_list; do smoke1 "mirror-$s" "$s" pass "${menv[@]}" WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1; done
    smoke1 mirror-present present pass "${menv[@]}" WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 -- --windowed --frames 30
    sub_note="$(echo $full_list | wc -w) scenarios + windowed present"
  }
  s_afr_both() {  # N.4
    local s
    for s in $afr_scenarios; do
      smoke1 "afr-both-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 -- "${wargs[@]}"
      afr_check "afr-both-$s" verify
    done
  }
  s_afr_owner() {  # N.5
    local p s
    for p in ab b aab; do
      for s in $afr_scenarios; do
        smoke1 "afr-$p-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p -- "${wargs[@]}"
        afr_check "afr-$p-$s" on
      done
    done
    # The HUD's overlay submit and present semaphore chain behind the handover's copy-in (filter_present), and the test
    # mark writes into the A staging buffer.
    smoke1 afr-ab-hud afr_draw pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_HUD=full WDB_TEST_AFR_MARK=1 -- "${wargs[@]}"
    afr_check afr-ab-hud on
    grep -q 'HUD_SWAPCHAIN ' "$run_dir"/layer-*.log 2>/dev/null || bad "afr-ab-hud: no HUD_SWAPCHAIN (the HUD did not engage)"
    # WDB_AFR_TRUE_DONE=1 (docs/AFR.md 19.4): the per-device watcher threads, their fence pools and the empty submits on A and B
    smoke1 afr-ab-truedone afr_draw pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_TRUE_DONE=1 -- "${wargs[@]}"
    afr_check afr-ab-truedone on
    grep -q 'AFR_TDONE_INIT .*state=on' "$run_dir"/layer-*.log 2>/dev/null || bad "afr-ab-truedone: no AFR_TDONE_INIT state=on"
  }
  s_recreate() {  # N.6
    smoke1 afr-recreate present_static pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab -- --windowed --present-case recreate --frames 100
    afr_check afr-recreate on
    smoke1 afr-two-swapchains present_static pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab -- --windowed --present-case two_swapchains --frames 30
    afr_check afr-two-swapchains on
  }
  s_stall() {  # N.7: the stall cases of both benches (mirror 5.5 / 5.14 / 5.15, afr 6.1)
    local s
    for s in compute after_degrade after_degrade_mt; do
      smoke1 "stall-degrade-$s" "$s" degrade "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_STALL=1 WDB_B_FAIL=degrade -- --frames 20
    done
    smoke1 stall-lost-compute compute lost "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_STALL=1 WDB_B_FAIL=lost
    for s in afr_clear afr_draw; do
      smoke1 "afr-stall-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 -- "${wargs[@]}"
      afr_check "afr-stall-$s" off_handover
      grep -q 'MIRROR_B_DEGRADED reason=handover_timeout' "$run_dir"/layer-*.log 2>/dev/null || bad "afr-stall-$s: no MIRROR_B_DEGRADED reason=handover_timeout"
    done
    # B abandoned at teardown (WDB_TEST_B_ABANDON=hold: mirror 5.19, afr 13.1): B hangs at vkDestroyDevice and is left running,
    # the process exits with B's threads alive.
    smoke1 abandon-compute compute degrade "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_ABANDON=hold WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=1000
    grep -q 'MIRROR_B_ABANDONED ' "$run_dir"/layer-*.log 2>/dev/null || bad "abandon-compute: no MIRROR_B_ABANDONED"
    smoke1 afr-abandon-afr_clear afr_clear pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_B_ABANDON=hold WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 -- "${wargs[@]}"
    grep -q 'MIRROR_B_ABANDONED ' "$run_dir"/layer-*.log 2>/dev/null || bad "afr-abandon-afr_clear: no MIRROR_B_ABANDONED"
  }
  s_teardown() {  # N.8
    # vkcube is not instrumented: the sanitizer runtime must be the first library in the process (LD_PRELOAD), or the
    # instrumented layer cannot load. libstdc++ is preloaded with it: vkcube is a C program, so without it the runtime's
    # __cxa_throw interceptor finds no real __cxa_throw when it starts and aborts (exit 86) at the layer's first throw
    # (guard.h prime_unwinder, run once at vkCreateInstance).
    if command -v vkcube >/dev/null 2>&1; then
      srun afr-vkcube WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_AFR_EXEC=owner \
        -- "${xvfb[@]}" env "LD_PRELOAD=$runtime_so${stdcxx_so:+ $stdcxx_so}" vkcube --c 60
      [ "$run_rc" -eq 0 ] || bad "afr-vkcube: vkcube exited $run_rc ($(tail -3 "$run_dir/stdout.txt" "$run_dir/stderr.txt" | tr '\n' ' ' | cut -c1-200))"
      afr_check afr-vkcube on
    else
      bad "vkcube missing (vulkan-tools)"
    fi
    smoke1 bogus-b compute pass WDB_ENABLE=1 WDB_MODE=mirror WDB_GPU_B=0000:ff:1f.7
    grep -q 'MIRROR_FALLBACK action=pass_through' "$run_dir"/layer-*.log 2>/dev/null || bad "bogus-b: no MIRROR_FALLBACK action=pass_through"
    local s
    for s in compute fences hostmem; do smoke1 "record_only-$s" "$s" pass "${menv[@]}" WDB_TEST_B_EXEC=record_only WDB_MIRROR_STRICT=1; done
  }

  s_deferred() {  # N.9: the deferred present (P1) and the wave 2 present lane: the present thread, its polls, drains, acquires
    local s
    for s in afr_deep afr_recreate afr_idle afr_acquire; do
      smoke1 "afr-deferred-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_AFR_PT_DELAY_MS=20 -- --windowed --frames 40
      afr_check "afr-deferred-$s" on
      grep -q 'AFR_PRESENT_THREAD .*state=started' "$run_dir"/layer-*.log 2>/dev/null || bad "afr-deferred-$s: the present thread did not start"
    done
    smoke1 afr-deferred-afr_late afr_late pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=b WDB_AFR_DEPTH=2 WDB_TEST_AFR_PT_DELAY_MS=20 \
      WDB_TEST_AFR_PRESENT_RESULT=10:suboptimal,20:out_of_date -- --windowed --frames 30
    # the B stall under the deferred present (stale records, AFR off) and the frame-start gate at its opt-in site
    smoke1 afr-deferred-stall afr_draw pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_B_STALL=handover \
      WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 -- "${wargs[@]}"
    afr_check afr-deferred-stall off_handover
    smoke1 afr-deferred-gate afr_clear pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_LATENCY=ultra WDB_AFR_LATENCY_SITE=present \
      WDB_TEST_PACE_FORCE=1 -- --windowed --frames 80
    afr_check afr-deferred-gate on
  }

  # N.10 (ruling 57): the overlapped dependency copy, WDB_AFR_DEPSYNC_WAIT=gpu: its helper thread and the state it shares with
  # the present, the submit hook and the idle calls. afr_dep_pingpong / afr_dep_accum; a late copy (WDB_TEST_DSYNC_HOLD_MS) with
  # vkQueueWaitIdle / vkDeviceWaitIdle after every present (WDB_SMOKE_IDLE_EVERY=1); a failed copy (WDB_TEST_DSYNC_FAIL).
  ov_check() {  # <label> <ok|fail>: the device that copied ran gpu; ok: no AFR_DEP_FAIL; fail: one, and AFR off
    local label=$1 want=$2 f n=0
    for f in "$run_dir"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'AFR_DEP_SYNC_TOTAL .* overlapped=[1-9]' "$f" || continue
      n=$((n + 1))
      grep -q 'AFR_DEP_INIT .*wait=gpu .*wait_knob=gpu wait_why=none' "$f" || bad "$label: no AFR_DEP_INIT wait=gpu"
      if [ "$want" = ok ]; then ! grep -qE 'AFR_DEP_FAIL |AFR_OFF ' "$f" || bad "$label: $(grep -ohE 'AFR_DEP_FAIL .*|AFR_OFF .*' "$f" | head -1)"
      else grep -q 'AFR_DEP_FAIL .*step=host_step' "$f" && grep -q 'AFR_OFF .*reason=dep_transfer' "$f" || bad "$label: no AFR_DEP_FAIL step=host_step / AFR_OFF reason=dep_transfer"; fi
      sub_note="${sub_note:+$sub_note }${label##*/}:$(grep -ohE 'AFR_DEP_SYNC_TOTAL .*' "$f" | grep -oE ' syncs=[0-9]+| overlapped=[0-9]+| drains=[0-9]+' | tr -d ' ' | tr '\n' ',')"
    done
    [ "$n" -ge 1 ] || bad "$label: no device with overlapped copies"
  }
  s_overlap() {  # N.10
    local s
    for s in afr_dep_pingpong afr_dep_accum; do
      smoke1 "ov-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto WDB_AFR_DEPSYNC_WAIT=gpu WDB_SMOKE_SELFCHECK=0 -- "${wargs[@]}"
      ov_check "ov-$s" ok
    done
    smoke1 ov-late-idle afr_dep_pingpong pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto WDB_AFR_DEPSYNC_WAIT=gpu \
      WDB_SMOKE_SELFCHECK=0 WDB_TEST_DSYNC_HOLD_MS=10 WDB_SMOKE_IDLE_EVERY=1 -- "${wargs[@]}"
    ov_check ov-late-idle ok
    smoke1 ov-fail afr_dep_accum pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto WDB_AFR_DEPSYNC_WAIT=gpu \
      WDB_SMOKE_SELFCHECK=0 WDB_TEST_DSYNC_FAIL=5 -- "${wargs[@]}"
    ov_check ov-fail fail
    # vkDestroyDevice with no idle call and the last copy held 300 ms on the helper (WDB_SMOKE_EXIT_NO_IDLE=1, 31 frames: the last
    # frame is A's, so nothing the program waits for waits for its copy; AFR bench 24.9). The program leaves its objects to the
    # device; the destroy must wait for the copy and return.
    local w
    for w in gpu cpu; do
      smoke1 "ov-exit-noidle-$w" afr_dep_accum pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPSYNC=auto WDB_AFR_DEPSYNC_WAIT=$w \
        WDB_SMOKE_SELFCHECK=0 WDB_TEST_DSYNC_HOLD_MS=300 WDB_SMOKE_EXIT_NO_IDLE=1 -- --windowed --frames 31
      grep -q '^SMOKE_EXIT_NO_IDLE destroy_device_ms=' "$run_dir/stdout.txt" || bad "ov-exit-noidle-$w: vkDestroyDevice did not return (no SMOKE_EXIT_NO_IDLE line)"
      if [ $w = gpu ]; then ov_check ov-exit-noidle-gpu ok; fi
    done
  }

  suite() {  # suite <N> <dir> <WDB_SANITIZE>
    local n=$1 dir=$2 sz=$3
    run_sub "$n.1" "build ($sz), instrumentation, ctest" s_build "$dir" "$sz"
    # --only without N.1: build (no ctest) when the directory has no build yet.
    [ -x "$dir/tools/wdb_smoke/wdb_smoke" ] || build "$dir" "$sz" || return 1
    use_build "$dir"
    run_sub "$n.2" "no layer: the driver's / tool's own reports (baseline)" s_baseline
    run_sub "$n.3" "mirror b_exec=full: full smoke list + windowed present" s_mirror
    run_sub "$n.4" "afr exec=both + WDB_AFR_VERIFY=1" s_afr_both
    run_sub "$n.5" "afr exec=owner, patterns ab / b / aab" s_afr_owner
    run_sub "$n.6" "afr swapchain recreation (recreate, two_swapchains)" s_recreate
    run_sub "$n.7" "B stalls: mirror degrade / lost, afr handover stall" s_stall
    run_sub "$n.8" "teardown / fallback: vkcube (LD_PRELOAD), bogus B, record_only" s_teardown
    run_sub "$n.9" "afr deferred present: afr_deep / recreate / idle / acquire / late, stall, gate" s_deferred
    run_sub "$n.10" "afr overlapped dependency copy (WDB_AFR_DEPSYNC_WAIT=gpu): helper thread, late copy + idle calls, failure" s_overlap
  }
  step1() { san=asan; smoke=""; suite 1 /src/build-san-asan address,undefined; }
  step2() { san=tsan; smoke=""; suite 2 /src/build-san-tsan thread; }

  # ---- step 3: the validation layer ----------------------------------------------------------------------------------
  # The loader puts implicit layers above the layers named in VK_INSTANCE_LAYERS (loader 1.4.309, checked by 3.2), so in the
  # normal arrangement (WDB implicit, VVL from VK_INSTANCE_LAYERS) the chain is application, WDB, VVL, driver: VVL validates
  # what WDB sends to device A, its own work included. The "application oracle" reverses it: WDB as an explicit layer
  # listed after VVL (application, VVL, WDB, driver), so VVL sees only the application's calls. A VUID the normal chain
  # reports and the oracle does not is the layer's.
  vvl=VK_LAYER_KHRONOS_validation
  vvl_json=/usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json
  vvl_common() {  # <log file>
    printf '%s\n' VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT VK_LAYER_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG \
      VK_LAYER_REPORT_FLAGS=error,warn VK_LAYER_ENABLE_MESSAGE_LIMIT=false "VK_LAYER_LOG_FILENAME=$1"
  }
  # venv_normal <label> / venv_oracle <label>: the environment of each arrangement (the oracle also needs drop_implicit).
  # The normal chain carries VK_LAYER_WDB_sync_trace between WDB and VVL (scripts/sanitize/sync_trace_layer.cpp, built by
  # 3.1): the trace of exactly what VVL validates, which vvl_check.py needs to apply the documented exceptions.
  trace_dir=/src/build-san-plain/sync_trace
  trace_layer=VK_LAYER_WDB_sync_trace
  vvl_list=/src/scripts/sanitize/vvl-exceptions.tsv
  vvl_judge=/src/scripts/sanitize/vvl_check.py
  build_trace_layer() {
    mkdir -p "$trace_dir"
    to 300 g++ -O1 -shared -fPIC -fvisibility=hidden -I third_party/Vulkan-Headers/include scripts/sanitize/sync_trace_layer.cpp \
      -o "$trace_dir/libVkLayer_wdb_sync_trace.so" || { bad "the trace layer (scripts/sanitize/sync_trace_layer.cpp) does not build"; return 1; }
    printf '{"file_format_version":"1.1.2","layer":{"name":"%s","type":"GLOBAL","library_path":"%s","api_version":"1.4.309","implementation_version":"1","description":"WDB bench: the calls between WDB and the validation layer"}}\n' \
      "$trace_layer" "$trace_dir/libVkLayer_wdb_sync_trace.so" >"$trace_dir/VkLayer_wdb_sync_trace.json"
  }
  venv_normal() {
    venv=(WDB_ENABLE=1 "VK_LAYER_PATH=$trace_dir:/usr/share/vulkan/explicit_layer.d" "VK_INSTANCE_LAYERS=$trace_layer:$vvl"
          "WDB_SYNC_TRACE=$logs/vvl/$1/sync-trace.txt")
    mapfile -t -O 4 venv < <(vvl_common "$logs/vvl/$1/vvl.txt")
  }
  venv_oracle() {
    venv=(WDB_ENABLE=1 "VK_LAYER_PATH=$explicit_dir:/usr/share/vulkan/explicit_layer.d" "VK_INSTANCE_LAYERS=$vvl:VK_LAYER_WDB_afr")
    mapfile -t -O 3 venv < <(vvl_common "$logs/vvl/$1/vvl.txt")
  }
  # The IDs of the validation messages (errors and warnings) in one run's vvl.txt, sorted, one per line.
  vuids_of() { grep -oE '^Validation (Error|Warning): \[ [^ ]+ \]' "$1" 2>/dev/null | grep -oE '\[ [^ ]+ \]' | awk '{print $2}' | sort -u; }
  # How many times one message ID is reported in a vvl.txt (the duplicate-message limit is off: vvl_common).
  vuid_count() { grep -cE -- "^Validation (Error|Warning): \[ $2 \]" "$1" 2>/dev/null || true; }
  vvl_runs=0; vvl_layer=0; vvl_app=0; vvl_exc=0
  # vsmoke <label> <scenario> <want> [ENV...] [-- args]: one scenario in the normal chain; on a validation error, the same run
  # under the oracle, and the errors are split per VUID: only in the normal chain -> the layer's (FAIL); in both as often ->
  # the application's (WARN, listed); in both but more often in the normal chain -> the application's and possibly the
  # layer's too (WARN, VVL_MIXED: the counts of a deterministic run would make it a FAIL, but threads and stalls make some
  # counts vary from run to run, so a person compares the messages' handles).
  vsmoke() {
    local label=$1 scen=$2 want=$3; shift 3
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    use_build /src/build-san-plain
    venv_normal "$label"
    smoke1 "$label" "$scen" "$want" "${venv[@]}" ${envs[@]+"${envs[@]}"} "$@"
    vvl_runs=$((vvl_runs + 1))
    local below ve n all judged ne
    all=$(vuids_of "$run_dir/vvl.txt")
    ve=$(grep -hoE 'val_errors=[0-9]+' "$run_dir/stdout.txt" | cut -d= -f2 | awk '{t += $1} END {print t + 0}')
    [ -n "$all" ] || [ "${ve:-0}" -eq 0 ] || { bad "$label: the tool counted $ve validation error(s) that are not in vvl.txt"; grep -hA3 '^VALIDATION ' "$run_dir/stdout.txt" | head -8; }
    # The documented exceptions (scripts/sanitize/vvl-exceptions.tsv), judged on this run's trace and layer log; only the
    # unexplained messages go on to the oracle. The trace's chain check runs on every run, messages or not: a use of a
    # swapchain image not ordered after its acquire fails even when the validation layer reported nothing.
    judged=$(python3 "$vvl_judge" --vvl "$run_dir/vvl.txt" --trace "$run_dir/sync-trace.txt" --layer-logs "$run_dir" --exceptions "$vvl_list" \
      --label "$label" --unexplained-ids "$run_dir/vvl-unexplained.txt" || true)
    if printf '%s\n' "$judged" | grep -q '^VVL_CHAIN_FAIL'; then
      printf '%s\n' "$judged" | grep '^VVL_CHAIN_FAIL' | head -4 | cut -c1-300
      bad "$label: the call trace shows a use of a swapchain image not ordered after its acquire (VVL_CHAIN_FAIL)"
    fi
    [ -n "$all" ] || return 0
    printf '%s\n' "$judged" | grep -E '^VVL_(MSG|CHECK)' | cut -c1-300
    ne=$(printf '%s\n' "$judged" | grep '^VVL_CHECK' | grep -oE 'excepted=[0-9]+' | cut -d= -f2)
    if [ "${ne:-0}" -gt 0 ]; then
      vvl_exc=$((vvl_exc + ne))
      echo "VVL_EXCEPTION run=$label $(printf '%s\n' "$judged" | grep '^VVL_MSG .*class=exception' | grep -oE 'id=[^ ]+ n=[0-9]+ class=exception:[A-Z0-9]+' | tr '\n' ' ')"
      sub_note="${sub_note:+$sub_note; }exc: ${label#vvl-} $(printf '%s\n' "$judged" | grep '^VVL_MSG .*class=exception' | grep -oE 'n=[0-9]+ class=exception:[A-Z0-9]+' | sed 's/ class=exception:/x/' | tr '\n' ' ')"
    fi
    below=$(cat "$run_dir/vvl-unexplained.txt" 2>/dev/null || true)
    [ -n "$below" ] || return 0
    local below_dir=$run_dir
    drop_implicit
    venv_oracle "$label-oracle"
    smoke1 "$label-oracle" "$scen" any "${venv[@]}" ${envs[@]+"${envs[@]}"} "$@"
    use_build /src/build-san-plain
    local above v nb na above_dir=$run_dir
    above=$(vuids_of "$run_dir/vvl.txt")
    for v in $below; do
      if printf '%s\n' "$above" | grep -qxF -- "$v"; then
        vvl_app=$((vvl_app + 1))
        nb=$(vuid_count "$below_dir/vvl.txt" "$v"); na=$(vuid_count "$above_dir/vvl.txt" "$v")
        if [ "${nb:-0}" -gt "${na:-0}" ]; then
          echo "VVL_MIXED run=$label vuid=$v normal=$nb oracle=$na (the application's; the extra $((nb - na)) may be the layer's)"
          warn "$label: $v reported $nb time(s) below WDB, $na above: compare the messages' objects"
          sub_note="${sub_note:+$sub_note; }mixed: $label $v $nb>$na"
        else
          echo "VVL_APP run=$label vuid=$v count=$nb (also reported with VVL above WDB: the application's)"
          warn "$label: $v is the application's"
          sub_note="${sub_note:+$sub_note; }app: $label $v"
        fi
      else
        vvl_layer=$((vvl_layer + 1))
        echo "VVL_LAYER run=$label vuid=$v"
        grep -A4 -F "[ $v ]" "$below_dir/vvl.txt" | head -6 | cut -c1-400
        bad "$label: $v is reported only below WDB: the layer's"
        sub_note="${sub_note:+$sub_note; }LAYER: $label $v"
      fi
    done
    return 0
  }

  v_build() {  # 3.1
    [ -f "$vvl_json" ] || { bad "vulkan-validationlayers is not installed in the image"; return 1; }
    build /src/build-san-plain "" || return 1
    use_build /src/build-san-plain
    make_explicit
    build_trace_layer || return 1
    sub_note="VVL $(dpkg-query -W -f='${Version}' vulkan-validationlayers 2>/dev/null || echo '?'), trace layer built"
  }
  # The loader's device layer chain of one run (VK_LOADER_DEBUG=layer), top (application side) first.
  chain_of() { cat "$@" 2>/dev/null | grep -A40 'vkCreateDevice layer callstack setup to' | grep -oE '(VK_LAYER_[A-Za-z0-9_]+|<Device>)' | awk '!s[$0]++' | tr '\n' ' '; }
  # The layer's dma-buf probe allocates exportable memory on A, which lavapipe refuses: a failed vkAllocateMemory that only
  # the layer makes. Best-practices validation reports every failed call (BestPractices-Error-Result).
  probe_seen() { grep -q 'vkAllocateMemory(): Returned error VK_ERROR_OUT_OF_DEVICE_MEMORY' "$run_dir/vvl.txt" 2>/dev/null; }
  v_chain() {  # 3.2: the normal chain, and the positive control
    use_build /src/build-san-plain
    venv_normal normal-chain
    smoke1 normal-chain compute pass "${menv[@]}" WDB_TEST_B_EXEC=full "${venv[@]}" VK_LOADER_DEBUG=layer \
      VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT:VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT
    local order; order=$(chain_of "$run_dir/stdout.txt" "$run_dir/stderr.txt")
    echo "device layer chain (application first): $order"
    case $order in *"VK_LAYER_WDB_afr"*"$trace_layer"*"$vvl"*) ;; *) bad "normal chain: expected WDB, then the trace layer, then VVL, got: $order" ;; esac
    grep -q 'probe name=dmabuf result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY' "$run_dir"/layer-*.log 2>/dev/null \
      || { bad "normal-chain: the layer's dma-buf probe did not fail its A allocation (the control needs it)"; return 0; }
    probe_seen || bad "normal-chain: VVL did not report the layer's own failed A allocation: it does not see the layer's calls"
    sub_note="chain: $order; the layer's probe allocation on A is seen by VVL"
  }
  v_oracle() {  # 3.3: the oracle arrangement really hides the layer's calls
    drop_implicit
    venv_oracle oracle-chain
    smoke1 oracle-chain compute pass "${menv[@]}" WDB_TEST_B_EXEC=full "${venv[@]}" VK_LOADER_DEBUG=layer \
      VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT:VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT
    use_build /src/build-san-plain
    local order; order=$(chain_of "$run_dir/stdout.txt" "$run_dir/stderr.txt")
    echo "device layer chain (application first): $order"
    case $order in *"$vvl"*"VK_LAYER_WDB_afr"*) ;; *) bad "oracle: expected VVL above WDB, got: $order" ;; esac
    grep -q 'probe name=dmabuf result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY' "$run_dir"/layer-*.log 2>/dev/null || bad "oracle-chain: the layer did not run its probe"
    if probe_seen; then bad "oracle-chain: VVL saw the layer's probe allocation: the oracle does not isolate the application"; fi
    sub_note="chain: $order; the layer's probe allocation is not seen"
  }
  v_mirror() {  # 3.4
    local s
    for s in $full_list; do vsmoke "vvl-mirror-$s" "$s" pass "${menv[@]}" WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1; done
    vsmoke vvl-mirror-present present pass "${menv[@]}" WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 -- --windowed --frames 30
  }
  v_afr_both() {  # 3.5
    local s
    for s in $afr_scenarios; do vsmoke "vvl-afr-both-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 -- "${wargs[@]}"; afr_check "vvl-afr-both-$s" verify; done
  }
  v_afr_owner() {  # 3.6
    local p s
    for p in ab b aab; do
      for s in $afr_scenarios; do vsmoke "vvl-afr-$p-$s" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=$p -- "${wargs[@]}"; afr_check "vvl-afr-$p-$s" on; done
    done
    vsmoke vvl-afr-ab-hud afr_draw pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_HUD=full WDB_TEST_AFR_MARK=1 -- "${wargs[@]}"
    afr_check vvl-afr-ab-hud on
    grep -q 'HUD_SWAPCHAIN ' "$run_dir"/layer-*.log 2>/dev/null || bad "vvl-afr-ab-hud: no HUD_SWAPCHAIN (the HUD did not engage)"
    vsmoke vvl-afr-ab-truedone afr_draw pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_TRUE_DONE=1 -- "${wargs[@]}"  # AFR.md 19.4
    afr_check vvl-afr-ab-truedone on
    grep -q 'AFR_TDONE_INIT .*state=on' "$run_dir"/layer-*.log 2>/dev/null || bad "vvl-afr-ab-truedone: no AFR_TDONE_INIT state=on"
  }
  v_recreate() {  # 3.7
    vsmoke vvl-afr-recreate present_static pass "${aenv[@]}" WDB_AFR_EXEC=owner -- --windowed --present-case recreate --frames 100
    afr_check vvl-afr-recreate on
    vsmoke vvl-afr-two-swapchains present_static pass "${aenv[@]}" WDB_AFR_EXEC=owner -- --windowed --present-case two_swapchains --frames 30
    afr_check vvl-afr-two-swapchains on
  }
  v_stall() {  # 3.8
    local s
    for s in compute after_degrade after_degrade_mt; do vsmoke "vvl-stall-degrade-$s" "$s" degrade "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_STALL=1 WDB_B_FAIL=degrade -- --frames 20; done
    # The afr handover stall (B's copy-out never finishes; AFR goes off on the failed handover), at depth 0 (Stage 2a: the
    # failed handover in the application's present, ruling 28's stale_present) and at depth 2 (the deferred present: the
    # record turns Stale), and afr_draw at depth 0 with the xfer variant off (A skipped the whole B frame, barriers too).
    # Wherever A skipped the frame's render work the frame must be shown stale (AFR_DROP ... shown=stale: put into
    # PRESENT_SRC_KHR by the layer). afr_clear's command buffer has no render work, so A runs it in every frame
    # (a_cbs_skipped=0): at depth 0 its failed frame is A's own complete frame and needs no transition (no AFR_DROP); at
    # depth 2 the deferred record still turns Stale and is shown stale.
    local d x label want_drop
    for d in 0 2; do
      for x in on off; do
        for s in afr_clear afr_draw; do
          [ "$x" = off ] && { [ "$d" = 0 ] && [ "$s" = afr_draw ] || continue; }
          label=vvl-afr-stall-d$d-x$x-$s
          vsmoke "$label" "$s" pass "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_DEPTH=$d WDB_AFR_XFER=$x WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 -- "${wargs[@]}"
          afr_check "$label" off_handover
          want_drop=1; [ "$d" = 0 ] && [ "$x" = on ] && [ "$s" = afr_clear ] && want_drop=0
          if [ "$want_drop" = 1 ]; then
            grep -q 'AFR_DROP .*shown=stale' "$run_dir"/layer-*.log 2>/dev/null || bad "$label: no AFR_DROP ... shown=stale (the frame A skipped was not shown stale)"
          fi
          if grep -q 'pImageIndices-01430' "$run_dir/vvl.txt" 2>/dev/null; then bad "$label: an image presented in the wrong layout (VUID-VkPresentInfoKHR-pImageIndices-01430)"; fi
        done
      done
    done
  }
  # 3.9: the end-to-end negative controls (docs/SANITIZE.md 4.2). WDB_TEST_AFR_BREAK (test only) makes the layer commit one
  # real ordering fault of its own; the checker must reject the message that names it (vvl_check.py --expect-fault: the ID is
  # unexplained, none of it excepted), never absorb it under the documented exceptions. Each run is a normal-chain run with
  # the trace and a deferred present, so the exceptions' conditions are really tried; no oracle (the fault is the layer's).
  break_want() {  # <fault>: the message ID(s) the fault must produce
    case $1 in
      copyin_no_wait) echo SYNC-HAZARD-WRITE-AFTER-PRESENT,VVL_CHAIN_FAIL ;;  # on one queue VVL 1.4.309 orders it by submission
      write_after_present) echo SYNC-HAZARD-WRITE-AFTER-PRESENT ;;
      present_no_acquire_wait) echo UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait ;;
    esac
  }
  v_break() {
    local k label judged note=""
    for k in copyin_no_wait write_after_present present_no_acquire_wait; do
      label=vvl-break-$k
      use_build /src/build-san-plain
      venv_normal "$label"
      smoke1 "$label" afr_draw any "${aenv[@]}" WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_DEPTH=2 WDB_TEST_AFR_BREAK=$k "${venv[@]}" -- --windowed --frames 30
      grep -q "AFR_TEST_BREAK kind=$k " "$run_dir"/layer-*.log 2>/dev/null || { bad "$label: no AFR_TEST_BREAK kind=$k (the fault was not made)"; continue; }
      if judged=$(python3 "$vvl_judge" --vvl "$run_dir/vvl.txt" --trace "$run_dir/sync-trace.txt" --layer-logs "$run_dir" --exceptions "$vvl_list" \
          --label "$label" --expect-fault "$(break_want "$k")"); then :; else bad "$label: the checker did not reject the deliberate fault by name"; fi
      printf '%s\n' "$judged" | grep -E '^VVL_(MSG|CHAIN_FAIL|CHECK|FAULT)' | head -12 | cut -c1-300
      note="$note $k:$(printf '%s\n' "$judged" | grep -oE 'verdict=[a-z]+' | cut -d= -f2)"
    done
    sub_note=$note
  }
  step3() {
    san=vvl
    run_sub 3.1 "build (no sanitizer), explicit WDB manifest" v_build
    [ -x /src/build-san-plain/tools/wdb_smoke/wdb_smoke ] || build /src/build-san-plain "" || return 1
    use_build /src/build-san-plain; make_explicit
    [ -f "$trace_dir/libVkLayer_wdb_sync_trace.so" ] || build_trace_layer || return 1
    run_sub 3.2 "normal chain (WDB above VVL) sees the layer's own A calls" v_chain
    run_sub 3.3 "oracle chain (VVL above WDB) sees the application only" v_oracle
    run_sub 3.4 "VVL: mirror full list + windowed present" v_mirror
    run_sub 3.5 "VVL: afr exec=both + verify" v_afr_both
    run_sub 3.6 "VVL: afr exec=owner ab / b / aab, + HUD" v_afr_owner
    run_sub 3.7 "VVL: swapchain recreation" v_recreate
    run_sub 3.8 "VVL: B stalls (mirror degrade, afr handover d0/d2)" v_stall
    run_sub 3.9 "VVL: negative controls, three deliberate faults rejected by name" v_break
    sub_note=""
  }

  mkdir -p "$logs"
  # A step that runs starts from empty logs (its reports and findings files too).
  for n in 1 2 3; do
    case ",$steps," in *",$n,"*) ;; *) continue ;; esac
    s=$(echo "x asan tsan vvl" | cut -d' ' -f$((n + 1)))
    rm -rf "${logs:?}/$s" "$logs/reports-$s.txt" "$logs/findings-$s.txt"
  done
  step_ok=1
  run_step 1 "ASan + UBSan (leak checking on)" step1
  run_step 2 "ThreadSanitizer" step2
  run_step 3 "Khronos validation layer (normal order: below WDB)" step3
  drop_implicit

  say "distinct layer findings (class=layer), by signature"
  for s in asan tsan; do
    [ -f "$logs/reports-$s.txt" ] || continue
    grep -h 'class=layer' "$logs/reports-$s.txt" | grep -oE 'sig=[^ ]+' | sort | uniq -c | sort -rn | sed "s/^/  $s /" || true
    echo "  $s: $(grep -c '^SAN_SUMMARY' "$logs/reports-$s.txt") runs; reports: layer=$(grep -c 'class=layer' "$logs/reports-$s.txt" || true) suppressed=$(grep -c 'class=suppressed' "$logs/reports-$s.txt" || true) other=$(grep -c 'class=other' "$logs/reports-$s.txt" || true)"
    grep -h 'class=other' "$logs/reports-$s.txt" | grep -oE 'sig=[^ ]+' | sort | uniq -c | sort -rn | head -8 | sed "s/^/    other: /" || true
  done
  [ "$vvl_runs" -gt 0 ] && echo "  vvl: $vvl_runs runs in the normal chain; documented exceptions: $vvl_exc message(s); validation errors: layer's=$vvl_layer application's=$vvl_app"
  say "summary"
  printf '%-6s %-5s %-62s %s\n' STEP RESULT CHECK DETAIL
  for local_row in "${rows[@]}"; do
    IFS='|' read -r r_id r_res r_title r_note <<<"$local_row"
    printf '%-6s %-5s %-62s %s\n' "$r_id" "$r_res" "$r_title" "$r_note"
  done
  echo "logs: $logs (reports-<asan|tsan>.txt, findings-<asan|tsan>.txt, <asan|tsan|vvl>/<run>/)"
  if [ "$failed" -eq 0 ]; then echo "test-sanitize-lavapipe: PASS"; exit 0; fi
  echo "test-sanitize-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: build the (cached) image, then run this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-sanitize-lavapipe: docker not found" >&2; exit 2; }

# The AFR bench's packages, plus the debug symbols of the libraries the reports run through (Mesa's drivers, the loader,
# libX11, libxcb), version-locked to what is installed; without them the reports still work, with module+offset frames.
dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
RUN . /etc/os-release && echo \"deb http://deb.debian.org/debian-debug \$VERSION_CODENAME-debug main\" >/etc/apt/sources.list.d/debug.list \\
    && apt-get update -qq \\
    && (apt-get install -y -qq --no-install-recommends \\
          mesa-vulkan-drivers-dbgsym=\$(dpkg-query -W -f='\${Version}' mesa-vulkan-drivers) \\
          libvulkan1-dbgsym=\$(dpkg-query -W -f='\${Version}' libvulkan1) \\
          libx11-6-dbgsym=\$(dpkg-query -W -f='\${Version}' libx11-6) \\
          libxcb1-dbgsym=\$(dpkg-query -W -f='\${Version}' libxcb1) \\
        || echo 'debug symbols unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-sanitize-lavapipe:$sum

host_timeout() {
  local secs=$1; shift
  if command -v timeout >/dev/null 2>&1; then timeout "$secs" "$@"; return; fi
  if command -v gtimeout >/dev/null 2>&1; then gtimeout "$secs" "$@"; return; fi
  "$@" & local pid=$!
  ( sleep "$secs"; kill -TERM "$pid" 2>/dev/null ) & local w=$!
  local rc=0; wait "$pid" || rc=$?
  kill "$w" 2>/dev/null || true; wait "$w" 2>/dev/null || true
  return "$rc"
}

rebuild=0
pass=()
for a in "$@"; do
  case $a in
    --rebuild-image) rebuild=1 ;;
    -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d'; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-sanitize-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 2400 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-sanitize-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-sanitize-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && { pkill -P "$watcher" 2>/dev/null; kill "$watcher" 2>/dev/null; } || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-sanitize-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-sanitize-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" -e "WDB_SAN_JOBS=$jobs" -e "LP_NUM_THREADS=$lp_threads" -e "WDB_AFR_FRAMES=$afr_frames" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-sanitize-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
