#!/usr/bin/env bash
# WDB chaos kit: a MISMATCHED pair that executes (docs/CHAOS_EXEC.md 3.12.2, TWOCARD_RUNBOOK.md "Chaos exec: a mismatched pair").
# A test mode, not the product: device A is the discrete card, device B a different GPU (the CPU's integrated GPU), possibly on
# another vendor's driver. The steps are the H1 ladder: bring-up, mirror with B executing, host memory, present, AFR exec=both with
# verification, AFR exec=owner with a full-size handover, and the bda scenario. One command:
#   ./run_chaos.sh --machine owner|tester            presets: owner A=0000:01:00.0 (RTX 5080) B=0000:79:00.0 (iGPU, RADV);
#                                                  tester  A=0000:03:00.0 (RX 9070 XT) B=0000:74:00.0 (iGPU, RADV)
#   ./run_chaos.sh --gpu-a BDF --gpu-b BDF         any other pair
# Options: --layer-dir DIR  use the layer manifest in DIR (VK_IMPLICIT_LAYER_PATH) instead of installing the kit's layer (c_install n/a);
#          --bin DIR        the tools (vkcheck, wdb_smoke) from DIR or DIR/tools/<name>/<name> (a build tree; default: the kit's bin/);
#          --lock FILE      every GPU step runs under flock FILE (a machine other people use);
#          --steps a,b,...  only these steps.
# Creates $HOME/wdb-logs/chaos-<host>-<YYYYmmdd-HHMMSS>/ (WDB_CHAOS_LOGROOT), runs every step independently with its own timeout (one
# failure never stops the rest), gives each a verdict yes | no | n/a with the reason, writes summary.txt and tars the run directory.
# Exit status: 0 when every step said yes or n/a (or was skipped), 1 when some step said no (run_stage3.sh reads summary.txt).
# On a named pair the same-driver / cross-driver expectations (c1_no_b, c7_bda) come from the two devices' kernel drivers.
# No GPU detection (kit_gpus.sh finds two identical cards; a mismatched pair is named instead). Never needs root (sudo -n is tried for dmesg only).
# Nothing is installed with --layer-dir. Sourced with WDB_CHAOS_SOURCE_ONLY=1 it defines the judging functions only
# (scripts/test-kit-chaos.sh).
set -u

# ---- judging (pure: reads the layer logs and wdb_smoke's stdout of one step; prints "<yes|no|n/a> <reason>") ----------------------
# field <record line> <key>: the value of key=<value> in a log record ("" when absent).
chaos_field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2-; }
chaos_logs() { find "$1" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort; }
# chaos_smoke_ok <stdout>: SMOKE_RESULT with fail=0 ("" when fine, else the reason)
chaos_smoke_ok() {
  local r
  r=$(grep -E '^SMOKE_RESULT ' "$1" 2>/dev/null | tail -1)
  [ -n "$r" ] || { echo "no SMOKE_RESULT line"; return 0; }
  case " $r " in *" fail=0 "*) ;; *) echo "${r#SMOKE_RESULT }"; return 0 ;; esac
  echo ""
}
# chaos_degrades <dir> [allowed reason]: the MIRROR_B_DEGRADED reasons in the step's logs, minus the allowed one ("" = none)
chaos_degrades() {
  local d=$1 allow=${2:-} f
  for f in $(chaos_logs "$d"); do
    grep -ohE 'MIRROR_B_DEGRADED reason=[^ ]+' "$f" 2>/dev/null
  done | sed 's/.*reason=//' | { if [ -n "$allow" ]; then grep -vx "$allow"; else cat; fi; } | sort -u | paste -sd, - 2>/dev/null
}
# chaos_budget_ok <dir>: every MIRROR_CHAOS_BUDGET peak below its cap ("" when fine or absent, else the line)
chaos_budget_ok() {
  local f l cap peak
  for f in $(chaos_logs "$1"); do
    while IFS= read -r l; do
      [ -n "$l" ] || continue
      cap=$(chaos_field "$l" cap_mb); peak=$(chaos_field "$l" peak)
      case "$cap$peak" in '' | *[!0-9]*) continue ;; esac
      [ "$peak" -lt $((cap * 1048576)) ] || { echo "peak=$peak cap_mb=$cap in ${f##*/}"; return 0; }
    done <<EOT
$(grep -h 'MIRROR_CHAOS_BUDGET ' "$f" 2>/dev/null)
EOT
  done
  echo ""
}

