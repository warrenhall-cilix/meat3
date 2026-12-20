#!/usr/bin/env bash
# Mirror-mode test bench on lavapipe: builds the layer + tools in an arm64 Debian trixie container (newer lavapipe and
# the Khronos validation layer) and runs wdb_smoke through the steps below. Run on the dev host:
#   scripts/test-mirror-lavapipe.sh [--no-mirror] [--steps 1,2,3,4,5] [--only 5.5,5.14] [--rebuild-image] [--no-vvl-required] [--twin]
#
#   Step 1  unit tests (ctest) + codegen/gen.py --check + the two-device ICD (tests/twin_icd) lists two "[twin N]" devices with
#           different deviceUUIDs (vulkaninfo --summary)
#   Step 2  wdb_smoke all, WITHOUT the layer (+ the harness self-test, + a windowed bda/present run)
#   Step 3  wdb_smoke all with the WDB layer, WDB_MODE=recon (recon log must exist, no BUDGET lines); then recon with
#           WDB_BUDGET_PCT=50 (BUDGET lines; every heap shown at 50% of what the driver reports)
#   Step 4  wdb_smoke all under the Khronos validation layer (VK_INSTANCE_LAYERS), once alone and once stacked with
#           the WDB layer; records the layer order the loader chose; any validation error fails the step
#   Step 5  mirror mode on one lavapipe device (WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1; skip with --no-mirror):
#           5.1/5.2 wdb_smoke all (+ windowed bda/present) with WDB_TEST_B_EXEC=full / record_only, WDB_MIRROR_STRICT=1 (windowed:
#           the swapchain commands dropped on B are all presentation drops: drop_present_image>0, drops_unexpected=0, present_pairs);
#           5.3 the same under the validation layer (0 errors); 5.4 vkcube --c 300; 5.5 WDB_TEST_B_STALL=1 with
#           WDB_B_FAIL=degrade must degrade (MIRROR_B_DEGRADED) and finish within 10 s; 5.6 a bogus WDB_GPU_B must fall
#           back to pass-through (MIRROR_FALLBACK action=pass_through, no MIRROR_TOPOLOGY); 5.7 WDB_VERIFY=1 (non-fatal:
#           reported as WARN); 5.8 record_only with WDB_TEST_MEM=shadow keeps the shadow path (ceiling shadow for wdb_smoke,
#           and the mem_shadow integration test passes with its verify comparison, coherent and non-coherent, with no mismatch:
#           the GPU-written pages are skipped, verify_skipped_gpu_pages; `shadow` also caps a forced hostptr ceiling (no_shared=1,
#           every allocation shadowed), and no_probe reports the host-pointer / dma-buf probes as skipped so `hostptr` forces
#           nothing); 5.9 record_only with shadow_cached maps A directly (ceiling
#           direct_a, direct_allocs > 0, shadow_allocs = 0; the GPU-write detector reports MIRROR_UPLOAD_GPU_WRITE, never MIRROR_ASSERT); 5.10 with no coherent type (WDB_TEST_MEM=noncoherent,shadow_cached)
#           hostmem skips with a reason. 5.21 (docs/REALAPPS.md D1) wdb_smoke api10_instance under mirror and afr: an apiVersion 1.0
#           instance without extensions gets the internal VK_KHR_get_physical_device_properties2 (MIRROR_INSTANCE_EXT) and runs.
#           Under afr with the validation layer, no UNASSIGNED-API-Version-Violation (docs/REALAPPS.md D2: the core
#           vkGetPhysicalDeviceProperties2 on that 1.0 instance). 5.22 (ruling 61) wdb_smoke sparse in a window: with
#           b_exec=full, WDB_MIRROR_STRICT=1 and WDB_VERIFY=1 it passes, MIRROR_SPARSE shown=1, and the final MIRROR_STATS has
#           sparse_binds_b = sparse_binds_a > 0, sparse_unbinds_b > 0 and no refusal or failure; record_only: sparse_binds_b=0 and
#           sparse_skipped_record_only = sparse_binds_a; WDB_SPARSE=hide: the scenario skips (no sparse features), reason=knob_hide;
#           and under the validation layer with no error.
#           5.20 the WDB_LIVE switch: the WDB_CONFIG file rewritten to WDB_LIVE=off mid-run degrades B
#           (MIRROR_B_DEGRADED reason=live_off), every frame presented, live=off. 5.1 asserts MIRROR_MEM_INIT host_rung_ceiling=shadow, 5.2 direct_a.
#           5.11/5.12 twin-diff write-back (WP11a) with b_exec=full and WDB_TEST_MEM=shadow_cached,noncoherent under WDB_DIRTY=fullcopy /
#           diff: every scenario passes (hostmem skips: no coherent type, as in 5.10), diff_bytes > 0, shadow_gpu_writes > 0 with no
#           MIRROR_ASSERT other than shadow_gpu_write on reclassified (shadow_cached) memory (since ruling 60 such memory gets
#           MIRROR_SHADOW_GPU_READBACK reclassified=1 instead, counted the same), storage binds seen both read-only and
#           written (reflected NonWritable / UAV), storage_late (a descriptor classified read-only before the pipeline that
#           writes it: the bind re-evaluates it; also in 5.8 under record_only), and the mem_shadow
#           gpu_half, dirty_init, gpu_first and never_mapped cases (A keeps the GPU's half page; no initial garbage survives a CPU write of zeros;
#           A keeps what the GPU wrote before the first map; never_mapped: freed shadows leave the tracker; 5.12 also
#           under auto, i.e. uffd where available); 5.13 WDB_TEST_MEM=refuse,shadow_cached:
#           refused_allocs > 0, shadow_allocs = 0, every scenario passes. 5.14 the 5.5 stall in a loop (WDB_DEGRADE_LOOPS runs,
#           default 40; compute, after_degrade (WDB_DEGRADE_FRAMES frames, default 20, of descriptor updates by write and
#           template, push templates, query / event / command-buffer / command-pool / descriptor resets, frees and trims,
#           timeline signal / wait / counter value, debug names, objects created after the degrade, then the destroys) and
#           after_degrade_mt (two threads recording, submitting and destroying across the degrade): no run may crash (B's in-flight
#           work must never see an object the application destroyed after the degrade), every layer log's last MIRROR_STATS
#           shows b_calls_after_degrade=0 and the skipped actions show up as drop_b_out_of_use (invariant 22), each run (three
#           stalled processes) within 30 s; 5.15 the same stall under WDB_B_FAIL=lost (a quarter as many runs, compute only): MIRROR_B_LOST, the scenario
#           fails on VK_ERROR_DEVICE_LOST, no crash, b_calls_after_degrade=0.
#           5.19 device B abandoned at teardown on purpose (WDB_TEST_B_ABANDON; WDB_ABANDON_LOOPS runs, default 12, cycling
#           hold: B hangs at vkDestroyDevice / stall+hold: the 5.14 stall never released / stall+1: released, abandoned at once):
#           no crash, every scenario passes, MIRROR_B_ABANDONED (reason teardown_idle_timeout under hold, test under 1) in every
#           process that brought B up under hold, MIRROR_B_INSTANCE_KEPT with it, pin_failed=0, b_calls_after_degrade=0.
#           scripts/test-degrade-lavapipe.sh runs 5.5, 5.14 and 5.15 alone on a CPU-limited container (--cpus=2).
#           Mirror engagement is asserted from the layer logs, per process: a MIRROR_TOPOLOGY line,
#           the final MIRROR_STATS with the requested b_exec, b_state=healthy, b_submits>0 whenever a_submits>0 (and, for
#           b_exec=full, some B submits carrying command buffers), and no MIRROR_LEAK.
#   Step 6  (--twin, which runs steps 1 and 6 unless --steps says otherwise; also WDB_BENCH_TWIN=1) the mirror core on the two-device
#           software ICD (VK_ICD_FILENAMES=<build>/twin_icd/wdb_twin_icd.json): B is a second physical device, chosen by the
#           two-card rule, no WDB_TEST_SAME_DEVICE and no WDB_TEST_B_EXEC=full. Every layer log that brought B up must show
#           MIRROR_ICD selected=0:1 b_bdf=0000:02:00.0 match=ok, MIRROR_TOPOLOGY topology=TwoCard same_physical=0 and MIRROR_BUDGET
#           same_device=0. 6.1 wdb_smoke all (+ windowed, presentation drops as 5.1), b_exec by the topology (full); 6.2 record_only; 6.3 under the
#           validation layer; T.1 B in a second copy of the lavapipe library; T.2 WDBTWIN_SWAP=1 with the loader's and Mesa's
#           device sorting off (the application's A is twin 1: selected=0:1 b_bdf=0000:01:00.0); T.3 WDBTWIN_COUNT=1 (no second
#           device: pass-through, every scenario passes on A); T.4 WDB_GPU_B=0000:02:00.0 (b_how=bdf); T.5 WDB_TEST_ISOLATE=got
#           (result=noop reason=two_card); T.6 WDBTWIN_LOSE_AFTER=20 (B returns VK_ERROR_DEVICE_LOST from its 20th submit) and
#           T.7 WDBTWIN_HANG_AFTER=20 WDB_WAIT_LIMIT_MS=2000 (B's submits never run), both under WDB_B_FAIL=degrade: every scenario
#           passes, MIRROR_B_DEGRADED, no MIRROR_B_LOST, b_calls_after_degrade=0 (T.7: B may be abandoned at teardown). T.8 5.19
#           on the two-device ICD. H.1-H.7 (chaos exec, docs/CHAOS_EXEC.md 5.1.2: the spec's T.8, T.9, T.9b, T.10, T.12-T.14) twin 1 as a
#           different card (WDBTWIN_HETERO=1, WDB_TEST_CHAOS=1): H.1 wdb_smoke all (--no-bda) with B executing, the maps and the
#           application's intersection (vulkaninfo under the layer); H.1b bufferDeviceAddress -> record_only chaos_bda_unreplayed;
#           H.2 no image type on B (chaos_reqs_unmapped); H.3 B's pool full (chaos_b_error); H.4 a 1 MiB B budget (chaos_b_budget);
#           H.5 B lost; H.6 B hung; H.7 WDB_TEST_B_ABANDON=now / hold: every scenario passes, B degrades only with the expected reason.
#           H.8 (spec T.11, stage 2) WDB_VERIFY=1 WDB_TEST_MEM=hostptr,shadow_cached hostmem,upload_readback: the hostptr probe runs on the pair, the
#           ceiling is hostptr, shared allocations are made (B imports with its own type), no fall-back; VERIFY_MISMATCH lines are counted,
#           not asserted (the same run without hetero has them: lavapipe's reclassified HOST_CACHED type on the hostptr rung).
#           T.9-T.12 BDA address replay (memory.cpp alloc_paired) with the twin's separate address spaces (WDBTWIN_ADDR=1: each
#           twin hands out device addresses of its own and honours capture / replay; tests/twin_icd/twin_icd.c). wdb_smoke bda runs
#           with WDB_SMOKE_BDA_PUSH_ONLY=1 (the twin translates addresses in push constants only). T.9 WDB_VERIFY=1:
#           MIRROR_DEVICE_CREATE bda_replay=1, MIRROR_TOPOLOGY replay=yes/VK_SUCCESS, final MIRROR_STATS b_exec=full bda_replay_paired>0
#           bda_replay_refused=0 verify_mismatch=0 (the bda buffers are device-local and the results readback memory,
#           which WDB_VERIFY does not compare: B's results themselves are checked by 11.3 of test-afr-lavapipe.sh, where the
#           application verifies the frames B rendered), twin 1 placed>0 refused=0 resolved>0 unresolved=0 (B executed with
#           A's addresses, each one B's own). T.10 WDBTWIN_REPLAY_REFUSE_NTH=3 (replay #1 is the topology probe, #2 the scenario's
#           first allocation, #3 refused): the scenario passes, one MIRROR_ASSERT BDA replay refused, final b_exec=record_only
#           bda_replay_paired>=1 bda_replay_refused=1, b_state=healthy, twin 1 refused=1. T.11 WDBTWIN_REPLAY_REFUSE_TYPES=1 (memory
#           type 0, lavapipe's only type, refuses every replay from the start): the scenario passes, probe replay=no, b_exec=record_only
#           from the first device-address allocation, bda_replay_paired=0, bda_replay_refused>0, twin 1 placed=0. T.12 wdb_smoke bda_capture (WDB_SMOKE_CAPTURE_REPLAY=1, the
#           application replays itself): passes, b_exec=full, B placed the application's own address (twin 1 placed>=3, refused=0).
#           T.15 (ruling 61) wdb_smoke sparse on the pair with WDB_MIRROR_STRICT=1 and WDB_VERIFY=1: MIRROR_SPARSE shown=1 reason=agree
#           same_physical=0 (A and B compared at instance creation), sparse_binds_b = sparse_binds_a. T.16 WDBTWIN_SPARSE_DIFF=1 (twin 1
#           reports residencyAlignedMipSize the other way round): MIRROR_SPARSE shown=0 reason=mismatch
#           detail=property:residencyAlignedMipSize, the scenario skips (the application sees no sparse feature).
#           I.0-I.6 (the two-card day's machine, WDBTWIN_IDENTICAL=1: one device name, one ID, both discrete, distinct PCI address and
#           deviceUUID; the ordinary path, no chaos): I.0 vulkaninfo shows that; I.1 no WDB_GPU_A / WDB_GPU_B: A = 0000:01:00.0
#           (how=first_discrete, with the WARN), B = the other (b_how=rule); I.2 the same with the order reversed; I.3 WDB_GPU_A = the
#           higher address: B = the lower; I.4 / I.5 WDBTWIN_APP_HIDE (the application's instance lacks one card, as device-select or
#           DRI_PRIME would leave it): A = the card it sees (only_discrete), B = the hidden one; I.6 WDB_GPU_B = A: pass-through with
#           "names device A itself". Every run checks MIRROR_GPU_SELECT, MIRROR_ICD b_bdf, distinct deviceUUIDs and TwoCard.
#           Logs then land in <build>/lavapipe-logs-twin/.
#
# Assertions are grep-based on the "SMOKE scenario=<n> result=..." lines and the layer's MIRROR_* records. Docker rules: always --rm, a hard timeout on
# every in-container command, a named container that is killed on timeout/interrupt, never left behind.
# Env: WDB_LAVAPIPE_PLATFORM (linux/arm64), WDB_LAVAPIPE_BASE (debian:trixie), WDB_LAVAPIPE_BUILD (build-lavapipe),
#      WDB_LAVAPIPE_TIMEOUT (total seconds, 3600), WDB_SMOKE_STEP_TIMEOUT (seconds per wdb_smoke run, 900),
#      WDB_LAVAPIPE_DOCKER_ARGS (extra `docker run` arguments, e.g. --cpus=2), WDB_DEGRADE_LOOPS (5.14 runs, 40), WDB_DEGRADE_FRAMES (after_degrade frames, 20),
#      WDB_ABANDON_LOOPS (5.19 / T.8 runs, 12).
#      --only <ids>: run only these sub-checks of the selected steps (the other sub-checks are not listed).
# Logs land in <build>/lavapipe-logs/ on the host.
# Ruling 62 (2026-11-20): WDB_TEST_ISOLATE=got is never run on a real machine without --with-isolation. The cases of this bench that set
# it run only in a Docker container on lavapipe (a software renderer, no GPU device passed in): there the mode finds no
# amdgpu_device_initialize slot and falls back, or is a no-op on the twin ICD's two devices; no GPU is touched.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_LAVAPIPE_BUILD:-build-lavapipe}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-900}