# c1_bringup: vkcheck exit 0; MIRROR_TOPOLOGY topology=TwoCard ... hetero=1; MIRROR_CHAOS_DEVICE_B created=1; no MIRROR_FALLBACK.
chaos_judge_bringup() {  # <dir> <rc>
  local d=$1 rc=$2 logs t
  logs=$(chaos_logs "$d")
  [ -n "$logs" ] || { echo "no no layer log (did the layer load?)"; return 0; }
  # shellcheck disable=SC2086
  t=$(grep -h 'MIRROR_TOPOLOGY ' $logs | head -1)
  [ "$rc" -eq 0 ] || { echo "no vkcheck exited $rc"; return 0; }
  [ "$(chaos_field "$t" topology)" = TwoCard ] || { echo "no MIRROR_TOPOLOGY topology=$(chaos_field "$t" topology), expected TwoCard"; return 0; }
  [ "$(chaos_field "$t" hetero)" = 1 ] || { echo "no MIRROR_TOPOLOGY hetero=$(chaos_field "$t" hetero) (B is not a mismatched pair, or chaos is off)"; return 0; }
  # shellcheck disable=SC2086
  grep -qh 'MIRROR_CHAOS_DEVICE_B created=1' $logs || { echo "no device B was not created ($(grep -h 'MIRROR_CHAOS_DEVICE_B ' $logs | head -1 | grep -oE 'created=[^ ]+ .*vk=[^ ]+'))"; return 0; }
  # shellcheck disable=SC2086
  if grep -qh 'MIRROR_FALLBACK ' $logs; then echo "no $(grep -h 'MIRROR_FALLBACK ' $logs | head -1 | grep -oE 'reason=[^ ]+')"; return 0; fi
  echo "yes topology=TwoCard hetero=1 pair_driver=$(chaos_field "$t" pair_driver) b_icd=$(chaos_field "$t" b_icd) b_exec=$(chaos_field "$t" b_exec) host_rung=$(chaos_field "$t" host_rung)"
}

# c1_no_b: without WDB_GPU_B. owner / cross (B on another ICD): MIRROR_FALLBACK reason=chaos_no_b and vkcheck still exits 0. tester / same (one driver): n/a.
chaos_judge_no_b() {  # <dir> <rc> <machine|same|cross>
  local d=$1 rc=$2 m=$3 logs
  case $m in tester | same) { echo "n/a B is on A's ICD (both RADV): the C0 rule finds it without WDB_GPU_B, as c1_bringup"; return 0; } ;; esac
  logs=$(chaos_logs "$d")
  [ -n "$logs" ] || { echo "no no layer log"; return 0; }
  [ "$rc" -eq 0 ] || { echo "no vkcheck exited $rc"; return 0; }
  # shellcheck disable=SC2086
  grep -qh 'MIRROR_FALLBACK .*reason=chaos_no_b' $logs && { echo "yes MIRROR_FALLBACK reason=chaos_no_b, vkcheck exit 0"; return 0; }
  # shellcheck disable=SC2086
  echo "no expected MIRROR_FALLBACK reason=chaos_no_b ($(grep -h 'MIRROR_FALLBACK ' $logs | head -1 | grep -oE 'reason=[^ ]+' || echo 'no fallback line'))"
}

# c2_mirror: fail=0; every process that submitted ran command buffers on B (b_submits > b_submits_sync_only); no degrade except
# chaos_shared_queue_wait (the timeline scenario's cross-queue wait on a shared B queue, CHAOS_EXEC.md 3.6.7); B's budget below the cap.
# The verify pass (sub-directory verify/, check.defects e): the same scenarios with WDB_VERIFY=1 and the shadow rung, under which the
# layer compares A's and B's bytes of the memory the application maps. It must pass with no mismatch; how much it compared is in the
# verdict (verify_ok= summed over the processes' last MIRROR_STATS), and a pass that compared nothing says so: then B's results on
# this rung were not checked.
chaos_judge_mirror_verify() {  # <verify dir>: "ok <verify_ok>" or "bad <reason>"
  local v=$1 s f last ok=0 mm=0 n deg
  [ -f "$v/stdout.txt" ] || { echo "bad verify pass did not run"; return 0; }
  s=$(chaos_smoke_ok "$v/stdout.txt"); [ -z "$s" ] || { echo "bad verify pass: $s"; return 0; }
  for f in $(chaos_logs "$v"); do
    last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
    [ -n "$last" ] || continue
    n=$(chaos_field "$last" verify_ok); ok=$((ok + ${n:-0}))
    n=$(chaos_field "$last" verify_mismatch); mm=$((mm + ${n:-0}))
  done
  n=$(cat $(chaos_logs "$v") /dev/null | grep -c 'VERIFY_MISMATCH')
  [ "$mm" -eq 0 ] && [ "$n" -eq 0 ] || { echo "bad verify pass: verify_mismatch=$mm VERIFY_MISMATCH lines=$n"; return 0; }
  deg=$(chaos_degrades "$v" chaos_shared_queue_wait); [ -z "$deg" ] || { echo "bad verify pass: MIRROR_B_DEGRADED reason=$deg"; return 0; }
  echo "ok $ok"
}
chaos_judge_mirror() {  # <dir> <stdout>
  local d=$1 out=$2 f last a b so n=0 bad="" deg bud s vw vok
  s=$(chaos_smoke_ok "$out"); [ -z "$s" ] || { echo "no $s"; return 0; }
  for f in $(chaos_logs "$d"); do
    last=$(grep 'MIRROR_STATS ' "$f" | tail -1)
    [ -n "$last" ] || continue
    a=$(chaos_field "$last" a_submits); b=$(chaos_field "$last" b_submits); so=$(chaos_field "$last" b_submits_sync_only)
    [ "${a:-0}" -gt 0 ] || continue
    n=$((n + 1))
    [ "${b:-0}" -gt "${so:-0}" ] || bad="$bad ${f##*/}:b_submits=${b:-?}/sync_only=${so:-?}/b_exec=$(chaos_field "$last" b_exec)"
  done
  [ "$n" -gt 0 ] || { echo "no no process submitted anything"; return 0; }
  [ -z "$bad" ] || { echo "no B did not execute:$bad"; return 0; }
  deg=$(chaos_degrades "$d" chaos_shared_queue_wait); [ -z "$deg" ] || { echo "no MIRROR_B_DEGRADED reason=$deg"; return 0; }
  bud=$(chaos_budget_ok "$d"); [ -z "$bud" ] || { echo "no budget: $bud"; return 0; }
  vw=""
  if [ -d "$d/verify" ]; then
    vok=$(chaos_judge_mirror_verify "$d/verify")
    case $vok in bad*) echo "no ${vok#bad }"; return 0 ;; esac
    vok=${vok#ok }
    if [ "${vok:-0}" -gt 0 ] 2>/dev/null; then vw="; verify pass (WDB_VERIFY=1, shadow rung): verify_ok=$vok, no mismatch"
    else vw="; verify pass compared NOTHING (verify_ok=0, no mismatch): B's mirrored results are not checked on this rung"; fi
  else
    vw="; no verify pass: B's mirrored results are not checked on this rung"
  fi
  echo "yes $n processes with B executing; shared_queue_wait degrades=$(cat $(chaos_logs "$d") /dev/null | grep -c 'MIRROR_B_DEGRADED reason=chaos_shared_queue_wait')$vw"
}

# c3_memory: one wdb_smoke run per variant (sub-directories auto, shadow, hostptr): fail=0, no VERIFY_MISMATCH, no degrade. The device
# ceilings (MIRROR_MEM_INIT host_rung_ceiling=) are reported, not judged (owner: hostptr in every variant, CHAOS_EXEC.md E9).
chaos_judge_memory() {  # <dir>
  local d=$1 v s mm deg ceil="" shared
  for v in auto shadow hostptr; do
    [ -f "$d/$v/stdout.txt" ] || { echo "no variant $v did not run"; return 0; }
    s=$(chaos_smoke_ok "$d/$v/stdout.txt"); [ -z "$s" ] || { echo "no $v: $s"; return 0; }
    mm=$(cat $(chaos_logs "$d/$v") /dev/null | grep -c 'VERIFY_MISMATCH')
    [ "$mm" -eq 0 ] || { echo "no $v: $mm VERIFY_MISMATCH line(s)"; return 0; }
    deg=$(chaos_degrades "$d/$v"); [ -z "$deg" ] || { echo "no $v: MIRROR_B_DEGRADED reason=$deg"; return 0; }
    shared=$(cat $(chaos_logs "$d/$v") /dev/null | grep -h ' MIRROR_MEM ' | grep -oE 'shared_allocs=[0-9]+' | tail -1)
    ceil="$ceil $v:$(cat $(chaos_logs "$d/$v") /dev/null | grep -h 'MIRROR_MEM_INIT' | grep -oE 'host_rung_ceiling=[^ ]+' | head -1 | cut -d= -f2)${shared:+/$shared}"
  done
  echo "yes fail=0, no VERIFY_MISMATCH, no degrade; ceilings$ceil"
}

# c4_present: vkcube exit 0 and wdb_smoke present / present_static fail=0; hetero=1 b_exec=full; no degrade.
chaos_judge_present() {  # <dir> <vkcube rc>
  local d=$1 rc=$2 s f t deg
  [ "$rc" -eq 0 ] || { echo "no vkcube exited $rc"; return 0; }
  s=$(chaos_smoke_ok "$d/smoke/stdout.txt"); [ -z "$s" ] || { echo "no present: $s"; return 0; }
  for f in $(chaos_logs "$d/vkcube") $(chaos_logs "$d/smoke"); do
    t=$(grep -h 'MIRROR_TOPOLOGY ' "$f" | head -1)
    [ -n "$t" ] || continue
    [ "$(chaos_field "$t" hetero)" = 1 ] && [ "$(chaos_field "$t" b_exec)" = full ] || { echo "no ${f##*/}: hetero=$(chaos_field "$t" hetero) b_exec=$(chaos_field "$t" b_exec)"; return 0; }
  done
  deg=$(chaos_degrades "$d/vkcube"; chaos_degrades "$d/smoke"); deg=$(printf '%s' "$deg" | tr -d '\n')
  [ -z "$deg" ] || { echo "no MIRROR_B_DEGRADED reason=$deg"; return 0; }
  echo "yes vkcube exit 0, present / present_static fail=0, hetero=1 b_exec=full, no degrade"
}