# Scenarios that must pass on lavapipe (anything else may skip with a reason, but never fail).
must_pass="compute render_dynamic render_renderpass timeline binary_chain fences queries descriptors secondary mt_record mt_submit churn hostmem upload_readback"
all_count=16

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps="1,2,3,4,5"; vvl_required=1; only=""; twin=${WDB_BENCH_TWIN:-0}; steps_given=0
  while [ $# -gt 0 ]; do
    case $1 in
      --mirror) ;;  # default since mirror mode exists; kept so old invocations still work
      --no-mirror) steps=$(printf '%s' ",$steps," | sed 's/,5,/,/; s/^,//; s/,$//') ;;
      --steps) shift; steps=$1; steps_given=1 ;;
      --only) shift; only=$1 ;;
      --no-vvl-required) vvl_required=0 ;;
      --twin) twin=1 ;;
    esac
    shift
  done
  [ "$twin" = 1 ] || twin=0
  [ "$twin" -eq 1 ] && [ "$steps_given" -eq 0 ] && steps="1,6"
  cd /src
  B=/src/$build_dir
  logs=$B/lavapipe-logs
  [ "$twin" -eq 1 ] && logs=$B/lavapipe-logs-twin
  twin_json=$B/twin_icd/wdb_twin_icd.json
  smoke=$B/tools/wdb_smoke/wdb_smoke
  export HOME=/root
  failed=0
  declare -A step_result
  summary_files=()
  rows=()  # summary table rows: "<id>|<result>|<title>|<detail>"
  sub_ok=1

  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; step_ok=0; sub_ok=0; }
  # Hard timeout on every in-container command (TERM, then KILL 10 s later).
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  # Clean environment for every run so a stray variable cannot change what is tested.
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1)
  [ "$twin" -eq 1 ] && cenv+=("VK_ICD_FILENAMES=$twin_json")
  have_xvfb() { command -v xvfb-run >/dev/null 2>&1; }

  # twin_check <label> <layer log>: under --twin, a log that brought B up shows the two-card selection and topology.
  twin_sel="0:1"; twin_bdf="0000:02:00.0"
  twin_check() {
    [ "$twin" -eq 1 ] || return 0
    local label=$1 f=$2 icd
    icd=$(grep 'MIRROR_ICD path=' "$f" | head -1 || true)
    [ -n "$icd" ] || return 0
    case "$icd" in *"selected=$twin_sel b_bdf=$twin_bdf match=ok"*) ;; *) bad "$label: ${f##*/}: $(printf '%s' "$icd" | grep -oE 'MIRROR_ICD .*' | cut -c1-200), expected selected=$twin_sel b_bdf=$twin_bdf match=ok" ;; esac
    grep -q 'MIRROR_TOPOLOGY topology=TwoCard same_physical=0 ' "$f" || bad "$label: ${f##*/}: no MIRROR_TOPOLOGY topology=TwoCard same_physical=0"
    grep -qE 'MIRROR_BUDGET .* same_device=0( |$)' "$f" || bad "$label: ${f##*/}: no MIRROR_BUDGET same_device=0"
  }
  xvfb() { xvfb-run -a -s "-screen 0 1280x720x24" "$@"; }

  # assert_smoke <label> <stdout-file> <exit-code> [required scenarios...]
  assert_smoke() {
    local label=$1 out=$2 rc=$3; shift 3
    local want=("$@") s
    [ ${#want[@]} -gt 0 ] || want=($must_pass)
    [ "$rc" -eq 0 ] || bad "$label: wdb_smoke exited $rc"
    grep -q '^SMOKE_RESULT ' "$out" || bad "$label: no SMOKE_RESULT line"
    grep -E '^SMOKE_RESULT ' "$out" | grep -q ' fail=0 ' || bad "$label: $(grep -E '^SMOKE_RESULT ' "$out" | tail -1)"
    if grep -E '^SMOKE scenario=[a-z_]+ result=fail' "$out"; then bad "$label: scenario failure(s) above"; fi
    for s in "${want[@]}"; do
      grep -qE "^SMOKE scenario=$s result=pass " "$out" || bad "$label: scenario '$s' did not pass"
    done
    if [ ${#want[@]} -ge 10 ]; then
      local n; n=$(grep -cE '^SMOKE scenario=' "$out" || true)
      [ "$n" -eq "$all_count" ] || bad "$label: expected $all_count SMOKE lines, found $n"
    fi
    grep -E '^SMOKE scenario=[a-z_]+ result=skip' "$out" | sed 's/^/  skip: /' || true
  }

  # smoke_run <label> <required|all> [ENV=VAL...] -- [wdb_smoke args...]
  smoke_run() {
    local label=$1 mode=$2; shift 2
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local dir=$logs/$label; mkdir -p "$dir"
    local rc=0
    say "$label: wdb_smoke $*"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${envs[@]}" "$smoke" --out "$dir" --timeout 240 "$@" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|  device|VALIDATION|  (ERROR|WARN))' "$dir/stdout.txt" | cut -c1-400 || true
    summary_files+=("$dir/stdout.txt")
    if [ "$mode" = all ]; then assert_smoke "$label" "$dir/stdout.txt" "$rc"; else assert_smoke "$label" "$dir/stdout.txt" "$rc" $mode; fi
  }

  # windowed_run <label> [ENV=VAL...]: bda + present in a window (xvfb) or on the headless surface fallback.
  windowed_run() {
    local label=$1; shift
    local dir=$logs/$label; mkdir -p "$dir"
    local rc=0 runner=()
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    say "$label: wdb_smoke --windowed --scenario bda,present (${runner[*]:-no xvfb: headless surface})"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "$@" "${runner[@]}" "$smoke" --out "$dir" --timeout 240 --windowed --scenario bda,present --frames 30 \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|  device|VALIDATION|  (ERROR|WARN)|swapchain|bda:|present:)' "$dir/stdout.txt" | cut -c1-400 || true
    summary_files+=("$dir/stdout.txt")
    assert_smoke "$label" "$dir/stdout.txt" "$rc" bda present
  }

  # Fails the step when the validation layer was requested but wdb_smoke did not see it loaded.
  assert_vvl_loaded() {
    local dir=$logs/$1
    grep -q '^DIAG vvl_loaded=1' "$dir/stdout.txt" || bad "$1: the Khronos validation layer is not loaded (DIAG vvl_loaded=1 missing)"
    if grep -E 'val_errors=[1-9]' "$dir/stdout.txt"; then bad "$1: validation errors reported"; fi
  }

  run_step() {
    local n=$1 title=$2 fn=$3
    case ",$steps," in *",$n,"*) ;; *) return 0 ;; esac
    say "STEP $n: $title"
    step_ok=1
    local row=${#rows[@]}
    rows+=("")  # the step's own row goes above its sub-checks
    "$fn" || step_ok=0
    if [ "$step_ok" -eq 1 ]; then step_result[$n]="PASS $title"; else step_result[$n]="FAIL $title"; failed=1; fi
    rows[$row]="$n|${step_result[$n]%% *}|$title|"
  }

  # run_sub <id> <title> <fn> [args...]: one row of the summary table inside a step. The function may set sub_note
  # (shown as the detail) and sub_warn=1 (a non-fatal check: WARN instead of FAIL, the step is not failed).
  run_sub() {
    local id=$1 title=$2; shift 2
    if [ -n "$only" ]; then case ",$only," in *",$id,"*) ;; *) return 0 ;; esac; fi
    say "$id: $title"
    sub_ok=1; sub_note=""; sub_warn=0
    local saved_failed=$failed saved_step=$step_ok
    "$@" || sub_ok=0
    local res=PASS
    if [ "$sub_ok" -ne 1 ]; then
      if [ "$sub_warn" -eq 1 ]; then res=WARN; failed=$saved_failed; step_ok=$saved_step; else res=FAIL; failed=1; step_ok=0; fi
    fi
    rows+=("  $id|$res|$title|$sub_note")
  }

  # field <record line> <key>: the value of key=<value> in a log record ("" when absent).
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  # assert_mem_init <label> <ceiling>: every mirror device of the run logged MIRROR_MEM_INIT host_rung_ceiling=<ceiling>.
  assert_mem_init() {
    local label=$1 ceiling=$2 f l n=0
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      while IFS= read -r l; do
        n=$((n + 1))
        [ "$(field "$l" host_rung_ceiling)" = "$ceiling" ] || bad "$label: ${f##*/}: host_rung_ceiling=$(field "$l" host_rung_ceiling) (basis $(field "$l" host_rung_basis)), expected $ceiling"
      done < <(grep 'MIRROR_MEM_INIT ' "$f")
    done
    [ "$n" -ge 1 ] || bad "$label: no MIRROR_MEM_INIT line"
  }

  # mem_total <label> <key>: the sum of <key> over the final MIRROR_MEM line (why=destroy) of every log of the run.
  mem_total() {
    local f l t=0 v
    for f in "$logs/$1"/layer-*.log; do
      [ -f "$f" ] || continue
      l=$(grep 'MIRROR_MEM why=destroy ' "$f" | tail -1 || true)
      v=$(field "$l" "$2"); t=$((t + ${v:-0}))
    done
    echo "$t"
  }

  # assert_mirror <label> <b_exec>: mirror really engaged in every process that wrote a layer log to $logs/<label>.
  assert_mirror() {
    local label=$1 want=$2 dir=$logs/$1 f last a b so nlog=0 active=0 cmd=0 sa=0 sb=0
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      nlog=$((nlog + 1))
      grep -q 'MIRROR_TOPOLOGY ' "$f" || bad "$label: no MIRROR_TOPOLOGY in ${f##*/}"
      twin_check "$label" "$f"
      if grep -q 'MIRROR_LEAK ' "$f"; then grep -h 'MIRROR_LEAK ' "$f" | cut -c1-200; bad "$label: MIRROR_LEAK in ${f##*/}"; fi
      # Stage 2b pacer (P7 step 7.5, F14): no AFR_PACE line outside afr exec=owner (the config dump names the knob: not a line).
      if grep -qE ' (INFO|DEBUG|WARN) AFR_PACE' "$f"; then bad "$label: AFR_PACE line(s) in ${f##*/} (mirror / exec=both / record-only must have no pacer)"; fi
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -n "$last" ] || { bad "$label: no MIRROR_STATS in ${f##*/}"; continue; }
      [ "$(field "$last" b_exec)" = "$want" ] || bad "$label: ${f##*/}: final MIRROR_STATS b_exec=$(field "$last" b_exec), expected $want"
      [ "$(field "$last" b_state)" = healthy ] || bad "$label: ${f##*/}: final MIRROR_STATS b_state=$(field "$last" b_state)"
      a=$(field "$last" a_submits); b=$(field "$last" b_submits); so=$(field "$last" b_submits_sync_only)
      a=${a:-0}; b=${b:-0}; so=${so:-0}
      sa=$((sa + a)); sb=$((sb + b))
      if [ "$a" -gt 0 ]; then
        active=$((active + 1))
        [ "$b" -gt 0 ] || bad "$label: ${f##*/}: a_submits=$a but b_submits=0 (B received nothing)"
      fi
      cmd=$((cmd + b - so))
    done
    [ "$nlog" -ge 1 ] || bad "$label: no layer logs (layer-*.log) in $dir"
    [ "$active" -ge 1 ] || bad "$label: no process submitted anything (a_submits=0 everywhere)"
    if [ "$want" = full ]; then [ "$cmd" -gt 0 ] || bad "$label: b_exec=full but no B submit carried command buffers"; fi
    sub_note="logs=$nlog a_submits=$sa b_submits=$sb b_cmd_submits=$cmd"
    echo "mirror $label: $sub_note"
  }

  # assert_present_drops <label>: a windowed mirror run (bda + present, B without a swapchain) drops the commands on the swapchain
  # images on B by design: every such log counts them as presentation drops (drop_present_image > 0), drops_unexpected=0, and its
  # MIRROR_DROPS line lists them in present_pairs.
  assert_present_drops() {
    local label=$1 f last n=0
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$last" drops_total)" -gt 0 ] 2>/dev/null || continue
      n=$((n + 1))
      [ "$(field "$last" drops_unexpected)" = 0 ] || bad "$label: ${f##*/}: drops_unexpected=$(field "$last" drops_unexpected) (drops_total=$(field "$last" drops_total)): $(grep 'MIRROR_DROPS ' "$f" | tail -1 | cut -c1-300)"
      [ "$(field "$last" drop_present_image)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: drop_present_image=$(field "$last" drop_present_image), expected > 0"
      grep 'MIRROR_DROPS ' "$f" | tail -1 | grep -qE ' present_pairs=[A-Za-z0-9]+:' || bad "$label: ${f##*/}: MIRROR_DROPS without present_pairs"
    done
    [ "$n" -ge 1 ] || bad "$label: no log with drops (the swapchain commands should be dropped on B)"
    sub_note="$sub_note present_drop_logs=$n"
  }

  build_all() {
    say "configure + build ($build_dir)"
    to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; return 1; }
    to 3000 cmake --build "$B" >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; tail -5 /tmp/build.log; bad "build failed"; return 1; }
    [ -x "$smoke" ] || { bad "$smoke was not built"; return 1; }
    echo "built $(basename "$smoke") and the layer"
  }

  install_manifest() {
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
  }

  # ---- steps -------------------------------------------------------------------------------------------------
  step1() {
    to 600 ctest --test-dir "$B" --output-on-failure || bad "ctest failed"
    to 300 python3 codegen/gen.py --check || bad "codegen/gen.py --check: src/generated is stale"
    # The two-device ICD (tests only): two "[twin N]" devices with different deviceUUIDs.
    local out=$logs/twin-vulkaninfo.txt names uuids
    to 120 env -i "PATH=$PATH" "HOME=$HOME" "VK_ICD_FILENAMES=$twin_json" vulkaninfo --summary >"$out" 2>&1 || bad "vulkaninfo on the twin ICD failed"
    names=$(grep -cE 'deviceName += .*\[twin [01]\]' "$out" || true)
    uuids=$(grep -E 'deviceUUID += ' "$out" | sort -u | wc -l)
    echo "twin ICD: devices=$names distinct_uuids=$uuids"
    [ "$names" -eq 2 ] || bad "twin ICD: $names '[twin N]' devices in vulkaninfo, expected 2"
    [ "$uuids" -eq 2 ] || bad "twin ICD: $uuids distinct deviceUUIDs, expected 2"
  }

  step2() {
    local dir=$logs/layer-absent; mkdir -p "$dir"
    # The manifest is installed but WDB_ENABLE is unset: the layer must not load.
    to 120 "${cenv[@]}" VK_LOADER_DEBUG=layer "$smoke" --out "$dir" --scenario compute >"$dir/stdout.txt" 2>"$dir/stderr.txt" || bad "layer-absent probe failed"
    if grep -q 'Insert instance layer "VK_LAYER_WDB_afr"' "$dir/stderr.txt"; then bad "WDB layer loaded without WDB_ENABLE"; fi
    smoke_run plain all --
    windowed_run plain-windowed
    # Harness self-test: an injected mismatch, crash and hang must be reported as failures, and isolated.
    local mode out
    for mode in fail crash hang; do
      out=$logs/selftest-$mode.txt
      local rc=0
      to 120 "${cenv[@]}" WDB_SMOKE_INJECT=compute:$mode "$smoke" --out "$logs" --scenario compute,fences --timeout 5 >"$out" 2>&1 || rc=$?
      grep -q '^SMOKE scenario=compute result=fail ' "$out" || bad "self-test '$mode': compute was not reported as failed"
      grep -q '^SMOKE scenario=fences result=pass ' "$out" || bad "self-test '$mode': fences was not isolated from the failure"
      [ "$rc" -eq 1 ] || bad "self-test '$mode': exit status $rc, expected 1"
    done
    grep -q '  mismatch: injected\[0\]' "$logs/selftest-fail.txt" || bad "self-test: no expected-vs-actual lines printed"
    grep -q 'crashed: SIGSEGV' "$logs/selftest-crash.txt" || bad "self-test: crash not diagnosed"
    grep -q 'FAIL watchdog' "$logs/selftest-hang.txt" || bad "self-test: hang not caught by the watchdog"
    echo "harness self-test (fail/crash/hang injection): reported as expected"
  }

  step3() {
    local dir=$logs/recon-loaded; mkdir -p "$dir"
    to 120 "${cenv[@]}" WDB_ENABLE=1 WDB_MODE=recon WDB_LOG_DIR="$dir" VK_LOADER_DEBUG=layer "$smoke" --out "$dir" --scenario compute \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || bad "recon probe failed"
    grep -q 'Insert instance layer "VK_LAYER_WDB_afr"' "$dir/stderr.txt" || bad "WDB layer not loaded with WDB_ENABLE=1"
    smoke_run recon all WDB_ENABLE=1 WDB_MODE=recon --
    windowed_run recon-windowed WDB_ENABLE=1 WDB_MODE=recon
    local n; n=$(ls "$logs"/recon/layer-wdb_smoke-*.log 2>/dev/null | wc -l)
    [ "$n" -ge 1 ] || bad "no recon log (layer-wdb_smoke-*.log) written"
    grep -qE ' (INSTANCE|DEVICE_CREATED) ' "$logs"/recon/layer-wdb_smoke-*.log 2>/dev/null || bad "recon logs have no INSTANCE/DEVICE_CREATED records"
    if grep -q ' BUDGET ' "$logs"/recon/layer-*.log 2>/dev/null; then bad "recon without WDB_BUDGET_PCT logged BUDGET lines"; fi
    echo "recon logs: $n files in $logs/recon"
    recon_budget
  }

  # Recon with WDB_BUDGET_PCT=50 (owner note 5): heap sizes and budgets shown at 50% (memory.h scale_bytes), BUDGET lines.
  recon_budget() {
    smoke_run recon-budget all WDB_ENABLE=1 WDB_MODE=recon WDB_BUDGET_PCT=50 --
    local d=$logs/recon-budget line f k real shown nb=0 nchk=0
    grep -q ' BUDGET src=config pct=50 ' "$d"/layer-*.log 2>/dev/null || bad "recon-budget: no 'BUDGET src=config pct=50' line"
    while IFS= read -r line; do
      nb=$((nb + 1))
      for f in size budget; do
        for k in $(printf '%s\n' "$line" | grep -oE "h[0-9]+_real_$f=" | sed "s/_real_$f=//"); do
          real=$(field "$line" "${k}_real_$f"); shown=$(field "$line" "${k}_$f")
          # shellcheck disable=SC2017  # the layer's own arithmetic (scale_bytes), which cannot overflow
          [ "$shown" -eq $((real / 100 * 50 + real % 100 * 50 / 100)) ] || bad "recon-budget: ${k}_$f=$shown is not 50% of ${k}_real_$f=$real"
          nchk=$((nchk + 1))
        done
      done
    done < <(grep -h ' BUDGET src=\(props\|budget\) ' "$d"/layer-*.log 2>/dev/null)
    [ "$nb" -gt 0 ] || bad "recon-budget: no BUDGET src=props|budget lines"
    [ "$nchk" -gt 0 ] || bad "recon-budget: no heap fields checked"
    echo "recon-budget: $nb BUDGET lines, $nchk heap values at 50%"
  }

  step4() {
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      if [ "$vvl_required" -eq 1 ]; then bad "vulkan-validationlayers is not installed in the image"; else echo "SKIP: validation layer not installed"; fi
      return 0
    fi
    local vvl=VK_LAYER_KHRONOS_validation
    # Synchronisation validation too: the smoke app's barriers must be right for the mirror work to be meaningful.
    local sync=VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
    smoke_run vvl all VK_INSTANCE_LAYERS=$vvl $sync --
    assert_vvl_loaded vvl
    windowed_run vvl-windowed VK_INSTANCE_LAYERS=$vvl $sync
    assert_vvl_loaded vvl-windowed
    # WDB layer + VVL together; the loader decides the order.
    smoke_run vvl-recon all WDB_ENABLE=1 WDB_MODE=recon VK_INSTANCE_LAYERS=$vvl $sync --
    assert_vvl_loaded vvl-recon
    local dir=$logs/vvl-order; mkdir -p "$dir"
    to 120 "${cenv[@]}" WDB_ENABLE=1 WDB_MODE=recon WDB_LOG_DIR="$dir" VK_INSTANCE_LAYERS=$vvl VK_LOADER_DEBUG=layer "$smoke" --out "$dir" --scenario compute \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || bad "layer-order probe failed"
    # "vkCreateInstance layer callstack setup to:" lists the chain from the application downwards.
    local order
    order=$(awk '/vkCreateInstance layer callstack setup to:/{f=1;next} f&&/<Drivers>/{exit} f&&/LAYER: +VK_LAYER_/{printf "%s ", $NF}' "$dir/stderr.txt")
    echo "LAYER_ORDER (application -> driver): <Application> <Loader> ${order}<Drivers>" | tee "$logs/layer-order.txt"
    case $order in *VK_LAYER_WDB_afr*) ;; *) bad "WDB layer missing from the layer chain" ;; esac
    case $order in *$vvl*) ;; *) bad "validation layer missing from the layer chain" ;; esac
  }

  menv=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1)
  vvl=VK_LAYER_KHRONOS_validation

  mirror_exec() {  # 5.1 / 5.2
    local ex=$1
    smoke_run "mirror-$ex" all "${menv[@]}" WDB_TEST_B_EXEC="$ex" WDB_MIRROR_STRICT=1 --
    assert_mirror "mirror-$ex" "$ex"
    # Ruling 33: threads ended inside layer calls (pthread_exit from a signal handler as Wine does, pthread_cancel); the
    # statically linked libgcc of the real layer is on the path here. The process must exit cleanly (no abort).
    smoke_run "mirror-$ex-thread-exit" thread_exit "${menv[@]}" WDB_TEST_B_EXEC="$ex" -- --scenario thread_exit
    # record_only: B's memory contents do not matter, A's memory is mapped directly (no shadow, no copies).
    if [ "$ex" = record_only ]; then assert_mem_init "mirror-$ex" direct_a; else assert_mem_init "mirror-$ex" shadow; fi
    local note=$sub_note
    windowed_run "mirror-$ex-windowed" "${menv[@]}" WDB_TEST_B_EXEC="$ex" WDB_MIRROR_STRICT=1
    assert_mirror "mirror-$ex-windowed" "$ex"
    assert_present_drops "mirror-$ex-windowed"
    sub_note="$note; windowed: $sub_note"
  }

  mirror_vvl() {  # 5.3
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      [ "$vvl_required" -eq 1 ] && bad "vulkan-validationlayers is not installed in the image"
      sub_note="validation layer not installed"; return 0
    fi
    smoke_run mirror-vvl all "${menv[@]}" WDB_TEST_B_EXEC=full VK_INSTANCE_LAYERS=$vvl \
      VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT --
    assert_vvl_loaded mirror-vvl
    assert_mirror mirror-vvl full
    sub_note="val_errors=$(grep -oE 'val_errors=[0-9]+' "$logs/mirror-vvl/stdout.txt" | awk -F= '{t += $2} END {print t + 0}'); $sub_note"
  }

  mirror_vkcube() {  # 5.4
    local dir=$logs/mirror-vkcube rc=0; mkdir -p "$dir"
    have_xvfb || { bad "xvfb-run missing, cannot run vkcube"; return 0; }
    command -v vkcube >/dev/null 2>&1 || { bad "vkcube missing (vulkan-tools)"; return 0; }
    to 180 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_B_EXEC=full xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 300 \
      >"$dir/vkcube.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || { tail -20 "$dir/vkcube.txt"; bad "vkcube exited $rc"; }
    assert_mirror mirror-vkcube full
  }

  # 5.20: the WDB_LIVE switch (docs/MEAT3.md). WDB_CONFIG holds WDB_LIVE=on; once the run has a periodic MIRROR_STATS line the
  # file is rewritten to WDB_LIVE=off: B is degraded at a present (MIRROR_B_DEGRADED reason=live_off at INFO, never
  # MIRROR_B_LOST), the scenario passes with every frame, no B call after the degrade, the final MIRROR_STATS live=off.
  # The flip waits for the first periodic MIRROR_STATS (1 s) and the watcher reads the file every 250 ms: the run must last well
  # past 1.5 s. lavapipe draws 640x360 at about 800 frames a second here, so 1200 frames (1.5 s) raced the flip: 4000.
  mirror_live_off() {
    local label=mirror-live dir=$logs/mirror-live cfgd=/tmp/wdb-live-conf cfg rc=0 w runner=() frames=${WDB_LIVE_FRAMES:-4000} L st n
    cfg=$cfgd/mirror-live.conf
    install -d -m 0755 "$cfgd"; printf 'WDB_LIVE=on\n' >"$cfg"; chmod 0644 "$cfg"
    mkdir -p "$dir"; rm -f "$dir"/layer-*.log
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    ( for _ in $(seq 1 1200); do grep -qs ' MIRROR_STATS why=periodic' "$dir"/layer-*.log && break; sleep 0.05; done
      printf 'WDB_LIVE=off\n' >"$cfg" ) &
    w=$!
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_B_EXEC=full WDB_CONFIG="$cfg" "${runner[@]}" "$smoke" --out "$dir" \
      --timeout 240 --windowed --scenario afr_draw --frames "$frames" --width 640 --height 360 >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    wait "$w" || true
    summary_files+=("$dir/stdout.txt")
    grep -E '^SMOKE scenario=' "$dir/stdout.txt" | cut -c1-200 || true
    assert_smoke "$label" "$dir/stdout.txt" "$rc" afr_draw
    n=$(grep -c '^AFR_EXPECT scenario=afr_draw ' "$dir/stdout.txt" || true)
    [ "$n" -eq "$frames" ] || bad "$label: $n AFR_EXPECT lines, expected $frames (a frame lost)"
    L=$(grep -l ' LIVE_OFF requested' "$dir"/layer-*.log | head -1 || true)
    [ -n "$L" ] || { bad "$label: no LIVE_OFF requested line (the run ended before the flip?)"; return 0; }
    grep -E ' (LIVE_|MIRROR_B_DEGRADED|MIRROR_B_LOST)' "$L" | sed -E 's/^.* (LIVE_|MIRROR_B)/\1/' | cut -c1-200 || true
    grep -q ' INFO MIRROR_B_DEGRADED reason=live_off ' "$L" || bad "$label: no MIRROR_B_DEGRADED reason=live_off at INFO"
    if grep -q ' MIRROR_B_LOST ' "$L"; then bad "$label: MIRROR_B_LOST"; fi
    if grep -qE ' MIRROR_B_DEGRADED reason=[^l]' "$L"; then bad "$label: B degraded for another reason too"; fi
    st=$(grep ' MIRROR_STATS why=destroy' "$L" | tail -1)
    printf '%s' "$st" | grep -q ' b_state=degraded ' || bad "$label: the final MIRROR_STATS is not b_state=degraded"
    printf '%s' "$st" | grep -q ' b_calls_after_degrade=0 ' || bad "$label: b_calls_after_degrade is not 0"
    printf '%s' "$st" | grep -qE ' live=off( |$)' || bad "$label: the final MIRROR_STATS is not live=off"
    sub_note="$(printf '%s' "$st" | grep -oE ' (a_submits|b_submits)=[0-9]+' | tr '\n' ' ')$(grep -oE 'since_write_ms=-?[0-9]+' "$L" | head -1)"
  }

  mirror_stall() {  # 5.5
    local dir=$logs/mirror-stall rc=0 t0 t1 ms; mkdir -p "$dir"
    t0=$(date +%s%N)
    to 60 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_STALL=1 WDB_B_FAIL=degrade \
      "$smoke" --out "$dir" --timeout 30 --scenario compute >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 ))
    grep -hE '^SMOKE |MIRROR_(TEST_B_STALL|B_DEGRADED|B_LOST) ' "$dir/stdout.txt" "$dir"/layer-*.log 2>/dev/null | cut -c1-250 || true
    [ "$rc" -eq 0 ] || bad "stall: wdb_smoke exited $rc"
    grep -q '^SMOKE scenario=compute result=pass ' "$dir/stdout.txt" || bad "stall: compute did not pass on A while B was stalled"
    grep -q 'MIRROR_TEST_B_STALL ' "$dir"/layer-*.log 2>/dev/null || bad "stall: the stall was not injected (no MIRROR_TEST_B_STALL)"
    grep -q 'MIRROR_B_DEGRADED ' "$dir"/layer-*.log 2>/dev/null || bad "stall: no MIRROR_B_DEGRADED line"
    if grep -q 'MIRROR_B_LOST ' "$dir"/layer-*.log 2>/dev/null; then bad "stall: MIRROR_B_LOST under WDB_B_FAIL=degrade"; fi
    [ "$ms" -le 10000 ] || bad "stall: took ${ms} ms, bound is 10000 ms"
    sub_note="wall ${ms} ms; $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$dir"/layer-*.log 2>/dev/null | head -1)"
  }

  # mirror_stall_loop <degrade|lost> <runs>: the 5.5 stall, repeated (5.14 / 5.15). B is released while the application
  # destroys what A finished with, so B's in-flight compute work races the destroys: every run must finish cleanly.
  # degrade also runs after_degrade (--frames frames of host-side calls, resets, frees, objects made after the degrade and GPU
  # work, then the destroys) and after_degrade_mt (two threads recording, submitting and destroying across the degrade).
  # Nothing may reach B once it is out of use (invariant 22): the last MIRROR_STATS of every layer log must show
  # b_calls_after_degrade=0, and the skipped host-side actions show up as drop_b_out_of_use.
  mirror_stall_loop() {
    local policy=$1 runs=$2 i dir rc t0 t1 ms crashes=0 failures=0 slow=0 maxms=0 tag scen sc f last oou=0 n
    [ "$policy" = lost ] && tag=MIRROR_B_LOST || tag=MIRROR_B_DEGRADED
    [ "$policy" = lost ] && scen=compute || scen=compute,after_degrade,after_degrade_mt
    for i in $(seq 1 "$runs"); do
      dir=$logs/mirror-stall-$policy/$i; mkdir -p "$dir"; rc=0
      t0=$(date +%s%N)
      to 90 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_B_STALL=1 WDB_B_FAIL="$policy" \
        "$smoke" --out "$dir" --timeout 30 --scenario "$scen" --frames "${WDB_DEGRADE_FRAMES:-20}" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 )); [ "$ms" -gt "$maxms" ] && maxms=$ms
      if grep -qE 'crashed: SIG|SIGSEGV|SIGBUS|SIGABRT' "$dir/stdout.txt" "$dir/stderr.txt" 2>/dev/null || [ "$rc" -gt 128 ]; then
        crashes=$((crashes + 1)); echo "run $i: CRASH rc=$rc $(grep -ohE 'crashed: [A-Z]+[^ ]*' "$dir/stdout.txt" | head -1)"
      fi
      grep -q "$tag " "$dir"/layer-*.log 2>/dev/null || { failures=$((failures + 1)); echo "run $i: no $tag line"; }
      if [ "$policy" = degrade ]; then
        [ "$rc" -eq 0 ] || { failures=$((failures + 1)); echo "run $i: rc=$rc"; }
        for sc in compute after_degrade after_degrade_mt; do
          grep -q "^SMOKE scenario=$sc result=pass " "$dir/stdout.txt" || { failures=$((failures + 1)); echo "run $i: $sc did not pass: $(grep -E "^SMOKE scenario=$sc " "$dir/stdout.txt" | cut -c1-160)"; }
        done
        if grep -q 'MIRROR_B_LOST ' "$dir"/layer-*.log 2>/dev/null; then failures=$((failures + 1)); echo "run $i: MIRROR_B_LOST under degrade"; fi
      else
        # lost: the application's wait gets VK_ERROR_DEVICE_LOST (sticky), the scenario fails cleanly on it
        grep -qE '^SMOKE scenario=compute result=fail reason=.*VK_ERROR_DEVICE_LOST' "$dir/stdout.txt" \
          || { failures=$((failures + 1)); echo "run $i: compute did not fail with VK_ERROR_DEVICE_LOST: $(grep -E '^SMOKE scenario=' "$dir/stdout.txt" | cut -c1-160)"; }
        if grep -q 'MIRROR_B_DEGRADED ' "$dir"/layer-*.log 2>/dev/null; then failures=$((failures + 1)); echo "run $i: MIRROR_B_DEGRADED under lost"; fi
      fi
      for f in "$dir"/layer-*.log; do
        [ -f "$f" ] || continue
        last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
        [ -n "$last" ] || continue
        case " $last " in
          *" b_calls_after_degrade=0 "*) ;;
          *) failures=$((failures + 1)); echo "run $i: ${f##*/}: $(printf '%s' "$last" | grep -oE 'b_calls_after_degrade=[^ ]*' || echo 'no b_calls_after_degrade field')" ;;
        esac
        n=$(printf '%s' "$last" | grep -oE 'drop_b_out_of_use=[0-9]+' | cut -d= -f2 || true); oou=$((oou + ${n:-0}))
      done
      [ "$ms" -le 30000 ] || { slow=$((slow + 1)); echo "run $i: took ${ms} ms"; }
    done
    [ "$policy" = lost ] || [ "$oou" -gt 0 ] || { failures=$((failures + 1)); echo "stall-$policy: no drop_b_out_of_use in any run (after_degrade's host-side actions should be skipped on B)"; }
    echo "stall-$policy: runs=$runs crashes=$crashes failures=$failures slow=$slow max_ms=$maxms"
    [ "$crashes" -eq 0 ] || bad "stall-$policy: $crashes of $runs runs crashed"
    [ "$failures" -eq 0 ] || bad "stall-$policy: $failures failed check(s)"
    [ "$slow" -eq 0 ] || bad "stall-$policy: $slow run(s) over 30000 ms"
    local dd; dd=$(grep -ohE 'deferred_destroys=[0-9]+' "$logs/mirror-stall-$policy"/*/layer-*.log 2>/dev/null | cut -d= -f2 | sort -n | tail -1)
    sub_note="runs=$runs crashes=$crashes failures=$failures max ${maxms} ms; max deferred_destroys=${dd:--}; drop_b_out_of_use=$oou b_calls_after_degrade=0"
  }

  # mirror_abandon_loop <label> <runs> [ENV=VAL...]: device B abandoned at vkDestroyDevice on purpose (WDB_TEST_B_ABANDON), the
  # path the 5.14 crash took (MIRROR_B_ABANDONED reason=teardown_idle_timeout, then SIGSEGV at the instance teardown: the loader
  # unmapped the ICD under B's still running threads). The runs cycle three shapes:
  #   hold        B is healthy until vkDestroyDevice, then stalls on every queue for good: the drain times out, B degrades
  #               (reason=idle_timeout) and the teardown wait times out (reason=teardown_idle_timeout);
  #   stall+hold  5.14's shape with a stall that is never released: B is stuck from the degrade on (after_degrade, after_degrade_mt);
  #   stall+1     the stall released at the degrade, B abandoned at once while it may still run (reason=test).
  # Every run: no crash, rc 0, every scenario passes, no MIRROR_B_LOST, b_calls_after_degrade=0; under hold every process that
  # brought B up abandons it (MIRROR_B_ABANDONED, then MIRROR_B_INSTANCE_KEPT at the instance teardown), under stall+1 at least
  # one does. The extra ENV=VAL are the base environment (single device, or the twin ICD's).
  mirror_abandon_loop() {
    local label=$1 runs=$2; shift 2
    local base=("$@") i dir rc t0 t1 ms crashes=0 failures=0 maxms=0 shape scen sc f last ab=0 procs nab envs
    for i in $(seq 1 "$runs"); do
      case $(( (i - 1) % 3 )) in
        0) shape=hold; scen=compute,fences,mt_submit; envs=(WDB_TEST_B_ABANDON=hold) ;;
        1) shape=stall+hold; scen=compute,after_degrade,after_degrade_mt; envs=(WDB_TEST_B_ABANDON=hold WDB_TEST_B_STALL=1) ;;
        *) shape=stall+1; scen=compute,after_degrade,after_degrade_mt; envs=(WDB_TEST_B_ABANDON=1 WDB_TEST_B_STALL=1) ;;
      esac
      dir=$logs/$label/$i; mkdir -p "$dir"; rc=0
      t0=$(date +%s%N)
      to 120 "${cenv[@]}" WDB_LOG_DIR="$dir" "${base[@]}" WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=1000 "${envs[@]}" \
        "$smoke" --out "$dir" --timeout 60 --scenario "$scen" --frames "${WDB_DEGRADE_FRAMES:-20}" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
      t1=$(date +%s%N); ms=$(( (t1 - t0) / 1000000 )); [ "$ms" -gt "$maxms" ] && maxms=$ms
      if grep -qE 'crashed: SIG|SIGSEGV|SIGBUS|SIGABRT' "$dir/stdout.txt" "$dir/stderr.txt" 2>/dev/null || [ "$rc" -gt 128 ]; then
        crashes=$((crashes + 1)); echo "run $i ($shape): CRASH rc=$rc $(grep -ohE 'crashed: [A-Z]+[^ ]*' "$dir/stdout.txt" | head -1)"
      fi
      [ "$rc" -eq 0 ] || { failures=$((failures + 1)); echo "run $i ($shape): rc=$rc"; }
      for sc in ${scen//,/ }; do
        grep -q "^SMOKE scenario=$sc result=pass " "$dir/stdout.txt" || { failures=$((failures + 1)); echo "run $i ($shape): $sc did not pass: $(grep -E "^SMOKE scenario=$sc " "$dir/stdout.txt" | cut -c1-200)"; }
      done
      procs=0; nab=0
      for f in "$dir"/layer-*.log; do
        [ -f "$f" ] || continue
        if grep -q 'MIRROR_B_LOST ' "$f"; then failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: MIRROR_B_LOST under degrade"; fi
        grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
        twin_check "$label" "$f"
        procs=$((procs + 1))
        if grep -q 'MIRROR_B_ABANDONED ' "$f"; then
          nab=$((nab + 1))
          grep -q 'MIRROR_B_INSTANCE_KEPT ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: B abandoned but no MIRROR_B_INSTANCE_KEPT"; }
          if grep -qE 'MIRROR_B_ABANDONED .*pin_failed=[1-9]' "$f"; then failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: $(grep -oE 'pinned=[0-9]+ pin_failed=[0-9]+' "$f" | head -1)"; fi
          case $shape in
            stall+1) grep -q 'MIRROR_B_ABANDONED reason=test ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: not reason=test"; } ;;
            *) grep -q 'MIRROR_B_ABANDONED reason=teardown_idle_timeout ' "$f" || { failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: not reason=teardown_idle_timeout"; } ;;
          esac
        elif [ "$shape" != stall+1 ]; then
          failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: B brought up but not abandoned under hold"
        fi
        last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
        case " $last " in *" b_calls_after_degrade=0 "*) ;; *) failures=$((failures + 1)); echo "run $i ($shape): ${f##*/}: $(printf '%s' "$last" | grep -oE 'b_calls_after_degrade=[^ ]*' || echo 'no final MIRROR_STATS')" ;; esac
      done
      [ "$nab" -ge 1 ] || { failures=$((failures + 1)); echo "run $i ($shape): no process abandoned B (processes with B: $procs)"; }
      ab=$((ab + nab))
      [ "$ms" -le 60000 ] || { failures=$((failures + 1)); echo "run $i ($shape): took ${ms} ms"; }
    done
    echo "$label: runs=$runs crashes=$crashes failures=$failures abandoned=$ab max_ms=$maxms"
    [ "$crashes" -eq 0 ] || bad "$label: $crashes of $runs runs crashed"
    [ "$failures" -eq 0 ] || bad "$label: $failures failed check(s)"
    sub_note="runs=$runs crashes=$crashes failures=$failures abandoned=$ab max ${maxms} ms"
  }

  # 5.21 (docs/REALAPPS.md D1): wdb_smoke api10_instance creates a second instance with apiVersion 1.0 and no extensions, as
  # Sascha Willems' examples do. The layer adds VK_KHR_get_physical_device_properties2 for A's identity; it used to query the next
  # layer before the instance existed, which Mesa's device_select layer (installed with lavapipe and RADV) answered with a crash.
  mirror_api10() {
    local m dir rc n
    for m in mirror afr; do
      dir=$logs/mirror-api10-$m; rc=0; mkdir -p "$dir"
      to 120 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_MODE=$m WDB_TEST_B_EXEC=full \
        "$smoke" --out "$dir" --timeout 60 --scenario api10_instance,compute >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
      grep -hE '^SMOKE |^api10_instance:|MIRROR_INSTANCE_EXT ' "$dir/stdout.txt" "$dir"/layer-*.log 2>/dev/null | cut -c1-250 || true
      assert_smoke "mirror-api10-$m" "$dir/stdout.txt" "$rc" api10_instance compute
      n=$(cat "$dir"/layer-*.log 2>/dev/null | grep -c 'MIRROR_INSTANCE_EXT added=VK_KHR_get_physical_device_properties2 ' || true)
      [ "$n" -ge 1 ] || bad "mirror-api10-$m: no MIRROR_INSTANCE_EXT line (the 1.0 instance did not get the internal extension)"
      [ "$(cat "$dir"/layer-*.log 2>/dev/null | grep -c 'MIRROR_TOPOLOGY ' || true)" -ge 2 ] || bad "mirror-api10-$m: B was not brought up for both instances"
      sub_note="$sub_note $m:instance_ext=$n"
    done
    # docs/REALAPPS.md D2: under afr the layer queried A with the core vkGetPhysicalDeviceProperties2 on that 1.0 instance (only
    # the KHR spelling is allowed there); the validation layer reported UNASSIGNED-API-Version-Violation for every 1.0 program.
    if [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      dir=$logs/mirror-api10-afr-vvl; rc=0; mkdir -p "$dir"
      to 180 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_MODE=afr WDB_TEST_B_EXEC=full VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
        "$smoke" --out "$dir" --timeout 90 --scenario api10_instance,compute >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
      assert_smoke "mirror-api10-afr-vvl" "$dir/stdout.txt" "$rc" api10_instance compute
      n=$(cat "$dir/stdout.txt" "$dir/stderr.txt" | grep -c 'API-Version-Violation' || true)
      [ "$n" -eq 0 ] || { cat "$dir/stdout.txt" "$dir/stderr.txt" | grep -A1 'API-Version-Violation' | head -4 | cut -c1-250; bad "mirror-api10-afr-vvl: $n API-Version-Violation message(s)"; }
      sub_note="$sub_note afr+vvl:api_version_violations=$n"
    fi
  }

  # 5.22 / T.15 / T.16 (ruling 61): wdb_smoke sparse in a window, a sparse residency texture and a sparse buffer whose binds the
  # layer carries out on both devices. sparse_run <label> <shown 0|1> <pass|skip> [ENV=VAL...]: one run; checks the scenario's
  # result, MIRROR_SPARSE shown=<shown> in every log, and leaves the final MIRROR_STATS line of the first log in $sp_last.
  sparse_run() {
    local label=$1 shown=$2 want=$3; shift 3
    local dir=$logs/$label rc=0 runner=() f n=0
    mkdir -p "$dir"
    have_xvfb && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    say "$label: wdb_smoke --windowed --scenario sparse --frames 30"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "$@" "${runner[@]}" "$smoke" --out "$dir" --timeout 240 --windowed --scenario sparse \
      --frames 30 --width 640 --height 360 >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL|  mismatch|VALIDATION|SPARSE_|AFR_SELFCHECK)' "$dir/stdout.txt" | cut -c1-300 || true
    summary_files+=("$dir/stdout.txt")
    [ "$rc" -eq 0 ] || bad "$label: wdb_smoke exited $rc"
    grep -qE "^SMOKE scenario=sparse result=$want " "$dir/stdout.txt" || bad "$label: scenario sparse did not $want"
    sp_last=""
    for f in "$dir"/layer-*.log; do
      [ -f "$f" ] || continue
      n=$((n + 1))
      grep -qE "MIRROR_SPARSE knob=[a-z]+ shown=$shown " "$f" || bad "$label: ${f##*/}: $(grep -hE 'MIRROR_SPARSE ' "$f" | head -1 | cut -c1-200) (expected shown=$shown)"
      grep -qE "MIRROR_SPARSE_DEVICE shown=$shown " "$f" || bad "$label: ${f##*/}: no MIRROR_SPARSE_DEVICE shown=$shown"
      if grep -qE 'MIRROR_ASSERT |MIRROR_LEAK |MIRROR_BAD_MAGIC ' "$f"; then grep -hE 'MIRROR_ASSERT |MIRROR_LEAK |MIRROR_BAD_MAGIC ' "$f" | head -3 | cut -c1-200; bad "$label: ${f##*/}: MIRROR_ASSERT / LEAK / BAD_MAGIC"; fi
      [ -n "$sp_last" ] || sp_last=$(grep 'MIRROR_STATS ' "$f" | tail -1 | grep ' sparse_bind_calls=[1-9]' || true)
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log"
  }
  # sparse_counts <label> <b_exec> [extra]: the final MIRROR_STATS of the process that bound pages.
  sparse_counts() {
    local label=$1 ex=$2 a b u sk
    [ -n "$sp_last" ] || { bad "$label: no final MIRROR_STATS with sparse_bind_calls > 0"; return 0; }
    [ "$(field "$sp_last" b_state)" = healthy ] || bad "$label: b_state=$(field "$sp_last" b_state)"
    [ "$(field "$sp_last" b_exec)" = "$ex" ] || bad "$label: b_exec=$(field "$sp_last" b_exec), expected $ex"
    a=$(field "$sp_last" sparse_binds_a); b=$(field "$sp_last" sparse_binds_b); u=$(field "$sp_last" sparse_unbinds_b)
    sk=$(field "$sp_last" sparse_skipped_record_only)
    [ "$(field "$sp_last" sparse)" = shown ] || bad "$label: sparse=$(field "$sp_last" sparse)"
    [ "${a:-0}" -gt 0 ] || bad "$label: sparse_binds_a=$a"
    if [ "$ex" = full ]; then
      [ "${b:-0}" = "${a:-x}" ] || bad "$label: sparse_binds_b=$b differs from sparse_binds_a=$a"
      [ "${u:-0}" -gt 0 ] || bad "$label: sparse_unbinds_b=$u (the scenario unbinds)"
    else
      [ "${b:-0}" = 0 ] || bad "$label: sparse_binds_b=$b under record_only"
      [ "${sk:-0}" = "${a:-x}" ] || bad "$label: sparse_skipped_record_only=$sk, expected sparse_binds_a=$a"
    fi
    for k in sparse_refused_shared_memory sparse_refused_queue_family sparse_missing_on_b sparse_b_failures sparse_a_failures sparse_reqs_differ; do
      [ "$(field "$sp_last" $k)" = 0 ] || bad "$label: $k=$(field "$sp_last" $k)"
    done
    sub_note="$sub_note $label: calls=$(field "$sp_last" sparse_bind_calls) binds_a=$a binds_b=$b unbinds_b=$u skipped_record_only=${sk:-0} verify_mismatch=$(field "$sp_last" verify_mismatch)"
  }
  mirror_sparse() {  # 5.22
    sparse_run mirror-sparse-full 1 pass "${menv[@]}" WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 WDB_VERIFY=1
    sparse_counts mirror-sparse-full full
    [ "$(field "$sp_last" verify_mismatch)" = 0 ] || bad "mirror-sparse-full: verify_mismatch=$(field "$sp_last" verify_mismatch)"
    sparse_run mirror-sparse-ro 1 pass "${menv[@]}" WDB_TEST_B_EXEC=record_only
    sparse_counts mirror-sparse-ro record_only
    sparse_run mirror-sparse-hide 0 skip "${menv[@]}" WDB_TEST_B_EXEC=full WDB_SPARSE=hide
    grep -q 'MIRROR_SPARSE knob=hide shown=0 reason=knob_hide ' "$logs"/mirror-sparse-hide/layer-*.log || bad "mirror-sparse-hide: no reason=knob_hide"
    grep -q 'reason="sparseBinding / sparseResidencyImage2D not offered' "$logs/mirror-sparse-hide/stdout.txt" || bad "mirror-sparse-hide: the skip reason"
    if [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      sparse_run mirror-sparse-vvl 1 pass "${menv[@]}" WDB_TEST_B_EXEC=full VK_INSTANCE_LAYERS=$vvl
      if grep -E 'val_errors=[1-9]' "$logs/mirror-sparse-vvl/stdout.txt"; then bad "mirror-sparse-vvl: validation errors"; fi
    fi
  }
  twin_sparse() {  # T.15
    sparse_run twin-sparse 1 pass "${tenv[@]}" WDB_MIRROR_STRICT=1 WDB_VERIFY=1
    grep -q 'MIRROR_SPARSE knob=mirror shown=1 reason=agree same_physical=0 ' "$logs"/twin-sparse/layer-*.log || bad "twin-sparse: no reason=agree same_physical=0"
    sparse_counts twin-sparse full
  }
  twin_sparse_diff() {  # T.16
    sparse_run twin-sparse-diff 0 skip "${tenv[@]}" WDBTWIN_SPARSE_DIFF=1
    grep -q 'MIRROR_SPARSE knob=mirror shown=0 reason=mismatch same_physical=0 detail=property:residencyAlignedMipSize' "$logs"/twin-sparse-diff/layer-*.log \
      || bad "twin-sparse-diff: $(grep -h 'MIRROR_SPARSE ' "$logs"/twin-sparse-diff/layer-*.log | head -1 | cut -c1-200)"
    sub_note="hidden: $(grep -ohE 'reason=mismatch same_physical=0 detail=[^ ]+' "$logs"/twin-sparse-diff/layer-*.log | head -1)"
  }

  mirror_bogus_b() {  # 5.6
    local dir=$logs/mirror-bogus-b rc=0; mkdir -p "$dir"
    to 120 "${cenv[@]}" WDB_LOG_DIR="$dir" WDB_ENABLE=1 WDB_MODE=mirror WDB_GPU_B=0000:ff:1f.7 \
      "$smoke" --out "$dir" --timeout 60 --scenario compute,fences >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -hE '^SMOKE |MIRROR_(FALLBACK|TOPOLOGY) ' "$dir/stdout.txt" "$dir"/layer-*.log 2>/dev/null | cut -c1-250 || true
    assert_smoke mirror-bogus-b "$dir/stdout.txt" "$rc" compute fences
    grep -q 'MIRROR_FALLBACK action=pass_through ' "$dir"/layer-*.log 2>/dev/null || bad "bogus WDB_GPU_B: no MIRROR_FALLBACK action=pass_through"
    if grep -q 'MIRROR_TOPOLOGY ' "$dir"/layer-*.log 2>/dev/null; then bad "bogus WDB_GPU_B: mirror engaged anyway (MIRROR_TOPOLOGY)"; fi
    sub_note=$(grep -ohE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$dir"/layer-*.log 2>/dev/null | head -1)
  }

  # chaos_case <label> <expected reason> [ENV=VAL...]: WDB_TEST_CHAOS on lavapipe (one device, so there is no B): the instance must fall
  # back to pass-through with exactly that reason, engage no mirror, and the application must still run.
  chaos_case() {
    local label=$1 reason=$2; shift 2
    local dir=$logs/$label rc=0; mkdir -p "$dir"
    to 120 "${cenv[@]}" WDB_LOG_DIR="$dir" WDB_ENABLE=1 WDB_MODE=mirror "$@" \
      "$smoke" --out "$dir" --timeout 60 --scenario compute,fences >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -hE '^SMOKE |MIRROR_(FALLBACK|TOPOLOGY|CHAOS)|CHAOS_DIFF' "$dir/stdout.txt" "$dir"/layer-*.log 2>/dev/null | cut -c1-300 || true
    assert_smoke "$label" "$dir/stdout.txt" "$rc" compute fences
    grep -qE "MIRROR_FALLBACK action=pass_through reason=$reason( |\$)" "$dir"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_FALLBACK action=pass_through reason=$reason"
    if grep -q 'MIRROR_TOPOLOGY ' "$dir"/layer-*.log 2>/dev/null; then bad "$label: mirror engaged anyway (MIRROR_TOPOLOGY)"; fi
    if grep -q 'CHAOS_DIFF' "$dir"/layer-*.log 2>/dev/null; then bad "$label: a CHAOS_DIFF report without a B"; fi
  }

  mirror_chaos() {  # 5.16
    chaos_case chaos-no-b chaos_no_b WDB_TEST_CHAOS=1
    sub_note="chaos_no_b ok"
  }

  mirror_chaos_conflicts() {  # 5.17
    chaos_case chaos-conflict chaos_conflict WDB_TEST_CHAOS=1 WDB_TEST_SAME_DEVICE=1
    # Isolation under chaos: one WARN, ignored; lavapipe then has no B, so the instance still falls back with chaos_no_b.
    chaos_case chaos-isolate chaos_no_b WDB_TEST_CHAOS=1 WDB_TEST_ISOLATE=got
    # wdb_smoke runs each scenario in its own process (one layer log each): exactly one warning in every log
    local lg w nlogs=0
    for lg in "$logs"/chaos-isolate/layer-*.log; do
      nlogs=$((nlogs + 1))
      w=$(grep -c 'WARN MIRROR_CHAOS_ISOLATE_IGNORED' "$lg" || true)
      [ "$w" -eq 1 ] || bad "chaos-isolate: ${lg##*/} has $w MIRROR_CHAOS_ISOLATE_IGNORED warnings, expected exactly one"
    done
    [ "$nlogs" -gt 0 ] || bad "chaos-isolate: no layer log"
    # Chaos off: WDB_TEST_ISOLATE=got must not warn about chaos, and nothing chaos-related appears.
    local dir=$logs/chaos-off rc=0; mkdir -p "$dir"
    to 120 "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_ISOLATE=got \
      "$smoke" --out "$dir" --timeout 60 --scenario compute,fences >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    assert_smoke chaos-off "$dir/stdout.txt" "$rc" compute fences
    if cat "$dir"/layer-*.log 2>/dev/null | grep -v ' config: ' | grep -qE 'CHAOS_|MIRROR_CHAOS|WDB_TEST_CHAOS|chaos_'; then bad "chaos-off: chaos lines without WDB_TEST_CHAOS"; fi
    sub_note="conflict, isolation warn x1, chaos off clean"
  }

  mirror_chaos_collect() {  # 5.18: the C1 collector against lavapipe (icd_bringup)
    local dir=$logs/chaos-collect rc=0; mkdir -p "$dir"
    to 180 "${cenv[@]}" WDB_LOG_DIR="$dir" "$B/icd_bringup" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -h 'ICD_BRINGUP chaos_collect' "$dir/stdout.txt" | cut -c1-300 || true
    [ "$rc" -eq 0 ] || { tail -5 "$dir/stdout.txt"; bad "icd_bringup exited $rc"; }
    grep -q 'ICD_BRINGUP chaos_collect a_ok=1 b_ok=1 .*CHAOS_DIFF_SUMMARY exts=0 features=0 queues=0 mem_types=0 heaps=0 limits=0 formats=0' "$dir/stdout.txt" \
      || bad "icd_bringup: no clean chaos_collect line"
    sub_note=$(grep -ho 'feature_structs=[0-9]* feature_bits=[0-9]* queues=[0-9]* formats=[0-9]*' "$dir/stdout.txt" | head -1)
  }

  mirror_verify() {  # 5.7, non-fatal while VERIFY lands
    sub_warn=1
    smoke_run mirror-verify all "${menv[@]}" WDB_TEST_B_EXEC=full WDB_VERIFY=1 --
    local d=$logs/mirror-verify ok mm
    ok=$(cat "$d"/layer-*.log 2>/dev/null | grep -c 'VERIFY_OK ' || true)
    mm=$(cat "$d"/layer-*.log 2>/dev/null | grep -c 'VERIFY_MISMATCH ' || true)
    [ "$ok" -gt 0 ] || bad "verify: no VERIFY_OK lines (WDB_VERIFY not landed yet?)"
    [ "$mm" -eq 0 ] || { grep -h 'VERIFY_MISMATCH ' "$d"/layer-*.log | head -5 | cut -c1-250; bad "verify: $mm VERIFY_MISMATCH line(s)"; }
    sub_note="VERIFY_OK=$ok VERIFY_MISMATCH=$mm"
  }

  mirror_shadow_forced() {  # 5.8: WDB_TEST_MEM=shadow keeps the shadow path covered under record_only
    # wdb_smoke under record_only + shadow: the ceiling stays shadow (lavapipe's types are HOST_CACHED, so they map as readback).
    smoke_run mirror-shadow all "${menv[@]}" WDB_TEST_B_EXEC=record_only WDB_MIRROR_STRICT=1 WDB_TEST_MEM=shadow --
    assert_mirror mirror-shadow record_only
    assert_mem_init mirror-shadow shadow
    grep -q 'MIRROR_MEM_INIT .*test_mem_shadow=1 no_shared=1 ' "$logs"/mirror-shadow/layer-*.log 2>/dev/null || bad "shadow: MIRROR_MEM_INIT does not show test_mem_shadow=1 no_shared=1"
    # a shadow ceiling under record_only still gets a real dirty tracker
    grep -qE 'MIRROR_DIRTY backend=(uffd_async|uffd_sync|soft_dirty|fullcopy) ' "$logs"/mirror-shadow/layer-*.log 2>/dev/null \
      || bad "shadow: no MIRROR_DIRTY line with a real backend (no tracker under WDB_TEST_MEM=shadow)"
    local note=$sub_note
    # mem_shadow (tests/integration): shadow_cached + the layer's verify comparison of every shadow page with A and B, under
    # record_only, coherent and non-coherent. Without `shadow` it would get direct_a and no shadow at all.
    local ms=$B/mem_shadow dir=$logs/mirror-shadow-mem extra rc out v nver=0
    [ -x "$ms" ] || { bad "shadow: $ms was not built"; return 0; }
    mkdir -p "$dir"
    for extra in shadow shadow,noncoherent; do
      rc=0; out=$dir/mem_shadow-${extra//,/-}
      to 300 "${cenv[@]}" WDB_TEST_B_EXEC=record_only "$ms" "$out.log" "$extra" >"$out.txt" 2>&1 || rc=$?
      tail -1 "$out.txt"
      [ "$rc" -eq 0 ] || { tail -5 "$out.txt"; bad "shadow: mem_shadow ($extra) exited $rc"; }
      grep -q 'MIRROR_MEM_INIT host_rung_ceiling=shadow .*b_exec=record_only test_mem_shadow=1 no_shared=1 ' "$out.log" \
        || bad "shadow: mem_shadow ($extra): MIRROR_MEM_INIT is not ceiling=shadow under record_only"
      v=$(grep -h 'MIRROR_MEM_TOTAL ' "$out.log" 2>/dev/null | grep -oE 'verify_pages=[0-9]+' | cut -d= -f2 | head -1 || true)
      nver=$((nver + ${v:-0}))
    done
    [ "$nver" -gt 0 ] || bad "shadow: mem_shadow compared no shadow pages"
    # storage_late under record_only: B does not run the late pipeline, so without the detector's marking its pages differ on B
    storage_late_run "$dir" record_only shadow
    # `shadow` is the shadow rung (2026-11-17): with a shared ceiling forced (`hostptr`, lavapipe's stand-in for RADV, whose
    # dma-buf probe passes) every upload allocation is still shadowed. Before, `shadow` only kept record_only off direct_a and
    # this run shared everything (shadow_allocs=0), as the first RADV run did. noncoherent: compute reads what the GPU wrote into
    # reclassified (shadow_cached) memory, which only an invalidate brings into a shadow (as in 5.11).
    smoke_run mirror-shadow-cap compute "${menv[@]}" WDB_TEST_B_EXEC=record_only WDB_TEST_MEM=shadow,hostptr,shadow_cached,noncoherent -- --scenario compute
    grep -q 'MIRROR_MEM_INIT host_rung_ceiling=hostptr host_rung_basis=test_mem_hostptr .*test_mem_shadow=1 no_shared=1 ' "$logs"/mirror-shadow-cap/layer-*.log 2>/dev/null \
      || bad "shadow-cap: MIRROR_MEM_INIT is not ceiling=hostptr (forced) with test_mem_shadow=1 no_shared=1"
    local csh csd; csh=$(mem_total mirror-shadow-cap shadow_allocs); csd=$(mem_total mirror-shadow-cap shared_allocs)
    [ "$csh" -gt 0 ] || bad "shadow-cap: shadow_allocs=0 under WDB_TEST_MEM=shadow with a hostptr ceiling"
    [ "$csd" -eq 0 ] || bad "shadow-cap: shared_allocs=$csd under WDB_TEST_MEM=shadow"
    # no_probe (2026-11-17): the host-pointer and dma-buf probes are skipped and reported as such, so `hostptr` forces nothing
    # (without no_probe lavapipe's host-pointer probe passes and the ceiling would be hostptr, as just above).
    smoke_run mirror-noprobe compute "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_MEM=no_probe,hostptr -- --scenario compute
    assert_mem_init mirror-noprobe shadow
    local p
    for p in hostptr dmabuf; do
      grep -q "MIRROR_ICD_DIAG probe name=$p result=skipped/.*note=\"skipped: WDB_TEST_MEM=no_probe\"" "$logs"/mirror-noprobe/layer-*.log 2>/dev/null \
        || bad "no_probe: no 'probe name=$p result=skipped ... WDB_TEST_MEM=no_probe' line"
    done
    grep -q 'MIRROR_TOPOLOGY .* hostptr=skipped/[^ ]* dmabuf=skipped/' "$logs"/mirror-noprobe/layer-*.log 2>/dev/null || bad "no_probe: MIRROR_TOPOLOGY does not show both probes skipped"
    sub_note="mem_shadow verify_pages=$nver; shadow-cap shadow_allocs=$csh shared_allocs=$csd; no_probe ok; $sl_note; $note"
  }

  mirror_direct() {  # 5.9: record_only maps A's memory directly (shadow_cached makes lavapipe's cached types eligible)
    smoke_run mirror-direct all "${menv[@]}" WDB_TEST_B_EXEC=record_only WDB_MIRROR_STRICT=1 WDB_TEST_MEM=shadow_cached --
    assert_mirror mirror-direct record_only
    assert_mem_init mirror-direct direct_a
    grep -q 'MIRROR_MEM_INIT .*host_rung_basis=b_record_only .*dirty_tracking=off ' "$logs"/mirror-direct/layer-*.log 2>/dev/null \
      || bad "direct: MIRROR_MEM_INIT does not show host_rung_basis=b_record_only dirty_tracking=off"
    # direct_a acquires no tracker: no userfaultfd and no uffd handler thread in the process, only the backend=none line
    grep -q 'MIRROR_DIRTY backend=none reason=direct_a' "$logs"/mirror-direct/layer-*.log 2>/dev/null \
      || bad "direct: no 'MIRROR_DIRTY backend=none reason=direct_a' line"
    if grep -qE 'MIRROR_DIRTY backend=(uffd_async|uffd_sync|soft_dirty|fullcopy) ' "$logs"/mirror-direct/layer-*.log 2>/dev/null; then
      bad "direct: a dirty backend was selected under direct_a (a tracker was created)"
    fi
    local di sh; di=$(mem_total mirror-direct direct_allocs); sh=$(mem_total mirror-direct shadow_allocs)
    [ "$di" -gt 0 ] || bad "direct: direct_allocs=0"
    [ "$sh" -eq 0 ] || bad "direct: shadow_allocs=$sh under direct_a"
    # GPU-write detector, single-card style: GPU writes into upload memory are reported (WARN), never asserted (nothing is shadowed).
    local uw na
    uw=$(cat "$logs"/mirror-direct/layer-*.log 2>/dev/null | grep -c 'MIRROR_UPLOAD_GPU_WRITE .*rung=direct_a ' || true)
    na=$(cat "$logs"/mirror-direct/layer-*.log 2>/dev/null | grep -c 'MIRROR_ASSERT' || true)
    [ "$uw" -gt 0 ] || bad "direct: no MIRROR_UPLOAD_GPU_WRITE rung=direct_a line"
    [ "$na" -eq 0 ] || { grep -h 'MIRROR_ASSERT' "$logs"/mirror-direct/layer-*.log | head -5 | cut -c1-250; bad "direct: $na MIRROR_ASSERT line(s)"; }
    sub_note="direct_allocs=$di shadow_allocs=$sh upload_gpu_write_lines=$uw; $sub_note"
  }

  mirror_no_coherent() {  # 5.10: no host-visible coherent type -> hostmem skips with a reason
    local dir=$logs/mirror-no-coherent rc=0; mkdir -p "$dir"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_MEM=noncoherent,shadow_cached \
      "$smoke" --out "$dir" --timeout 240 --scenario hostmem >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    grep -E '^SMOKE ' "$dir/stdout.txt" | cut -c1-250 || true
    [ "$rc" -eq 0 ] || bad "no-coherent: wdb_smoke exited $rc"
    grep -qE '^SMOKE scenario=hostmem result=skip reason="[^"]*coherent' "$dir/stdout.txt" || bad "no-coherent: hostmem did not skip with a coherent-memory reason"
    sub_note=$(grep -oE 'scenario=hostmem result=[a-z]+ reason="[^"]*"' "$dir/stdout.txt" | head -1)
  }

  # total_field <label> <key>: the sum of <key> over the MIRROR_MEM_TOTAL lines of every log of the run.
  total_field() {
    local f l t=0 v
    for f in "$logs/$1"/layer-*.log; do
      [ -f "$f" ] || continue
      while IFS= read -r l; do v=$(field "$l" "$2"); t=$((t + ${v:-0})); done < <(grep 'MIRROR_MEM_TOTAL ' "$f")
    done
    echo "$t"
  }

  # storage_late_run <dir> <b_exec> [extra WDB_TEST_MEM]: tests/integration/storage_late (a descriptor classified read-only
  # before the pipeline that writes it exists; the bind re-evaluates it). Sets sl_note.
  storage_late_run() {
    local dir=$1 ex=$2 extra=${3:-} sl=$B/storage_late out rc=0
    [ -x "$sl" ] || { bad "storage_late: $sl was not built"; sl_note="storage_late missing"; return 0; }
    mkdir -p "$dir"; out=$dir/storage_late-$ex
    to 300 "${cenv[@]}" WDB_TEST_B_EXEC="$ex" "$sl" "$out.log" "$extra" >"$out.txt" 2>&1 || rc=$?
    grep -E '^(FAIL|STORAGE_LATE_RESULT)' "$out.txt" | cut -c1-250 || true
    [ "$rc" -eq 0 ] || { tail -5 "$out.txt"; bad "storage_late ($ex) exited $rc"; }
    sl_note="storage_late[$ex]: $(grep -m1 '^STORAGE_LATE_RESULT ' "$out.txt" | cut -d' ' -f2- || true)"
  }

  # rec_total <label> <record> <key>: the sum of <key> over the <record> lines of every log of the run.
  rec_total() {
    local f l t=0 v
    for f in "$logs/$1"/layer-*.log; do
      [ -f "$f" ] || continue
      while IFS= read -r l; do v=$(field "$l" "$3"); t=$((t + ${v:-0})); done < <(grep "$2 " "$f")
    done
    echo "$t"
  }

  # MIRROR_ASSERT lines allowed in 5.11 / 5.12: the GPU-write detector on memory that shadow_cached reclassified as upload
  # (lavapipe has only HOST_CACHED types, which the application legitimately writes with the GPU). Anything else fails.
  allowed_assert='MIRROR_ASSERT shadow_gpu_write .*reclassified=1'

  # mem_shadow_wb <label> <dirty...>: the mem_shadow WP11a cases under each backend. gpu_half: the GPU fills half a page, the CPU
  # writes the other half; A must keep the GPU's bytes. dirty_init: A and B start as 0xA5 garbage, the CPU writes zeros; nothing of
  # the garbage may survive (A and B are zeroed when the shadow is set up), and the 256 MiB allocation's zeroing time is reported.
  # gpu_first: the GPU writes before the first map; A must keep those bytes (the zeroing happens at allocation, not at the map).
  # never_mapped: freed shadows that were never mapped leave the dirty tracker (a new shadow at the same address is tracked).
  mem_shadow_wb() {
    local label=$1; shift
    local ms=$B/mem_shadow dir=$logs/$label-mem-shadow dirty mode rc out be res notes=""
    [ -x "$ms" ] || { bad "$label: $ms was not built"; return 0; }
    mkdir -p "$dir"
    for dirty in "$@"; do
      for mode in gpu_half dirty_init gpu_first never_mapped; do
        rc=0; out=$dir/mem_shadow-$dirty-$mode
        to 300 "${cenv[@]}" WDB_TEST_B_EXEC=full WDB_DIRTY="$dirty" "$ms" "$out.log" noncoherent "$mode" >"$out.txt" 2>&1 || rc=$?
        grep -E '^(FAIL|MEM_SHADOW_RESULT)' "$out.txt" | cut -c1-250 || true
        [ "$rc" -eq 0 ] || bad "$label: mem_shadow $mode (WDB_DIRTY=$dirty) exited $rc"
        res=$(grep -m1 '^MEM_SHADOW_RESULT ' "$out.txt" || true)
        be=$(field "$res" backend)
        notes="$notes $mode[$dirty->${be:-?}]=$([ "$rc" -eq 0 ] && echo ok || echo FAIL)"
        [ "$mode" = dirty_init ] && notes="$notes(init_zero_us_max=$(field "$res" init_zero_us_max))"
      done
    done
    gh_note=$notes
  }

  mirror_twin_diff() {  # 5.11 / 5.12
    local dirty=$1 label=mirror-wb-$1 d n a db
    # every scenario must pass except hostmem, which skips by design: noncoherent leaves no host-visible coherent type (as in 5.10)
    smoke_run "$label" "${must_pass/hostmem/}" "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached,noncoherent WDB_DIRTY="$dirty" --
    grep -qE '^SMOKE scenario=hostmem result=skip reason="[^"]*coherent' "$logs/$label/stdout.txt" || bad "$label: hostmem did not skip with a coherent-memory reason"
    assert_mirror "$label" full
    local note=$sub_note
    d=$logs/$label
    grep -qE "MIRROR_DIRTY backend=$dirty " "$d"/layer-*.log 2>/dev/null || bad "$label: the $dirty backend was not used"
    db=$(total_field "$label" diff_bytes)
    [ "$db" -gt 0 ] || bad "$label: diff_bytes=0 (nothing was written back)"
    a=$(cat "$d"/layer-*.log 2>/dev/null | grep 'MIRROR_ASSERT' | grep -vc "$allowed_assert" || true)
    # ruling 60 (U3): a shadowed allocation the GPU writes is reclassified (MIRROR_SHADOW_GPU_READBACK, WARN) instead of the assertion
    n=$(cat "$d"/layer-*.log 2>/dev/null | grep -cE "$allowed_assert|MIRROR_SHADOW_GPU_READBACK .*reclassified=1" || true)
    [ "$a" -eq 0 ] || { grep -h 'MIRROR_ASSERT' "$d"/layer-*.log | grep -v "$allowed_assert" | head -5 | cut -c1-250; bad "$label: $a MIRROR_ASSERT line(s)"; }
    # GPU-write detector: the scenarios' copies into reclassified memory are seen, and storage descriptors are classified by the
    # reflected NonWritable decoration (wdb_smoke has both a read-only and a written storage buffer).
    local gw ro uav
    gw=$(rec_total "$label" MIRROR_SHADOW_GPU_WRITE_TOTAL total)
    ro=$(rec_total "$label" MIRROR_SHADOW_GPU_WRITE_TOTAL storage_binds_ro)
    uav=$(rec_total "$label" MIRROR_SHADOW_GPU_WRITE_TOTAL uav_binds)
    [ "$gw" -gt 0 ] || bad "$label: shadow_gpu_writes=0 (the GPU-write detector saw no write)"
    [ "$n" -gt 0 ] || bad "$label: no MIRROR_SHADOW_GPU_READBACK (or MIRROR_ASSERT shadow_gpu_write) reclassified=1 line"
    [ "$ro" -gt 0 ] || bad "$label: storage_binds_ro=0 (no read-only storage descriptor was recognised)"
    [ "$uav" -gt 0 ] || bad "$label: uav_binds=0 (no written storage descriptor was recognised)"
    grep -q 'MIRROR_REFLECT ' "$d"/layer-*.log 2>/dev/null || bad "$label: no MIRROR_REFLECT line"
    gh_note=""
    if [ "$dirty" = fullcopy ]; then mem_shadow_wb "$label" fullcopy; else mem_shadow_wb "$label" diff auto; fi
    storage_late_run "$logs/$label-storage-late" full noncoherent
    sub_note="diff_bytes=$db wb_full_passes=$(total_field "$label" wb_full_passes) shadow_gpu_writes=$gw gpu_write_asserts=$n storage_binds_ro=$ro uav_binds=$uav;$gh_note; $sl_note; $note"
  }

  mirror_refuse() {  # 5.13
    smoke_run mirror-refuse all "${menv[@]}" WDB_TEST_B_EXEC=full WDB_TEST_MEM=refuse,shadow_cached --
    assert_mirror mirror-refuse full
    local rf sh; rf=$(mem_total mirror-refuse refused_allocs); sh=$(mem_total mirror-refuse shadow_allocs)
    [ "$rf" -gt 0 ] || bad "refuse: refused_allocs=0"
    [ "$sh" -eq 0 ] || bad "refuse: shadow_allocs=$sh with every upload type refused"
    grep -q 'MIRROR_MEM_REFUSE .*reason=test_refuse' "$logs"/mirror-refuse/layer-*.log 2>/dev/null || bad "refuse: no MIRROR_MEM_REFUSE reason=test_refuse line"
    sub_note="refused_allocs=$rf shadow_allocs=$sh; $sub_note"
  }

  step5() {
    run_sub 5.1 "mirror, b_exec=full (+ windowed)" mirror_exec full
    run_sub 5.2 "mirror, b_exec=record_only (+ windowed)" mirror_exec record_only
    run_sub 5.3 "mirror + validation layer" mirror_vvl
    run_sub 5.4 "mirror, vkcube --c 300" mirror_vkcube
    run_sub 5.5 "mirror, B stall -> degrade within 10 s" mirror_stall
    run_sub 5.6 "mirror, bogus WDB_GPU_B -> pass-through" mirror_bogus_b
    run_sub 5.7 "mirror, WDB_VERIFY=1 (non-fatal)" mirror_verify
    run_sub 5.8 "mirror, record_only + WDB_TEST_MEM=shadow" mirror_shadow_forced
    run_sub 5.9 "mirror, record_only maps A directly" mirror_direct
    run_sub 5.10 "mirror, no coherent type -> hostmem skips" mirror_no_coherent
    run_sub 5.11 "mirror, twin-diff write-back, WDB_DIRTY=fullcopy" mirror_twin_diff fullcopy
    run_sub 5.12 "mirror, twin-diff write-back, WDB_DIRTY=diff" mirror_twin_diff diff
    run_sub 5.13 "mirror, WDB_TEST_MEM=refuse: nothing shadowed" mirror_refuse
    run_sub 5.14 "mirror, B stall -> degrade, ${WDB_DEGRADE_LOOPS:-40} runs, no crash" mirror_stall_loop degrade "${WDB_DEGRADE_LOOPS:-40}"
    run_sub 5.15 "mirror, B stall -> lost, $(( (${WDB_DEGRADE_LOOPS:-40} + 3) / 4 )) runs, no crash" mirror_stall_loop lost $(( (${WDB_DEGRADE_LOOPS:-40} + 3) / 4 ))
    run_sub 5.16 "chaos, one device -> chaos_no_b, app runs" mirror_chaos
    run_sub 5.17 "chaos, conflict / isolation / off" mirror_chaos_conflicts
    run_sub 5.18 "chaos, report collector on lavapipe" mirror_chaos_collect
    run_sub 5.19 "mirror, B abandoned at teardown, ${WDB_ABANDON_LOOPS:-12} runs, clean exit" mirror_abandon_loop mirror-abandon "${WDB_ABANDON_LOOPS:-12}" "${menv[@]}" WDB_TEST_B_EXEC=full
    run_sub 5.20 "mirror, WDB_LIVE off mid-run -> B degraded (live_off)" mirror_live_off
    run_sub 5.21 "mirror and afr: an apiVersion 1.0 instance without extensions (REALAPPS D1)" mirror_api10
    run_sub 5.22 "mirror: sparse residency image + buffer, binds on both devices; record_only; WDB_SPARSE=hide (ruling 61)" mirror_sparse
  }

  # ---- step 6: the two-device ICD (--twin) ------------------------------------------------------------------------
  tenv=(WDB_ENABLE=1 WDB_MODE=mirror)
  twin_exec() {  # 6.1 / 6.2: <b_exec expected> [ENV=VAL...]
    local ex=$1 label=twin-$1; shift
    smoke_run "$label" all "${tenv[@]}" WDB_MIRROR_STRICT=1 "$@" --
    assert_mirror "$label" "$ex"
    local note=$sub_note
    windowed_run "$label-windowed" "${tenv[@]}" WDB_MIRROR_STRICT=1 "$@"
    assert_mirror "$label-windowed" "$ex"
    assert_present_drops "$label-windowed"
    sub_note="$note; windowed: $sub_note"
  }
  twin_vvl() {  # 6.3
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
      [ "$vvl_required" -eq 1 ] && bad "vulkan-validationlayers is not installed in the image"
      sub_note="validation layer not installed"; return 0
    fi
    smoke_run twin-vvl all "${tenv[@]}" VK_INSTANCE_LAYERS=$vvl --
    assert_vvl_loaded twin-vvl
    assert_mirror twin-vvl full
  }
  twin_copy() {  # T.1
    local lvp copy=/tmp/wdb_twin_lvp_b.so
    lvp=$(find /usr/lib -name 'libvulkan_lvp.so' 2>/dev/null | head -1)
    [ -n "$lvp" ] || { bad "libvulkan_lvp.so not found"; return 0; }
    cp "$lvp" "$copy"
    smoke_run twin-copy all "${tenv[@]}" WDB_MIRROR_STRICT=1 WDBTWIN_LVP_B="$copy" --
    assert_mirror twin-copy full
    sub_note="B in $copy; $sub_note"
  }
  twin_swap() {  # T.2: neither the loader's sort nor Mesa's device-select layer may reorder (critique 10)
    twin_sel="0:1"; twin_bdf="0000:01:00.0"
    smoke_run twin-swap all "${tenv[@]}" WDB_MIRROR_STRICT=1 WDBTWIN_SWAP=1 VK_LOADER_DISABLE_SELECT=1 NODEVICE_SELECT=1 --
    assert_mirror twin-swap full
    twin_sel="0:1"; twin_bdf="0000:02:00.0"
    local f n=0
    for f in "$logs"/twin-swap/layer-*.log; do
      grep -q 'MIRROR_ICD path=' "$f" || continue
      n=$((n + 1))
      grep -qE 'MIRROR_ICD_DIAG ids side=A .*deviceUUID=[0-9a-f]{28}5431 ' "$f" || bad "twin-swap: ${f##*/}: A's deviceUUID does not end in 'T1'"
    done
    [ "$n" -ge 1 ] || bad "twin-swap: no layer log brought B up"
    grep -q '^DIAG device name=".*\[twin 1\]"' "$logs/twin-swap/stdout.txt" || bad "twin-swap: the application's device is not twin 1 ($(grep -m1 '^DIAG device name=' "$logs/twin-swap/stdout.txt"))"
  }
  twin_one() {  # T.3
    local dir=$logs/twin-one rc=0; mkdir -p "$dir"
    say "twin-one: WDBTWIN_COUNT=1"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${tenv[@]}" WDBTWIN_COUNT=1 "$smoke" --out "$dir" --timeout 240 >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    summary_files+=("$dir/stdout.txt")
    assert_smoke twin-one "$dir/stdout.txt" "$rc"
    grep -q 'MIRROR_FALLBACK action=pass_through reason=.*no_second_device' "$dir"/layer-*.log 2>/dev/null \
      || bad "twin-one: no MIRROR_FALLBACK action=pass_through with no_second_device ($(grep -ohE 'MIRROR_FALLBACK .{0,120}' "$dir"/layer-*.log 2>/dev/null | head -1))"
    if grep -q 'MIRROR_TOPOLOGY ' "$dir"/layer-*.log 2>/dev/null; then bad "twin-one: mirror engaged with one device"; fi
    sub_note=$(grep -ohE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$dir"/layer-*.log 2>/dev/null | head -1)
  }
  twin_gpu_b() {  # T.4
    smoke_run twin-gpu-b "compute fences" "${tenv[@]}" WDB_GPU_B=0000:02:00.0 -- --scenario compute,fences
    assert_mirror twin-gpu-b full
    grep -q 'MIRROR_ICD_DIAG icd .* b_how=bdf ' "$logs"/twin-gpu-b/layer-*.log 2>/dev/null || bad "twin-gpu-b: no b_how=bdf"
  }
  twin_isolate() {  # T.5
    smoke_run twin-isolate "compute fences" "${tenv[@]}" WDB_TEST_ISOLATE=got -- --scenario compute,fences
    assert_mirror twin-isolate full
    grep -q 'MIRROR_ISOLATE mode=got result=noop reason=two_card' "$logs"/twin-isolate/layer-*.log 2>/dev/null || bad "twin-isolate: no MIRROR_ISOLATE result=noop reason=two_card"
  }
  # T.6 / T.7: <label> <reason regex> [ENV=VAL...]: every scenario passes under the degrade policy, B degrades in at least one
  # process, never MIRROR_B_LOST, and no B call after the degrade.
  twin_fault() {
    local label=$1 why=$2 f last n=0 deg=0; shift 2
    smoke_run "$label" all "${tenv[@]}" WDB_B_FAIL=degrade "$@" --
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      twin_check "$label" "$f"
      if grep -q 'MIRROR_B_LOST ' "$f"; then bad "$label: MIRROR_B_LOST in ${f##*/} under WDB_B_FAIL=degrade"; fi
      if grep -q 'MIRROR_B_DEGRADED ' "$f"; then
        deg=$((deg + 1))
        grep -qE "MIRROR_B_DEGRADED reason=$why" "$f" || bad "$label: ${f##*/}: $(grep -m1 -oE 'MIRROR_B_DEGRADED reason=[^ ]+' "$f"), expected reason=$why"
      fi
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -n "$last" ] || continue
      n=$((n + 1))
      case " $last " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: ${f##*/}: final MIRROR_STATS lacks b_calls_after_degrade=0" ;; esac
    done
    [ "$deg" -ge 1 ] || bad "$label: no process degraded B"
    sub_note="processes=$n degraded=$deg $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$logs/$label"/layer-*.log 2>/dev/null | sort | uniq -c | tr -s ' ' | tr '\n' ';')"
    if grep -q 'MIRROR_B_ABANDONED' "$logs/$label"/layer-*.log 2>/dev/null; then sub_note="$sub_note abandoned_at_teardown=$(grep -l 'MIRROR_B_ABANDONED' "$logs/$label"/layer-*.log | wc -l)"; fi
  }
  # Chaos exec (docs/CHAOS_EXEC.md 5.1.2): twin 1 as a different card (WDBTWIN_HETERO). H.1-H.7 are the spec's T.8, T.9, T.9b, T.10,
  # T.12, T.13 and T.14 (renamed: T.8 is the abandon loop above).
  henv=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_CHAOS=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:02:00.0 WDBTWIN_HETERO=1)
  # hetero_case <label> <scenarios|all> <degrade reason regex|none> [ENV=VAL...]: every scenario passes; each process that brought B
  # up shows the pair (policy=exec, the maps, TwoCard hetero=1 pair_driver=same); degrades only with the given reason; no B call after one.
  hetero_case() {
    local label=$1 scen=$2 why=$3 f last n=0 deg=0 exec=0; shift 3
    # --no-bda (het_bda=0, the default): wdb_smoke does not enable bufferDeviceAddress, so B executes (H11 gives an application that
    # enables it a record-only B unless the pair replays addresses, which lavapipe cannot: H.1b)
    local sargs=(); [ "${het_bda:-0}" = 1 ] || sargs=(--no-bda)
    if [ "$scen" = all ]; then smoke_run "$label" all "${henv[@]}" "$@" -- "${sargs[@]}"; else smoke_run "$label" "${scen//,/ }" "${henv[@]}" "$@" -- --scenario "$scen" "${sargs[@]}"; fi
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      n=$((n + 1))
      grep -q 'MIRROR_CHAOS a=.* policy=exec .*b_icd=same' "$f" || bad "$label: ${f##*/}: no MIRROR_CHAOS policy=exec b_icd=same"
      grep -q 'MIRROR_TOPOLOGY topology=TwoCard .* hetero=1 .*pair_driver=same b_icd=same' "$f" || bad "$label: ${f##*/}: no MIRROR_TOPOLOGY TwoCard hetero=1 pair_driver=same"
      if grep -q 'MIRROR_B_LOST ' "$f"; then bad "$label: MIRROR_B_LOST in ${f##*/} (hetero always degrades)"; fi
      if grep -q 'MIRROR_B_DEGRADED ' "$f"; then
        deg=$((deg + 1))
        [ "$why" != none ] || bad "$label: ${f##*/}: $(grep -m1 -oE 'MIRROR_B_DEGRADED reason=[^ ]+ what=[^ ]+' "$f") (none expected)"
        [ "$why" = none ] || grep -qE "MIRROR_B_DEGRADED reason=$why" "$f" || bad "$label: ${f##*/}: $(grep -m1 -oE 'MIRROR_B_DEGRADED reason=[^ ]+' "$f"), expected reason=$why"
      fi
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ -n "$last" ] || continue
      case " $last " in *" b_calls_after_degrade=0 "*) ;; *) bad "$label: ${f##*/}: final MIRROR_STATS lacks b_calls_after_degrade=0" ;; esac
      [ "$(field "$last" b_submits)" -gt "$(field "$last" b_submits_sync_only)" ] 2>/dev/null && exec=$((exec + 1))
    done
    [ "$n" -ge 1 ] || bad "$label: no process brought B up"
    if [ "$why" != none ]; then [ "$deg" -ge 1 ] || bad "$label: no process degraded B (expected reason=$why)"; fi
    het_exec=$exec
    sub_note="processes=$n b_executed=$exec degraded=$deg $(grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$logs/$label"/layer-*.log 2>/dev/null | sort | uniq -c | tr -s ' ' | tr '\n' ';')"
  }
  hetero_all() {  # H.1 (spec T.8)
    hetero_case het-all all none
    [ "${het_exec:-0}" -ge 1 ] || bad "het-all: no process executed command buffers on B (b_submits > b_submits_sync_only)"
    local f; f=$(grep -l 'MIRROR_CHAOS_MAP memtype' "$logs"/het-all/layer-*.log 2>/dev/null | head -1)
    [ -n "$f" ] || { bad "het-all: no MIRROR_CHAOS_MAP lines"; return 0; }
    grep -qE 'MIRROR_CHAOS_MAP memtype a=0 .* b=1 .* how=equal' "$f" || bad "het-all: memtype a=0 does not map to b=1 equal"
    grep -qE 'MIRROR_CHAOS_MAP queue a_family=0 .* b_family=1 ' "$f" || bad "het-all: queue a_family=0 does not map to b_family=1"
    grep -h 'MIRROR_B_DEGRADED' "$logs"/het-all/layer-*.log 2>/dev/null | cut -c1-200 || true
    # the application's view: the intersection (vulkaninfo under the layer)
    local out=$logs/het-all/vulkaninfo.txt
    to 120 "${cenv[@]}" WDB_LOG_DIR="$logs/het-all" "${henv[@]}" vulkaninfo >"$out" 2>&1 || bad "het-all: vulkaninfo under the layer failed"
    if grep -q 'VK_EXT_custom_border_color' "$out"; then bad "het-all: the application sees VK_EXT_custom_border_color (twin 1 lacks it)"; fi
    local lvp shown
    lvp=$(to 60 env -i "PATH=$PATH" HOME="$HOME" vulkaninfo 2>/dev/null | grep -m1 -E '^\s*minUniformBufferOffsetAlignment' | grep -oE '0x[0-9a-f]+' || true)
    shown=$(grep -m1 -E '^\s*minUniformBufferOffsetAlignment' "$out" | grep -oE '0x[0-9a-f]+' || true)
    [ -n "$lvp" ] && [ -n "$shown" ] && [ $((shown)) -eq $((lvp * 4)) ] || bad "het-all: minUniformBufferOffsetAlignment shown=$shown, lavapipe=$lvp (expected 4x)"
    sub_note="$sub_note minUniformBufferOffsetAlignment=$shown (lavapipe $lvp)"
  }
  # ---- T.9-T.12: BDA address replay on the twin's separate address spaces (WDBTWIN_ADDR=1) ----------------------------
  # twin_addr <label> <k> <key>: <key> of the last "WDBTWIN_ADDR twin=<k>" line (the twin ICD's stderr, one per vkDestroyDevice).
  twin_addr() { field "$(grep -h "^WDBTWIN_ADDR twin=$2 " "$logs/$1/stderr.txt" 2>/dev/null | tail -1)" "$3"; }
  # replay_check <label> <b_exec> <topology replay result> <paired: 0|+> <refused: n|+>: the layer log of the scenario's process
  # (B brought up and A submitted: wdb_smoke's diagnostics process allocates nothing).
  replay_check() {
    local label=$1 ex=$2 rr=$3 paired=$4 refused=$5 f last n=0 dc tp
    for f in "$logs/$label"/layer-*.log; do
      [ -f "$f" ] || continue
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
      [ "$(field "$last" a_submits)" -gt 0 ] 2>/dev/null || continue
      n=$((n + 1))
      dc=$(grep -m1 'MIRROR_DEVICE_CREATE ' "$f" || true); tp=$(grep -m1 'MIRROR_TOPOLOGY ' "$f" || true)
      [ "$(field "$dc" bda_replay)" = 1 ] || bad "$label: ${f##*/}: MIRROR_DEVICE_CREATE bda_replay=$(field "$dc" bda_replay), expected 1"
      [ "$(field "$tp" topology)" = TwoCard ] || bad "$label: ${f##*/}: topology=$(field "$tp" topology)"
      case "$(field "$tp" replay)" in "$rr"/*) ;; *) bad "$label: ${f##*/}: MIRROR_TOPOLOGY replay=$(field "$tp" replay), expected $rr" ;; esac
      [ "$(field "$last" b_exec)" = "$ex" ] || bad "$label: ${f##*/}: final b_exec=$(field "$last" b_exec), expected $ex"
      [ "$(field "$last" b_state)" = healthy ] || bad "$label: ${f##*/}: final b_state=$(field "$last" b_state)"
      if [ "$paired" = 0 ]; then [ "$(field "$last" bda_replay_paired)" = 0 ] || bad "$label: ${f##*/}: bda_replay_paired=$(field "$last" bda_replay_paired), expected 0"
      else [ "${paired}" = + ] && [ "$(field "$last" bda_replay_paired)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: bda_replay_paired=$(field "$last" bda_replay_paired), expected > 0"; fi
      if [ "$refused" = + ]; then [ "$(field "$last" bda_replay_refused)" -gt 0 ] 2>/dev/null || bad "$label: ${f##*/}: bda_replay_refused=$(field "$last" bda_replay_refused), expected > 0"
      else [ "$(field "$last" bda_replay_refused)" = "$refused" ] || bad "$label: ${f##*/}: bda_replay_refused=$(field "$last" bda_replay_refused), expected $refused"; fi
      [ "$(field "$last" bda_replay_oom)" = 0 ] || bad "$label: ${f##*/}: bda_replay_oom=$(field "$last" bda_replay_oom)"
      sub_note="replay=$(field "$tp" replay) b_exec=$(field "$last" b_exec) paired=$(field "$last" bda_replay_paired) refused=$(field "$last" bda_replay_refused)"
    done
    [ "$n" -ge 1 ] || bad "$label: no layer log brought B up and submitted"
    sub_note="$sub_note twin1: placed=$(twin_addr "$label" 1 placed) refused=$(twin_addr "$label" 1 refused) resolved=$(twin_addr "$label" 1 resolved) unresolved=$(twin_addr "$label" 1 unresolved)"
  }
  aenv=("${tenv[@]}" WDB_MIRROR_STRICT=1 WDBTWIN_ADDR=1 WDB_SMOKE_BDA_PUSH_ONLY=1)
  twin_replay() {  # T.9
    smoke_run twin-replay bda "${aenv[@]}" WDB_VERIFY=1 -- --scenario bda
    grep -q '^bda: push-constant addresses only' "$logs/twin-replay/stdout.txt" || bad "twin-replay: WDB_SMOKE_BDA_PUSH_ONLY not seen by wdb_smoke"
    assert_mirror twin-replay full
    replay_check twin-replay full yes + 0
    local f last
    for f in "$logs"/twin-replay/layer-*.log; do
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
      [ "$(field "$last" a_submits)" -gt 0 ] 2>/dev/null || continue
      [ "$(field "$last" verify_mismatch)" = 0 ] || bad "twin-replay: verify_mismatch=$(field "$last" verify_mismatch)"
      [ "$(field "$last" verify)" = 1 ] || bad "twin-replay: WDB_VERIFY not on (verify=$(field "$last" verify))"
      if grep -q 'MIRROR_ASSERT BDA replay refused' "$f"; then bad "twin-replay: a replay was refused"; fi
    done
    [ "$(twin_addr twin-replay 1 placed)" -gt 0 ] 2>/dev/null || bad "twin-replay: twin 1 placed nothing at A's addresses"
    [ "$(twin_addr twin-replay 1 refused)" = 0 ] || bad "twin-replay: twin 1 refused=$(twin_addr twin-replay 1 refused)"
    [ "$(twin_addr twin-replay 1 resolved)" -gt 0 ] 2>/dev/null || bad "twin-replay: B's push constants named none of B's buffers"
    [ "$(twin_addr twin-replay 1 unresolved)" = 0 ] || bad "twin-replay: B was handed $(twin_addr twin-replay 1 unresolved) address(es) it does not hold"
  }
  twin_replay_nth() {  # T.10
    smoke_run twin-replay-nth bda "${aenv[@]}" WDBTWIN_REPLAY_REFUSE_NTH=3 -- --scenario bda
    replay_check twin-replay-nth record_only yes + 1
    [ "$(grep -h 'MIRROR_ASSERT BDA replay refused on B' "$logs"/twin-replay-nth/layer-*.log 2>/dev/null | wc -l)" -eq 1 ] \
      || bad "twin-replay-nth: expected one MIRROR_ASSERT BDA replay refused line"
    [ "$(twin_addr twin-replay-nth 1 refused)" = 1 ] || bad "twin-replay-nth: twin 1 refused=$(twin_addr twin-replay-nth 1 refused), expected 1"
  }
  twin_replay_class() {  # T.11
    smoke_run twin-replay-class bda "${aenv[@]}" WDBTWIN_REPLAY_REFUSE_TYPES=1 -- --scenario bda
    replay_check twin-replay-class record_only no 0 +
    grep -q 'MIRROR_ASSERT BDA replay refused on B' "$logs"/twin-replay-class/layer-*.log 2>/dev/null || bad "twin-replay-class: no MIRROR_ASSERT BDA replay refused line"
    [ "$(twin_addr twin-replay-class 1 placed)" = 0 ] || bad "twin-replay-class: twin 1 placed=$(twin_addr twin-replay-class 1 placed), expected 0"
  }
  twin_bda_capture() {  # T.12
    smoke_run twin-bda-capture bda_capture "${aenv[@]}" WDB_SMOKE_CAPTURE_REPLAY=1 -- --scenario bda_capture
    grep -q '^BDA_CAPTURE ' "$logs/twin-bda-capture/stdout.txt" || bad "twin-bda-capture: no BDA_CAPTURE line"
    replay_check twin-bda-capture full yes + 0
    [ "$(twin_addr twin-bda-capture 1 placed)" -ge 3 ] 2>/dev/null || bad "twin-bda-capture: twin 1 placed=$(twin_addr twin-bda-capture 1 placed), expected >= 3 (probe, pairing, the application's replay)"
    [ "$(twin_addr twin-bda-capture 1 refused)" = 0 ] || bad "twin-bda-capture: twin 1 refused=$(twin_addr twin-bda-capture 1 refused)"
  }
  # I.1-I.6: the two-card day's machine (two identical cards: one name, one ID, discrete; only the PCI address and the deviceUUID
  # differ: WDBTWIN_IDENTICAL=1), the ordinary path (no WDB_TEST_CHAOS, no WDB_GPU_B unless said). No sysfs card in the container,
  # so ruling 38 falls to the lowest PCI address among the discrete devices, whatever the enumeration order.
  # ident_run <label> <A bdf> <B bdf> <how> [ENV=VAL...]: wdb_smoke compute,fences mirrors with B executing; every process that
  # brought B up chose A and B as given (MIRROR_GPU_SELECT how=<how> bdf=<A>, MIRROR_ICD b_bdf=<B> match=ok, A's and B's deviceUUIDs
  # differ, MIRROR_TOPOLOGY TwoCard); first_discrete WARNs (several discrete GPUs, no WDB_GPU_A), the others do not.
  ident_run() {
    local label=$1 abdf=$2 bbdf=$3 how=$4 f n=0 l ua ub; shift 4
    local save_sel=$twin_sel save_bdf=$twin_bdf
    # B's index in the layer's private instance (it sees both twins; WDBTWIN_SWAP lists twin 1 first there too)
    local k=1; [ "$bbdf" = 0000:01:00.0 ] && k=0
    [ "${ident_swap:-0}" = 1 ] && k=$((1 - k))
    twin_sel="0:$k"
    twin_bdf=$bbdf
    smoke_run "$label" "compute fences" "${tenv[@]}" WDB_MIRROR_STRICT=1 WDBTWIN_IDENTICAL=1 "$@" -- --scenario compute,fences
    assert_mirror "$label" full
    twin_sel=$save_sel; twin_bdf=$save_bdf
    for f in "$logs/$label"/layer-*.log; do
      grep -q 'MIRROR_ICD path=' "$f" || continue
      n=$((n + 1))
      l=$(grep -m1 'MIRROR_GPU_SELECT ' "$f" || true)
      case "$l" in *"MIRROR_GPU_SELECT how=$how "*" bdf=$abdf "*" type=discrete "*) ;; *) bad "$label: ${f##*/}: '$(printf '%s' "$l" | grep -oE 'MIRROR_GPU_SELECT .*' | cut -c1-200)', expected how=$how bdf=$abdf type=discrete" ;; esac
      if [ "$how" = first_discrete ]; then
        case "$l" in *" WARN "*"set WDB_GPU_A to choose"*) ;; *) bad "$label: ${f##*/}: two discrete cards and no WDB_GPU_A but no WARN" ;; esac
      else
        case "$l" in *" WARN "*) bad "$label: ${f##*/}: MIRROR_GPU_SELECT WARNs with how=$how" ;; esac
      fi
      ua=$(grep -m1 -oE 'MIRROR_ICD_DIAG ids side=A .*deviceUUID=[0-9a-f]+' "$f" | grep -oE '[0-9a-f]+$' || true)
      ub=$(grep -m1 -oE 'MIRROR_ICD_DIAG ids side=B .*deviceUUID=[0-9a-f]+' "$f" | grep -oE '[0-9a-f]+$' || true)
      [ -n "$ua" ] && [ -n "$ub" ] && [ "$ua" != "$ub" ] || bad "$label: ${f##*/}: deviceUUID A=${ua:--} B=${ub:--} (expected two, distinct)"
      grep -q 'MIRROR_ICD_DIAG icd .* b_how=rule \|MIRROR_ICD_DIAG icd .* b_how=bdf ' "$f" || bad "$label: ${f##*/}: no b_how=rule|bdf"
    done
    [ "$n" -ge 1 ] || bad "$label: no process brought B up"
    # The application's device is A: one name for both, so by the device the smoke test printed against A's UUID tail.
    sub_note="processes=$n $(grep -m1 -ohE 'MIRROR_GPU_SELECT how=[^ ]+ a=[0-9]+ bdf=[^ ]+' "$logs/$label"/layer-*.log 2>/dev/null) b_bdf=$bbdf"
  }
  ident_names() {  # I.0: what the application and vulkaninfo see: two devices, one name, two UUIDs, both discrete
    local out=$logs/ident-vulkaninfo.txt names uuids disc
    to 120 env -i "PATH=$PATH" "HOME=$HOME" "VK_ICD_FILENAMES=$twin_json" WDBTWIN_IDENTICAL=1 vulkaninfo --summary >"$out" 2>&1 || bad "vulkaninfo on the identical twin failed"
    names=$(grep -E 'deviceName += ' "$out" | sed 's/.*= *//' | sort -u | grep -c . || true)
    uuids=$(grep -E 'deviceUUID += ' "$out" | sort -u | grep -c . || true)
    disc=$(grep -cE 'deviceType += .*DISCRETE_GPU' "$out" || true)
    [ "$names" -eq 1 ] || bad "identical twin: $names distinct device names, expected 1"
    [ "$uuids" -eq 2 ] || bad "identical twin: $uuids distinct deviceUUIDs, expected 2"
    [ "$disc" -eq 2 ] || bad "identical twin: $disc discrete devices, expected 2"
    sub_note="names=$names uuids=$uuids discrete=$disc"
  }
  ident_self() {  # I.6: WDB_GPU_B names A itself: refused with a clear line, every scenario passes on A
    local dir=$logs/ident-self rc=0; mkdir -p "$dir"
    say "ident-self: WDB_GPU_B = A"
    to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${tenv[@]}" WDBTWIN_IDENTICAL=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:01:00.0 "$smoke" --out "$dir" --timeout 240 --scenario compute,fences \
      >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    summary_files+=("$dir/stdout.txt")
    assert_smoke ident-self "$dir/stdout.txt" "$rc" compute fences
    grep -q 'MIRROR_FALLBACK action=pass_through reason=bring_up:no_second_device WDB_GPU_B=0000:01:00.0 names device A itself' "$dir"/layer-*.log 2>/dev/null \
      || bad "ident-self: no MIRROR_FALLBACK ... names device A itself ($(grep -ohE 'MIRROR_FALLBACK .{0,160}' "$dir"/layer-*.log 2>/dev/null | head -1))"
    if grep -q 'MIRROR_TOPOLOGY ' "$dir"/layer-*.log 2>/dev/null; then bad "ident-self: mirror engaged with A as B"; fi
    sub_note=$(grep -ohE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$dir"/layer-*.log 2>/dev/null | head -1)
  }

  step6() {
    if [ "$twin" -ne 1 ]; then echo "step 6 needs --twin"; return 0; fi
    run_sub I.0 "identical twin: one name, two UUIDs, both discrete" ident_names
    run_sub I.1 "identical twin, loader order: A = lowest address, B = the other" ident_run ident-default 0000:01:00.0 0000:02:00.0 first_discrete
    ident_swap=1 run_sub I.2 "identical twin, reversed order: A still the lowest address" ident_run ident-swap 0000:01:00.0 0000:02:00.0 first_discrete WDBTWIN_SWAP=1 VK_LOADER_DISABLE_SELECT=1 NODEVICE_SELECT=1
    run_sub I.3 "identical twin, WDB_GPU_A = the higher address (the card without the monitor): B = the other" ident_run ident-knob 0000:02:00.0 0000:01:00.0 knob WDB_GPU_A=0000:02:00.0
    run_sub I.4 "identical twin, the application's instance hides the lower card: A = the one it sees, B = the hidden one" ident_run ident-hide0 0000:02:00.0 0000:01:00.0 only_discrete WDBTWIN_APP_HIDE=0
    run_sub I.5 "identical twin, the application's instance hides the higher card" ident_run ident-hide1 0000:01:00.0 0000:02:00.0 only_discrete WDBTWIN_APP_HIDE=1
    run_sub I.6 "identical twin, WDB_GPU_B names A: refused" ident_self
    run_sub H.1 "twin hetero (chaos exec): wdb_smoke all, maps, intersection" hetero_all
    run_sub H.1b "twin hetero, the application enables bufferDeviceAddress -> record_only (H11)" hetero_bda
    run_sub H.2 "twin hetero, no image type on B -> chaos_reqs_unmapped" hetero_case het-noimg compute,render_dynamic chaos_reqs_unmapped WDBTWIN_HETERO_NOIMG=1
    run_sub H.3 "twin hetero, B's descriptor pool full -> chaos_b_error" hetero_case het-descsets compute,render_dynamic chaos_b_error WDBTWIN_FAIL_DESCSETS=1
    run_sub H.4 "twin hetero, B budget 1 MiB -> chaos_b_budget" hetero_case het-budget compute,hostmem chaos_b_budget WDB_TEST_CHAOS_B_MAX_MB=1
    run_sub H.5 "twin hetero, B lost from its 20th submit" hetero_case het-lose compute,fences,timeline 'chaos_[a-z_]+' WDBTWIN_LOSE_AFTER=20
    run_sub H.6 "twin hetero, B hangs from its 20th submit" hetero_case het-hang compute,fences,timeline 'chaos_[a-z_]*timeout' WDBTWIN_HANG_AFTER=20 WDB_WAIT_LIMIT_MS=2000
    run_sub H.7 "twin hetero, B abandoned at teardown (now / hold)" hetero_abandon
    run_sub H.8 "twin hetero, WDB_TEST_MEM=hostptr + WDB_VERIFY: the host rung on the pair" hetero_hostptr
    run_sub 6.1 "twin, b_exec by topology (+ windowed)" twin_exec full
    run_sub 6.2 "twin, b_exec=record_only (+ windowed)" twin_exec record_only WDB_TEST_B_EXEC=record_only
    run_sub 6.3 "twin + validation layer" twin_vvl
    run_sub T.1 "twin, B in a second lavapipe copy" twin_copy
    run_sub T.2 "twin, WDBTWIN_SWAP=1: A is twin 1" twin_swap
    run_sub T.3 "twin, WDBTWIN_COUNT=1: no second device" twin_one
    run_sub T.4 "twin, WDB_GPU_B by PCI address" twin_gpu_b
    run_sub T.5 "twin, WDB_TEST_ISOLATE=got: two-card no-op" twin_isolate
    run_sub T.6 "twin, B lost from its 20th submit -> degrade" twin_fault twin-lose '[a-z_]+' WDBTWIN_LOSE_AFTER=20
    run_sub T.7 "twin, B hangs from its 20th submit -> degrade" twin_fault twin-hang '[a-z_]*timeout' WDBTWIN_HANG_AFTER=20 WDB_WAIT_LIMIT_MS=2000
    run_sub T.8 "twin, B abandoned at teardown, ${WDB_ABANDON_LOOPS:-12} runs, clean exit" mirror_abandon_loop twin-abandon "${WDB_ABANDON_LOOPS:-12}" "${tenv[@]}"
    run_sub T.9 "twin address spaces: bda, B executes through replay, verify" twin_replay
    run_sub T.10 "twin address spaces: the 3rd replay refused mid-run" twin_replay_nth
    run_sub T.11 "twin address spaces: a memory type refuses every replay" twin_replay_class
    run_sub T.12 "twin address spaces: the application's own capture/replay" twin_bda_capture
    run_sub T.15 "twin: sparse shown (A and B agree), binds on both devices, verify (ruling 61)" twin_sparse
    run_sub T.16 "twin: B's sparse properties differ -> sparse hidden, reason logged (ruling 61)" twin_sparse_diff
  }

  hetero_bda() {  # H.1b: H11 on a pair that cannot replay addresses
    het_bda=1 hetero_case het-bda compute,fences none
    local f n=0
    for f in "$logs"/het-bda/layer-*.log; do
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      grep -q 'MIRROR_TOPOLOGY .* app_bda=1 b_exec=record_only .*b_exec_reason=chaos_bda_unreplayed' "$f" || bad "het-bda: ${f##*/}: no app_bda=1 b_exec=record_only b_exec_reason=chaos_bda_unreplayed"
      n=$((n + 1))
    done
    [ "$n" -ge 1 ] || bad "het-bda: no process brought B up"
  }
  hetero_hostptr() {  # H.8 (spec T.11, stage 2): the host rungs on a pair (H7)
    # shadow_cached: lavapipe's only type is HOST_CACHED (readback class, never shared); the token makes it upload class
    hetero_case het-hostptr hostmem,upload_readback none WDB_VERIFY=1 WDB_TEST_MEM=hostptr,shadow_cached
    local f n=0 shared=0 mm=0
    for f in "$logs"/het-hostptr/layer-*.log; do
      grep -q 'MIRROR_TOPOLOGY ' "$f" || continue
      n=$((n + 1))
      grep -q 'MIRROR_ICD_DIAG probe name=hostptr result=yes/' "$f" || bad "het-hostptr: ${f##*/}: the hostptr probe did not say yes"
      grep -q 'MIRROR_MEM_INIT host_rung_ceiling=hostptr ' "$f" || bad "het-hostptr: ${f##*/}: host_rung_ceiling is not hostptr"
      if grep -q 'fell back to shadow' "$f"; then bad "het-hostptr: ${f##*/}: $(grep -m1 -o 'fell back to shadow.*' "$f")"; fi
      # VERIFY_MISMATCH kind=twin is not asserted: the same run on two identical twins without hetero shows it too (stage 2 A/B,
      # 2026-11-18: 2 lines in 3 runs without hetero, 3 with; lavapipe's reclassified HOST_CACHED type on the hostptr rung, pre-existing)
      mm=$((mm + $(grep -c 'VERIFY_MISMATCH ' "$f" || true)))
      [ "$(grep 'MIRROR_MEM why=destroy' "$f" | tail -1 | grep -oE 'shared_allocs=[0-9]+' | cut -d= -f2)" -gt 0 ] 2>/dev/null && shared=$((shared + 1))
    done
    [ "$n" -ge 1 ] || bad "het-hostptr: no process brought B up"
    [ "$shared" -ge 1 ] || bad "het-hostptr: no process made a shared (hostptr) allocation"
    sub_note="$sub_note shared_procs=$shared verify_mismatch_lines=$mm (not asserted: pre-existing without hetero)"
  }
  hetero_abandon() {  # H.7 (spec T.14)
    hetero_case het-abandon-now compute,fences none WDB_TEST_B_ABANDON=now
    local note=$sub_note
    hetero_case het-abandon-hold compute,fences 'chaos_[a-z_]*timeout' WDB_TEST_B_ABANDON=hold
    sub_note="now: $note; hold: $sub_note"
  }

  mkdir -p "$logs"
  rm -rf "$logs"/* 2>/dev/null || true
  step_ok=1
  build_all || { echo "BUILD FAILED"; exit 1; }
  install_manifest
  run_step 1 "unit tests + gen.py --check" step1
  run_step 2 "wdb_smoke without the layer" step2
  run_step 3 "wdb_smoke with the layer (WDB_MODE=recon)" step3
  run_step 4 "wdb_smoke under the Khronos validation layer" step4
  run_step 5 "mirror mode (WDB_TEST_SAME_DEVICE=1)" step5
  run_step 6 "mirror mode on the two-device ICD (--twin)" step6

  say "per-scenario results"
  for f in "${summary_files[@]}"; do
    printf '%s\n' "-- ${f#$logs/}"
    grep -E '^SMOKE scenario=' "$f" | sed 's/^SMOKE scenario=//' | cut -c1-200 || true
  done
  say "summary"
  printf '%-6s %-5s %-44s %s\n' STEP RESULT CHECK DETAIL
  local_row=""
  for local_row in "${rows[@]}"; do
    IFS='|' read -r r_id r_res r_title r_note <<<"$local_row"
    printf '%-6s %-5s %-44s %s\n' "$r_id" "$r_res" "$r_title" "$r_note"
  done
  case ",$steps," in *,5,*) ;; *) printf '%-6s %-5s %-44s %s\n' 5 SKIP "mirror mode" "--no-mirror" ;; esac
  if [ "$failed" -eq 0 ]; then echo "test-mirror-lavapipe: PASS"; exit 0; fi
  echo "test-mirror-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: build the (cached) image, then run this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-mirror-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-mirror-lavapipe:$sum

# Portable hard timeout for host-side commands (macOS has no timeout(1)).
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
    -h|--help) sed -n '2,71p' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-mirror-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-mirror-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-mirror-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && kill "$watcher" 2>/dev/null || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-mirror-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-mirror-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_LAVAPIPE_BUILD=$build_dir" -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" -e "WDB_BENCH_TWIN=${WDB_BENCH_TWIN:-0}" -e "WDB_DEGRADE_LOOPS=${WDB_DEGRADE_LOOPS:-40}" -e "WDB_DEGRADE_FRAMES=${WDB_DEGRADE_FRAMES:-20}" -e "WDB_ABANDON_LOOPS=${WDB_ABANDON_LOOPS:-12}" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-mirror-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