# chaos_afr_facts <dir>: AFR_INIT / AFR_STATS / AFR_VERIFY / AFR_SWAPCHAIN facts over the processes that made a swapchain. Prints
# "<problem>" or "" and sets afr_hand afr_fail afr_vok afr_vmm afr_flat_bad afr_tolok afr_nsc.
chaos_afr_facts() {
  local d=$1 f st i
  afr_hand=0 afr_fail=0 afr_vok=0 afr_vmm=0 afr_flat_bad=0 afr_tolok=0 afr_nsc=0
  for f in $(chaos_logs "$d"); do
    i=$(grep 'AFR_INIT ' "$f" | head -1)
    [ -n "$i" ] || continue
    [ "$(chaos_field "$i" state)" = on ] || { echo "AFR_INIT state=$(chaos_field "$i" state) reason=$(chaos_field "$i" reason) in ${f##*/}"; return 0; }
    if grep -q 'AFR_OFF ' "$f"; then echo "$(grep -h 'AFR_OFF ' "$f" | head -1 | grep -oE 'AFR_OFF .*' | cut -c1-120)"; return 0; fi
    if grep -q 'AFR_SWAPCHAIN .*proxy=fail' "$f"; then echo "$(grep -h 'AFR_SWAPCHAIN .*proxy=fail' "$f" | head -1 | grep -oE 'step=[^ ]+ vk=[^ ]+')"; return 0; fi
    grep -q 'AFR_SWAPCHAIN .*proxy=ok' "$f" || continue
    afr_nsc=$((afr_nsc + 1))
    st=$(grep 'AFR_STATS ' "$f" | tail -1)
    afr_hand=$((afr_hand + $(chaos_field "$st" handovers | sed 's/^$/0/')))
    afr_fail=$((afr_fail + $(chaos_field "$st" handover_fail | sed 's/^$/0/')))
    afr_vok=$((afr_vok + $(chaos_field "$st" verify_ok | sed 's/^$/0/')))
    afr_vmm=$((afr_vmm + $(chaos_field "$st" verify_mismatch | sed 's/^$/0/')))
    afr_vmm=$((afr_vmm + $(grep -c 'AFR_VERIFY .*result=mismatch' "$f")))
    afr_flat_bad=$((afr_flat_bad + $(grep -c 'AFR_VERIFY .*flat=1 exact=0' "$f")))
    afr_tolok=$((afr_tolok + $(grep -c 'AFR_VERIFY .*result=ok .*exact=0' "$f")))
  done
  echo ""
}

# c5_afr_both: per pattern (sub-directories ab, aaab): fail=0; AFR on; handovers > 0; handover_fail=0; verify_mismatch=0; verify_ok > 0;
# every flat=1 line exact=1 (clears match exactly whatever the tolerance, H9); no degrade.
chaos_judge_afr_both() {  # <dir>
  local d=$1 p s why deg note=""
  for p in ab aaab; do
    [ -f "$d/$p/stdout.txt" ] || { echo "no pattern $p did not run"; return 0; }
    s=$(chaos_smoke_ok "$d/$p/stdout.txt"); [ -z "$s" ] || { echo "no $p: $s"; return 0; }
    why=$(chaos_afr_facts "$d/$p")
    [ -z "$why" ] || { echo "no $p: $why"; return 0; }
    chaos_afr_facts "$d/$p" > /dev/null  # the counters (the subshell above kept them)
    [ "$afr_nsc" -gt 0 ] || { echo "no $p: no process made AFR proxies"; return 0; }
    [ "$afr_hand" -gt 0 ] && [ "$afr_fail" -eq 0 ] || { echo "no $p: handovers=$afr_hand handover_fail=$afr_fail"; return 0; }
    [ "$afr_vmm" -eq 0 ] && [ "$afr_vok" -gt 0 ] || { echo "no $p: verify_ok=$afr_vok verify_mismatch=$afr_vmm"; return 0; }
    [ "$afr_flat_bad" -eq 0 ] || { echo "no $p: $afr_flat_bad flat frame(s) passed only by the tolerance"; return 0; }
    deg=$(chaos_degrades "$d/$p"); [ -z "$deg" ] || { echo "no $p: MIRROR_B_DEGRADED reason=$deg"; return 0; }
    note="$note $p:handovers=$afr_hand,verify_ok=$afr_vok,ok_by_tol=$afr_tolok"
  done
  echo "yes$note"
}

# c6_afr_owner: patterns ab, aaab at 640x360 and the full-size ab (sub-directory fullsize): fail=0; AFR on; proxy=ok; handovers > 0;
# handover_fail=0; no degrade; B's budget peak below the cap; the full-size surface is 2560x1440.
chaos_judge_afr_owner() {  # <dir>
  local d=$1 p s why deg bud note="" ext
  for p in ab aaab fullsize; do
    [ -f "$d/$p/stdout.txt" ] || { echo "no $p did not run"; return 0; }
    s=$(chaos_smoke_ok "$d/$p/stdout.txt"); [ -z "$s" ] || { echo "no $p: $s"; return 0; }
    why=$(chaos_afr_facts "$d/$p"); [ -z "$why" ] || { echo "no $p: $why"; return 0; }
    chaos_afr_facts "$d/$p" > /dev/null
    [ "$afr_nsc" -gt 0 ] || { echo "no $p: no process made AFR proxies"; return 0; }
    [ "$afr_hand" -gt 0 ] && [ "$afr_fail" -eq 0 ] || { echo "no $p: handovers=$afr_hand handover_fail=$afr_fail"; return 0; }
    deg=$(chaos_degrades "$d/$p"); [ -z "$deg" ] || { echo "no $p: MIRROR_B_DEGRADED reason=$deg"; return 0; }
    bud=$(chaos_budget_ok "$d/$p"); [ -z "$bud" ] || { echo "no $p: budget $bud"; return 0; }
    note="$note $p:handovers=$afr_hand"
  done
  ext=$(grep -h '^SMOKE_EXTENT ' "$d/fullsize/stdout.txt" | head -1 | grep -oE 'surface=[0-9x]+' | cut -d= -f2)
  [ "$ext" = 2560x1440 ] || { echo "no full-size surface ${ext:-unknown}, expected 2560x1440 (the window was not full size)"; return 0; }
  note="$note peak=$(cat $(chaos_logs "$d/fullsize") /dev/null | grep -h 'MIRROR_CHAOS_BUDGET ' | grep -oE 'peak=[0-9]+' | sort -t= -k2 -n | tail -1 | cut -d= -f2)"
  echo "yes$note"
}

# c7_bda: wdb_smoke bda in mirror mode (with bufferDeviceAddress). A cross-driver pair cannot replay A's addresses on B (H11): n/a when B
# is record_only with chaos_bda_unreplayed and the scenario passes on A. A same-driver pair: replay=yes, b_exec=full, pass, no degrade.
chaos_judge_bda() {  # <dir> <stdout>
  local d=$1 out=$2 s t f pd="" ok=1 why=""
  s=$(chaos_smoke_ok "$out"); [ -z "$s" ] || { echo "no $s"; return 0; }
  for f in $(chaos_logs "$d"); do
    t=$(grep -h 'MIRROR_TOPOLOGY ' "$f" | head -1)
    [ -n "$t" ] || continue
    [ "$(chaos_field "$t" app_bda)" = 1 ] || continue
    pd=$(chaos_field "$t" pair_driver)
    if [ "$pd" = cross ]; then
      [ "$(chaos_field "$t" b_exec)" = record_only ] && [ "$(chaos_field "$t" b_exec_reason)" = chaos_bda_unreplayed ] || { ok=0; why="b_exec=$(chaos_field "$t" b_exec) b_exec_reason=$(chaos_field "$t" b_exec_reason)"; }
    else
      [ "$(chaos_field "$t" b_exec)" = full ] && case $(chaos_field "$t" replay) in yes*) true ;; *) false ;; esac || { ok=0; why="replay=$(chaos_field "$t" replay) b_exec=$(chaos_field "$t" b_exec) b_exec_reason=$(chaos_field "$t" b_exec_reason)"; }
    fi
  done
  [ -n "$pd" ] || { echo "no no process with app_bda=1"; return 0; }
  [ "$ok" -eq 1 ] || { echo "no $why"; return 0; }
  if [ "$pd" = cross ]; then echo "n/a cross-driver pair: b_exec=record_only b_exec_reason=chaos_bda_unreplayed, the scenario passes on A"; return 0; fi
  s=$(chaos_degrades "$d"); [ -z "$s" ] || { echo "no MIRROR_B_DEGRADED reason=$s"; return 0; }
  echo "yes same-driver pair: replay=yes b_exec=full, pass, no degrade"
}

[ "${WDB_CHAOS_SOURCE_ONLY:-0}" = 1 ] && return 0 2>/dev/null

# ---- the kit ----------------------------------------------------------------------------------------------------------------------
export DISABLE_MANGOHUD=1  # MangoHud crashes short-lived programs at exit (run_stage2.sh); the desktop may export MANGOHUD=1
self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
here=$(dirname "$self")
logroot=${WDB_CHAOS_LOGROOT:-$HOME/wdb-logs}

usage() {
  cat <<'EOT'
usage: run_chaos.sh (--machine owner|tester | --gpu-a BDF --gpu-b BDF) [--layer-dir DIR] [--bin DIR] [--lock FILE] [--steps a,b,...]
  steps: c_inventory c_install c1_bringup c1_no_b c2_mirror c3_memory c4_present c5_afr_both c6_afr_owner c7_bda c_kernel
EOT
}

machine="" gpu_a="" gpu_b="" layer_dir="" bin=$here/bin lock="" only=""
step_name="" rundir=""
while [ $# -gt 0 ]; do
  case $1 in
    --machine) machine=${2:-}; shift ;;
    --gpu-a) gpu_a=${2:-}; shift ;;
    --gpu-b) gpu_b=${2:-}; shift ;;
    --layer-dir) layer_dir=${2:-}; shift ;;
    --bin) bin=${2:-}; shift ;;
    --lock) lock=${2:-}; shift ;;
    --steps) only=${2:-}; shift ;;
    --step) step_name=${2:-}; rundir=${3:-}; shift 2 ;;  # internal: one step in this process
    -h | --help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
  shift
done
case $machine in
  owner) gpu_a=${gpu_a:-0000:01:00.0}; gpu_b=${gpu_b:-0000:79:00.0} ;;
  tester) gpu_a=${gpu_a:-0000:03:00.0}; gpu_b=${gpu_b:-0000:74:00.0} ;;
  '' | custom) machine=custom ;;  # custom: a pair named with --gpu-a/--gpu-b (the step processes are re-invoked with it)
  *) echo "run_chaos: --machine owner|tester" >&2; exit 2 ;;
esac
[ -n "$gpu_a" ] && [ -n "$gpu_b" ] || { usage >&2; exit 2; }

sysroot=${WDB_SYSFS_ROOT:-/sys}  # WDB_SYSFS_ROOT: testing only
drv_of() { basename "$(readlink -f "$sysroot/bus/pci/devices/$1/driver" 2>/dev/null)" 2>/dev/null; }
# pair_kind: same | cross, from the two devices' kernel drivers (the named machines: tester = same, owner = cross)
pair_kind() {
  local da db
  case $machine in tester) echo same; return ;; owner) echo cross; return ;; esac
  da=$(drv_of "$gpu_a"); db=$(drv_of "$gpu_b")
  if [ -n "$da" ] && [ "$da" = "$db" ]; then echo same; else echo cross; fi
}
pair_has_nvidia() { case "$(drv_of "$gpu_a") $(drv_of "$gpu_b")" in *nvidia*) return 0 ;; esac; [ "$machine" = owner ]; }

tool() {  # tool <name>: the path of a kit tool ("" when missing)
  if [ -x "$bin/$1" ]; then echo "$bin/$1"; elif [ -x "$bin/tools/$1/$1" ]; then echo "$bin/tools/$1/$1"; fi
}
skip() { echo "SKIP: $*"; echo "n/a $*" > "$rundir/$step_name.verdict"; exit 77; }
verdict() { echo "$*" > "$rundir/$step_name.verdict"; echo "VERDICT: $*"; case $1 in no) return 1 ;; *) return 0 ;; esac; }
have_display() { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }
# gpu <command...>: the command under the machine's GPU lock (--lock), else as it is
gpu() { if [ -n "$lock" ]; then flock "$lock" "$@"; else "$@"; fi; }
# The common environment of every Vulkan step (CHAOS_EXEC.md 3.12.2); the other kits' knobs are cleared.
chaos_env() {
  export WDB_ENABLE=1 WDB_TEST_CHAOS=1 WDB_GPU_A=$gpu_a WDB_GPU_B=$gpu_b
  unset WDB_TEST_SAME_DEVICE WDB_TEST_B_EXEC WDB_TEST_ISOLATE WDB_MIRROR_STRICT WDB_VERIFY WDB_TEST_MEM WDB_AFR_EXEC WDB_AFR_PATTERN WDB_AFR_VERIFY
  unset WDB_HUD WDB_B_FAIL WDB_TEST_B_STALL WDB_TEST_B_ABANDON WDB_AFR_TRANSPORT
  [ -z "$layer_dir" ] || export VK_IMPLICIT_LAYER_PATH=$layer_dir
}
smoke_bda_flag() {  # --no-bda where B must execute: wdb_smoke enables bufferDeviceAddress, which keeps a cross-driver B record-only (H11)
  "$1" --help 2>&1 | grep -q -- '--no-bda' && echo --no-bda
}

step_c_inventory() {
  local d=$rundir/inventory g f
  mkdir -p "$d"
  for g in "$gpu_a" "$gpu_b"; do
    for f in vendor device class boot_vga mem_info_vram_total current_link_speed current_link_width; do
      printf '%s %s=%s\n' "$g" "$f" "$(cat "/sys/bus/pci/devices/$g/$f" 2>/dev/null || echo -)"
    done
    printf '%s driver=%s\n' "$g" "$(basename "$(readlink -f "/sys/bus/pci/devices/$g/driver" 2>/dev/null)" 2>/dev/null)"
  done | tee "$d/sysfs.txt"
  if command -v vulkaninfo >/dev/null 2>&1; then
    WDB_DISABLE=1 DISABLE_MANGOHUD=1 gpu timeout -k 5 60 vulkaninfo --summary > "$d/vulkaninfo-summary.txt" 2>&1
    grep -E 'deviceName|driverName|driverInfo|apiVersion|deviceType' "$d/vulkaninfo-summary.txt" | head -20
  fi
  uname -a > "$d/uname.txt"
  verdict "yes facts in inventory/ (both BDFs' sysfs, vulkaninfo --summary without the layer)"
}

step_c_install() {
  [ -z "$layer_dir" ] || skip "--layer-dir $layer_dir: the layer is loaded through VK_IMPLICIT_LAYER_PATH, nothing installed"
  [ -x "$here/install.sh" ] || skip "install.sh missing from the kit"
  "$here/install.sh" && verdict "yes installed (restore another kit's layer with its own install.sh)" || verdict "no install.sh failed"
}

step_c1_bringup() {
  local v d=$rundir/c1 rc=0
  v=$(tool vkcheck); [ -n "$v" ] || skip "vkcheck missing"
  mkdir -p "$d"; chaos_env; export WDB_MODE=mirror WDB_LOG_DIR=$d
  gpu timeout -k 5 120 "$v" > "$d/vkcheck.out" 2>&1 || rc=$?
  verdict $(chaos_judge_bringup "$d" "$rc")
}

step_c1_no_b() {
  local v d=$rundir/c1_no_b rc=0
  [ "$(pair_kind)" != same ] || { verdict $(chaos_judge_no_b "$d" 0 same); return; }
  v=$(tool vkcheck); [ -n "$v" ] || skip "vkcheck missing"
  mkdir -p "$d"; chaos_env; unset WDB_GPU_B; export WDB_MODE=mirror WDB_LOG_DIR=$d
  gpu timeout -k 5 120 "$v" > "$d/vkcheck.out" 2>&1 || rc=$?
  verdict $(chaos_judge_no_b "$d" "$rc" cross)
}

step_c2_mirror() {
  local s d=$rundir/c2
  s=$(tool wdb_smoke); [ -n "$s" ] || skip "wdb_smoke missing"
  mkdir -p "$d"; chaos_env; export WDB_MODE=mirror WDB_LOG_DIR=$d
  # shellcheck disable=SC2046
  gpu timeout -k 5 700 "$s" $(smoke_bda_flag "$s") --scenario compute,render_dynamic,render_renderpass,fences,binary_chain,timeline --out "$d" \
    --timeout 120 --global-timeout 600 > "$d/stdout.txt" 2>&1
  grep -E '^SMOKE' "$d/stdout.txt"
  # the verify pass: B's bytes compared with A's (the run above does not verify: VERIFY_OK n=0 under the hostptr rung)
  mkdir -p "$d/verify"; chaos_env; export WDB_MODE=mirror WDB_VERIFY=1 WDB_TEST_MEM=shadow WDB_LOG_DIR=$d/verify
  # shellcheck disable=SC2046
  gpu timeout -k 5 700 "$s" $(smoke_bda_flag "$s") --scenario compute,render_dynamic,render_renderpass,fences,binary_chain,timeline --out "$d/verify" \
    --timeout 120 --global-timeout 600 > "$d/verify/stdout.txt" 2>&1
  echo "verify: $(grep -E '^SMOKE_RESULT' "$d/verify/stdout.txt")"
  verdict $(chaos_judge_mirror "$d" "$d/stdout.txt")
}

step_c3_memory() {
  local s d=$rundir/c3 v
  s=$(tool wdb_smoke); [ -n "$s" ] || skip "wdb_smoke missing"
  for v in auto shadow hostptr; do
    mkdir -p "$d/$v"; chaos_env; export WDB_MODE=mirror WDB_VERIFY=1 WDB_LOG_DIR=$d/$v
    [ "$v" = auto ] || export WDB_TEST_MEM=$v
    # shellcheck disable=SC2046
    gpu timeout -k 5 300 "$s" $(smoke_bda_flag "$s") --scenario hostmem,upload_readback --out "$d/$v" --timeout 120 > "$d/$v/stdout.txt" 2>&1
    echo "$v: $(grep -E '^SMOKE_RESULT' "$d/$v/stdout.txt")"
  done
  verdict $(chaos_judge_memory "$d")
}

step_c4_present() {
  local s d=$rundir/c4 rc=0
  s=$(tool wdb_smoke); [ -n "$s" ] || skip "wdb_smoke missing"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  command -v vkcube >/dev/null 2>&1 || skip "vkcube not installed (package vulkan-tools)"
  mkdir -p "$d/vkcube" "$d/smoke"; chaos_env; export WDB_MODE=mirror WDB_LOG_DIR=$d/vkcube
  gpu timeout -k 5 60 vkcube --c 300 --width 640 --height 360 > "$d/vkcube/vkcube.out" 2>&1 || rc=$?
  export WDB_LOG_DIR=$d/smoke
  # shellcheck disable=SC2046
  gpu timeout -k 5 300 "$s" $(smoke_bda_flag "$s") --scenario present,present_static --windowed --width 640 --height 360 --frames 120 --out "$d/smoke" \
    --timeout 120 > "$d/smoke/stdout.txt" 2>&1
  verdict $(chaos_judge_present "$d" "$rc")
}

afr_run() {  # afr_run <dir> <exec> <pattern> <verify> <scenarios> [wdb_smoke args...]
  local d=$1 ex=$2 p=$3 ver=$4 scen=$5 s; shift 5
  s=$(tool wdb_smoke)
  mkdir -p "$d"; chaos_env; export WDB_MODE=afr WDB_AFR_EXEC=$ex WDB_AFR_PATTERN=$p WDB_AFR_VERIFY=$ver WDB_LOG_DIR=$d
  # shellcheck disable=SC2046
  gpu timeout -k 5 600 "$s" $(smoke_bda_flag "$s") --scenario "$scen" --windowed "$@" --out "$d" --timeout 180 > "$d/stdout.txt" 2>&1
  echo "$ex $p: $(grep -E '^SMOKE_RESULT' "$d/stdout.txt")"
}

step_c5_afr_both() {
  local p
  [ -n "$(tool wdb_smoke)" ] || skip "wdb_smoke missing"
  have_display || skip "no display: AFR needs a swapchain"
  for p in ab aaab; do afr_run "$rundir/c5/$p" both "$p" 1 afr_clear,afr_draw,afr_inflight --width 640 --height 360 --frames 120; done
  verdict $(chaos_judge_afr_both "$rundir/c5")
}

step_c6_afr_owner() {
  local p
  [ -n "$(tool wdb_smoke)" ] || skip "wdb_smoke missing"
  have_display || skip "no display: AFR needs a swapchain"
  for p in ab aaab; do afr_run "$rundir/c6/$p" owner "$p" 0 afr_clear,afr_draw,afr_inflight --width 640 --height 360 --frames 120; done
  afr_run "$rundir/c6/fullsize" owner ab 0 afr_fullsize --width 2560 --height 1440 --frames 120
  # TWO_CARD_DAY.md row 11 reads these (AFR.md 12.9): the handover's legs from the scenario process's last AFR_STATS
  local l; l=$(grep -h ' AFR_STATS .* handover_split=[1-9]' "$rundir"/c6/fullsize/layer-*.log 2>/dev/null | tail -1)
  [ -z "$l" ] || echo "owner fullsize legs:$(tr ' ' '\n' <<<"$l" | grep -E '^handover_(us_p50|wait_us_avg|split|ts|us_avg|queued_us_avg|b_render_us_avg|b_copyout_us_avg|after_b_us_avg|copyin_us_avg|xfer_us_avg)=' | tr '\n' ' ' | sed 's/^/ /;s/ $//')"
  verdict $(chaos_judge_afr_owner "$rundir/c6")
}

step_c7_bda() {
  local s d=$rundir/c7
  s=$(tool wdb_smoke); [ -n "$s" ] || skip "wdb_smoke missing"
  mkdir -p "$d"; chaos_env; export WDB_MODE=mirror WDB_LOG_DIR=$d
  gpu timeout -k 5 200 "$s" --scenario bda --out "$d" --timeout 120 > "$d/stdout.txt" 2>&1
  grep -E '^SMOKE' "$d/stdout.txt"
  verdict $(chaos_judge_bda "$d" "$d/stdout.txt")
}

step_c_kernel() {
  local d=$rundir/kernel since
  mkdir -p "$d"
  since=$(cat "$rundir/.started_epoch" 2>/dev/null)
  if command -v journalctl >/dev/null 2>&1 && [ -n "$since" ]; then
    timeout 60 journalctl -k --no-pager -o short-iso-precise --since "@$since" > "$d/journal-kernel.txt" 2>&1
  elif timeout 20 sudo -n dmesg > "$d/dmesg.txt" 2>/dev/null || timeout 20 dmesg > "$d/dmesg.txt" 2>/dev/null; then
    :
  fi
  local am nv xid
  am=$(cat "$d"/*.txt 2>/dev/null | grep -ci amdgpu); nv=$(cat "$d"/*.txt 2>/dev/null | grep -c 'NVRM'); xid=$(cat "$d"/*.txt 2>/dev/null | grep -c 'NVRM: Xid')
  cat "$d"/*.txt 2>/dev/null | grep -iE 'amdgpu|NVRM' | sed 's/^[^ ]* [^ ]* kernel: //' | sort | uniq -c | sort -rn | head -10
  # Facts, not a verdict on the layer (other programs share the kernel log); an Xid or an amdgpu ring timeout is called out.
  local why=""
  if pair_has_nvidia || [ "$nv" -gt 0 ]; then why="; NVRM memMap_IMPL lines come from NVIDIA refusing RADV's dma-buf in the transport self-test"; fi
  verdict "yes amdgpu=$am NVRM=$nv Xid=$xid (facts$why)"
}

if [ -n "$step_name" ]; then
  [ -d "$rundir" ] || { echo "run_chaos: no run directory $rundir" >&2; exit 2; }
  case $step_name in
    c_inventory | c_install | c1_bringup | c1_no_b | c2_mirror | c3_memory | c4_present | c5_afr_both | c6_afr_owner | c7_bda | c_kernel) "step_$step_name" ;;
    *) echo "unknown step $step_name" >&2; exit 2 ;;
  esac
  exit $?
fi

host=$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
rundir=$logroot/chaos-$host-$(date +%Y%m%d-%H%M%S)
mkdir -p "$rundir" || { echo "run_chaos: cannot create $rundir" >&2; exit 1; }
date +%s > "$rundir/.started_epoch"
summary=$rundir/summary.txt
exec > >(trap '' INT; exec tee -a "$rundir/chaos-console.log") 2>&1
{
  echo "WDB chaos summary (a mismatched pair; docs/CHAOS_EXEC.md, TWOCARD_RUNBOOK.md \"Chaos exec\")"
  echo "run_dir: $rundir"
  echo "kit: $({ tr '\n' ' ' < "$here/VERSION"; } 2>/dev/null || echo "unknown (no VERSION: run from a source tree)")"
  echo "machine: $machine A=$gpu_a B=$gpu_b layer: ${layer_dir:-installed} tools: $bin lock: ${lock:-none}"
  echo "started: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  printf '%-14s %-7s %-6s %s\n' step verdict secs reason
} > "$summary"

nbad=0
steps="c_inventory:120 c_install:60 c1_bringup:180 c1_no_b:180 c2_mirror:1500 c3_memory:1000 c4_present:500 c5_afr_both:1400 c6_afr_owner:2000 c7_bda:240 c_kernel:120"
for spec in $steps; do
  name=${spec%%:*}; limit=${spec##*:}
  if [ -n "$only" ]; then case ",$only," in *",$name,"*) ;; *) continue ;; esac; fi
  start=$(date +%s)
  timeout -k 10 "$limit" "$self" --machine "$machine" --gpu-a "$gpu_a" --gpu-b "$gpu_b" ${layer_dir:+--layer-dir "$layer_dir"} --bin "$bin" ${lock:+--lock "$lock"} \
    --step "$name" "$rundir" > "$rundir/step-$name.log" 2>&1 < /dev/null
  rc=$?
  secs=$(($(date +%s) - start))
  if [ -f "$rundir/$name.verdict" ]; then line=$(head -1 "$rundir/$name.verdict")
  elif [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then line="no hit the ${limit}s step limit"
  else line="no exit $rc without a verdict ($(tail -1 "$rundir/step-$name.log" | cut -c1-120))"; fi
  [ "${line%% *}" != no ] || nbad=$((nbad + 1))
  printf '%-14s %-7s %-6s %s\n' "$name" "${line%% *}" "$secs" "${line#* }" >> "$summary"
  printf '%-14s %-7s (%ss) %s\n' "$name" "${line%% *}" "$secs" "${line#* }"
done
echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "$summary"
echo; cat "$summary"
tb=$logroot/$(basename "$rundir").tar.gz
tar -C "$logroot" -czf "$tb" "$(basename "$rundir")" && echo && echo "Run directory archived: $tb"
# 0: every step yes, n/a or skipped; 1: some step said no (run_stage3.sh reads summary.txt, not this status)
[ "$nbad" -eq 0 ] || { echo "run_chaos: $nbad step(s) said no"; exit 1; }
exit 0
