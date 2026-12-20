#!/usr/bin/env bash
# The chaos kit's judging functions (scripts/run_chaos.sh, sourced with WDB_CHAOS_SOURCE_ONLY=1) against canned layer logs and wdb_smoke
# output shaped like the owner's machine's real runs (RTX 5080 + iGPU, 2026-11-18; docs/CHAOS_EXEC.md section 13). No GPU, no layer,
# no container: the functions only read files with grep / sed / awk.
#   scripts/test-kit-chaos.sh
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
fail=0
# shellcheck source=run_chaos.sh
WDB_CHAOS_SOURCE_ONLY=1 . "$root/scripts/run_chaos.sh"
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT

expect() {  # expect <label> <verdict word> <actual line>
  if [ "${3%% *}" = "$2" ]; then echo "ok   $1: $3"; else echo "FAIL $1: expected '$2', got '$3'"; fail=1; fi
}
L() { printf '1183814 T1/wdb_smoke INFO %s\n' "$*"; }  # a layer log record
topo() {  # topo <hetero> <b_exec> [extra fields]
  L "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 vm_isolated=yes app_bda=${3:-0} b_exec=$2 b_exec_forced=auto host_rung=hostptr hetero=$1 pair_driver=${4:-cross} b_icd=other${5:+ $5}"
}
smoke_ok() { printf 'SMOKE scenario=x result=pass reason=- dur_ms=1 val_errors=0\nSMOKE_RESULT pass=%s fail=0 skip=0\n' "${1:-1}"; }

# ---- c1_bringup -------------------------------------------------------------------------------------------------------------------
d=$tmp/c1; mkdir -p "$d"
{ topo 1 full; L "MIRROR_CHAOS_DEVICE_B created=1 queues=0:1 exts=120 subgroup_force=1 replay=0 vk=VK_SUCCESS"; } > "$d/layer-vkcheck-1.log"
expect "bringup good" yes "$(chaos_judge_bringup "$d" 0)"
expect "bringup rc" no "$(chaos_judge_bringup "$d" 1)"
L "MIRROR_FALLBACK action=pass_through reason=chaos_unmappable detail=x" >> "$d/layer-vkcheck-1.log"
expect "bringup fallback" no "$(chaos_judge_bringup "$d" 0)"
d=$tmp/c1b; mkdir -p "$d"; { topo 0 full; L "MIRROR_CHAOS_DEVICE_B created=1 vk=VK_SUCCESS"; } > "$d/layer-vkcheck-1.log"
expect "bringup hetero=0" no "$(chaos_judge_bringup "$d" 0)"
d=$tmp/c1c; mkdir -p "$d"
expect "bringup no log" no "$(chaos_judge_bringup "$d" 0)"

# ---- c1_no_b ----------------------------------------------------------------------------------------------------------------------
d=$tmp/nob; mkdir -p "$d"; L "MIRROR_FALLBACK action=pass_through reason=chaos_no_b" > "$d/layer-vkcheck-2.log"
expect "no_b owner" yes "$(chaos_judge_no_b "$d" 0 owner)"
expect "no_b tester" n/a "$(chaos_judge_no_b "$d" 0 tester)"
L "MIRROR_TOPOLOGY topology=TwoCard" > "$d/layer-vkcheck-2.log"
expect "no_b owner without the fallback" no "$(chaos_judge_no_b "$d" 0 owner)"

# ---- c2_mirror --------------------------------------------------------------------------------------------------------------------
d=$tmp/c2; mkdir -p "$d"; smoke_ok 6 > "$d/stdout.txt"
{ topo 1 full; L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=0 b_exec=full degrade_events=0"; } > "$d/layer-wdb_smoke-1.log"
{ topo 1 full; L "MIRROR_B_DEGRADED reason=chaos_shared_queue_wait what=vkQueueSubmit object=semaphore:0x1 vk=VK_ERROR_FEATURE_NOT_PRESENT b_lag_ms=0"
  L "MIRROR_STATS why=destroy a_submits=86 b_submits=68 b_submits_sync_only=18 b_exec=full"
  L "MIRROR_CHAOS_BUDGET cap_mb=256 used=0 peak=1638400 allocs=9 why=destroy"; } > "$d/layer-wdb_smoke-2.log"
{ L "MIRROR_STATS why=destroy a_submits=0 b_submits=0 b_submits_sync_only=0"; } > "$d/layer-wdb_smoke-0.log"  # the harness parent
expect "mirror good" yes "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
L "MIRROR_B_DEGRADED reason=chaos_b_error what=vkAllocateDescriptorSets" >> "$d/layer-wdb_smoke-1.log"
expect "mirror other degrade" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
d=$tmp/c2b; mkdir -p "$d"; smoke_ok 6 > "$d/stdout.txt"
L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=2 b_exec=record_only" > "$d/layer-wdb_smoke-1.log"
expect "mirror B record-only" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
d=$tmp/c2c; mkdir -p "$d"; printf 'SMOKE_RESULT pass=5 fail=1 skip=0\n' > "$d/stdout.txt"
expect "mirror scenario failed" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
d=$tmp/c2d; mkdir -p "$d"; smoke_ok 6 > "$d/stdout.txt"
{ L "MIRROR_STATS why=destroy a_submits=4 b_submits=3 b_submits_sync_only=1"; L "MIRROR_CHAOS_BUDGET cap_mb=1 used=0 peak=2097152 allocs=1 why=destroy"; } > "$d/layer-wdb_smoke-1.log"
expect "mirror budget over the cap" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
# the verify pass (check.defects e): compared bytes are in the verdict; nothing compared is said; a mismatch is a no
d=$tmp/c2e; mkdir -p "$d/verify"; smoke_ok 6 > "$d/stdout.txt"; smoke_ok 6 > "$d/verify/stdout.txt"
L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=0 b_exec=full" > "$d/layer-wdb_smoke-1.log"
L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=0 verify=1 verify_ok=37 verify_twin_bytes=4096 verify_mismatch=0" > "$d/verify/layer-wdb_smoke-1.log"
v=$(chaos_judge_mirror "$d" "$d/stdout.txt")
expect "mirror verify compared" yes "$v"
case $v in *"verify_ok=37, no mismatch"*) echo "ok   mirror verify count in the verdict" ;; *) echo "FAIL mirror verify count: $v"; fail=1 ;; esac
L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=0 verify=1 verify_ok=0 verify_mismatch=0" > "$d/verify/layer-wdb_smoke-1.log"
v=$(chaos_judge_mirror "$d" "$d/stdout.txt")
expect "mirror verify compared nothing" yes "$v"
case $v in *"compared NOTHING"*) echo "ok   mirror verify says it compared nothing" ;; *) echo "FAIL mirror verify nothing: $v"; fail=1 ;; esac
{ L "MIRROR_STATS why=destroy a_submits=4 b_submits=2 b_submits_sync_only=0 verify=1 verify_ok=5 verify_mismatch=1"; L "VERIFY_MISMATCH alloc=3 kind=twin"; } > "$d/verify/layer-wdb_smoke-1.log"
expect "mirror verify mismatch" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
printf 'SMOKE_RESULT pass=5 fail=1 skip=0\n' > "$d/verify/stdout.txt"
expect "mirror verify pass failed" no "$(chaos_judge_mirror "$d" "$d/stdout.txt")"
rm -rf "$d/verify"
case $(chaos_judge_mirror "$d" "$d/stdout.txt") in *"no verify pass"*) echo "ok   mirror without a verify pass says so" ;; *) echo "FAIL mirror without verify"; fail=1 ;; esac

# ---- c3_memory --------------------------------------------------------------------------------------------------------------------
d=$tmp/c3
for v in auto shadow hostptr; do
  mkdir -p "$d/$v"; smoke_ok 2 > "$d/$v/stdout.txt"
  { L "MIRROR_MEM_INIT host_rung_ceiling=hostptr basis=hostptr_probe"; L "MIRROR_MEM shared_allocs=2"; L "VERIFY_OK checked=10 mismatches=0"; } > "$d/$v/layer-wdb_smoke-1.log"
done
expect "memory good" yes "$(chaos_judge_memory "$d")"
L "VERIFY_MISMATCH kind=twin offset=0" >> "$d/shadow/layer-wdb_smoke-1.log"
expect "memory mismatch" no "$(chaos_judge_memory "$d")"
grep -v VERIFY_MISMATCH "$d/shadow/layer-wdb_smoke-1.log" > "$d/x" && mv "$d/x" "$d/shadow/layer-wdb_smoke-1.log"
rm -rf "$d/hostptr"
expect "memory variant missing" no "$(chaos_judge_memory "$d")"

# ---- c4_present -------------------------------------------------------------------------------------------------------------------
d=$tmp/c4; mkdir -p "$d/vkcube" "$d/smoke"; smoke_ok 2 > "$d/smoke/stdout.txt"
topo 1 full > "$d/vkcube/layer-vkcube-1.log"; topo 1 full > "$d/smoke/layer-wdb_smoke-1.log"
expect "present good" yes "$(chaos_judge_present "$d" 0)"
expect "present vkcube failed" no "$(chaos_judge_present "$d" 1)"
topo 1 record_only > "$d/vkcube/layer-vkcube-1.log"
expect "present B record-only" no "$(chaos_judge_present "$d" 0)"

# ---- c5_afr_both ------------------------------------------------------------------------------------------------------------------
afr_log() {  # afr_log <file> <handovers> <verify_ok> <verify_mismatch> [verify lines...]
  local f=$1 h=$2 vo=$3 vm=$4; shift 4
  { topo 1 full; L "AFR_INIT dev=D0 state=on reason=none pattern=ab exec=both"
    L "AFR_SWAPCHAIN sc=0x1 images=4 format=VK_FORMAT_B8G8R8A8_UNORM extent=640x360 proxy=ok transport=hostptr"
    for x in "$@"; do L "$x"; done
    L "MIRROR_CHAOS_BUDGET cap_mb=256 used=0 peak=4853760 allocs=12 why=destroy"
    L "AFR_STATS why=destroy state=on frames=120 frames_b=$h handovers=$h handover_fail=0 verify_ok=$vo verify_mismatch=$vm verify_ok_tol=0"; } > "$f"
}
pre() {  # the diagnostics child: AFR on, no swapchain
  { topo 1 full; L "AFR_INIT dev=D0 state=on reason=none"; L "AFR_STATS why=destroy state=on frames=0 frames_b=0 handovers=0 handover_fail=0"; } > "$1"
}
d=$tmp/c5
for p in ab aaab; do
  mkdir -p "$d/$p"; smoke_ok 3 > "$d/$p/stdout.txt"; pre "$d/$p/layer-wdb_smoke-0.log"
  afr_log "$d/$p/layer-wdb_smoke-1.log" 60 60 0 "AFR_VERIFY frame=1 sc=0x1 idx=2 result=ok bytes=921600 first_diff=- tol=2 px=230400 diff_px=0 max_delta=0 flat=1 exact=1"
  afr_log "$d/$p/layer-wdb_smoke-2.log" 60 60 0 "AFR_VERIFY frame=1 sc=0x1 idx=2 result=ok bytes=921600 first_diff=100 tol=2 px=230400 diff_px=3 max_delta=4 flat=0 exact=0"
done
expect "afr both good" yes "$(chaos_judge_afr_both "$d")"
afr_log "$d/aaab/layer-wdb_smoke-1.log" 30 30 0 "AFR_VERIFY frame=1 sc=0x1 idx=2 result=ok bytes=921600 first_diff=4 tol=2 px=230400 diff_px=0 max_delta=1 flat=1 exact=0"
expect "afr both: a flat frame passed by the tolerance" no "$(chaos_judge_afr_both "$d")"
afr_log "$d/aaab/layer-wdb_smoke-1.log" 30 29 1 "AFR_VERIFY frame=1 sc=0x1 idx=2 result=mismatch bytes=921600 first_diff=4 tol=2 px=230400 diff_px=5000 max_delta=90 flat=0 exact=0"
expect "afr both: a mismatch" no "$(chaos_judge_afr_both "$d")"
afr_log "$d/aaab/layer-wdb_smoke-1.log" 30 30 0
L "AFR_OFF dev=D0 reason=b_degraded frame=7" >> "$d/aaab/layer-wdb_smoke-1.log"
expect "afr both: AFR turned off" no "$(chaos_judge_afr_both "$d")"
d=$tmp/c5b; mkdir -p "$d/ab" "$d/aaab"
for p in ab aaab; do
  smoke_ok 3 > "$d/$p/stdout.txt"
  { topo 1 record_only 1; L "AFR_INIT dev=D0 state=off reason=hetero"; } > "$d/$p/layer-wdb_smoke-1.log"
done
expect "afr both: AFR off at init (hetero B record-only)" no "$(chaos_judge_afr_both "$d")"

# ---- c6_afr_owner -----------------------------------------------------------------------------------------------------------------
d=$tmp/c6
for p in ab aaab fullsize; do
  mkdir -p "$d/$p"; smoke_ok 3 > "$d/$p/stdout.txt"; pre "$d/$p/layer-wdb_smoke-0.log"
  afr_log "$d/$p/layer-wdb_smoke-1.log" 60 0 0
done
printf 'SMOKE_EXTENT scenario=afr_fullsize surface_kind=xcb requested=2560x1440 window=2560x1440 surface=2560x1440 match=1\n' >> "$d/fullsize/stdout.txt"
expect "afr owner good" yes "$(chaos_judge_afr_owner "$d")"
L "MIRROR_CHAOS_BUDGET cap_mb=256 used=0 peak=300000000 allocs=18 why=destroy" >> "$d/fullsize/layer-wdb_smoke-1.log"
expect "afr owner: budget over the cap" no "$(chaos_judge_afr_owner "$d")"
afr_log "$d/fullsize/layer-wdb_smoke-1.log" 60 0 0
sed -i.bak 's/surface=2560x1440/surface=1280x720/' "$d/fullsize/stdout.txt"
expect "afr owner: the full-size window was not full size" no "$(chaos_judge_afr_owner "$d")"
sed -i.bak 's/surface=1280x720/surface=2560x1440/' "$d/fullsize/stdout.txt"
afr_log "$d/ab/layer-wdb_smoke-1.log" 0 0 0
expect "afr owner: no handover" no "$(chaos_judge_afr_owner "$d")"
afr_log "$d/ab/layer-wdb_smoke-1.log" 60 0 0
{ topo 1 full; L "AFR_INIT dev=D0 state=on reason=none"; L "AFR_SWAPCHAIN sc=0x1 proxy=fail step=b_format vk=VK_ERROR_FORMAT_NOT_SUPPORTED"; } > "$d/aaab/layer-wdb_smoke-1.log"
expect "afr owner: B cannot make the proxy" no "$(chaos_judge_afr_owner "$d")"

# ---- c7_bda -----------------------------------------------------------------------------------------------------------------------
d=$tmp/c7; mkdir -p "$d"; smoke_ok 1 > "$d/stdout.txt"
topo 1 record_only 1 cross "b_exec_reason=chaos_bda_unreplayed" > "$d/layer-wdb_smoke-1.log"
expect "bda owner (cross-driver)" n/a "$(chaos_judge_bda "$d" "$d/stdout.txt")"
topo 1 full 1 cross > "$d/layer-wdb_smoke-1.log"
expect "bda cross-driver but B executing" no "$(chaos_judge_bda "$d" "$d/stdout.txt")"
topo 1 full 1 same "replay=yes/VK_SUCCESS" > "$d/layer-wdb_smoke-1.log"
expect "bda tester (same driver, replayed)" yes "$(chaos_judge_bda "$d" "$d/stdout.txt")"
topo 1 record_only 1 same "replay=no/VK_SUCCESS b_exec_reason=chaos_bda_unreplayed" > "$d/layer-wdb_smoke-1.log"
expect "bda same driver without replay" no "$(chaos_judge_bda "$d" "$d/stdout.txt")"
printf 'SMOKE_RESULT pass=0 fail=1 skip=0\n' > "$d/stdout.txt"
expect "bda scenario failed" no "$(chaos_judge_bda "$d" "$d/stdout.txt")"

# ---- the real script on a named pair (--gpu-a / --gpu-b, no --machine), through run_stage3.sh's own call line ---------------------
# The step processes are re-invoked with the machine name; "custom" was rejected there (exit 2: every step "no").
line=$(grep -m1 'WDB_CHAOS_LOGROOT=\$d bash "\$here/run_chaos.sh"' "$root/scripts/run_stage3.sh")
[ -n "$line" ] && echo "ok   run_stage3.sh's call line found" || { echo "FAIL run_stage3.sh's call line not found"; fail=1; }
mkpair() {  # mkpair <root> <driver of A> <driver of B>
  local r=$1 g
  mkdir -p "$r/bus/pci/devices" "$r/drivers/$2" "$r/drivers/$3"
  for g in 0000:03:00.0:$2 0000:74:00.0:$3; do
    mkdir -p "$r/devices/${g%:*}"; echo 0x1002 > "$r/devices/${g%:*}/vendor"
    ln -s "$r/devices/${g%:*}" "$r/bus/pci/devices/${g%:*}"; ln -s "$r/drivers/${g##*:}" "$r/devices/${g%:*}/driver"
  done
}
mkdir -p "$tmp/cbin"; printf '#!/bin/sh\nexit 0\n' > "$tmp/cbin/vkcheck"; chmod +x "$tmp/cbin/vkcheck"
via_stage3() {  # via_stage3 <name> <driver A> <driver B> <steps>: sets chaos_rc and chaos_sum
  local name=$1 d here=$root/scripts gpu_a=0000:03:00.0 gpu_b=0000:74:00.0 bin=$tmp/cbin list=$4
  d=$tmp/$name; mkdir -p "$d"; mkpair "$d/sys" "$2" "$3"
  ( cd "$tmp" && export WDB_SYSFS_ROOT=$d/sys; eval "$line" ) > "$d/console.txt" 2>&1 < /dev/null
  chaos_rc=$?
  chaos_sum=$(find "$d" -name summary.txt | head -1)
}
via_stage3 pair-same amdgpu amdgpu c_inventory,c1_no_b,c_kernel
awk '$1 == "c_inventory" && $2 == "yes"' "$chaos_sum" | grep -q . && echo "ok   named pair (same driver): c_inventory yes" || { echo "FAIL named pair: c_inventory: $(cat "$chaos_sum" 2>/dev/null; cat "$tmp/pair-same/console.txt")"; fail=1; }
awk '$1 == "c1_no_b" && $2 == "n/a"' "$chaos_sum" | grep -q . && echo "ok   named pair (same driver): c1_no_b n/a" || { echo "FAIL same-driver pair c1_no_b: $(cat "$chaos_sum")"; fail=1; }
grep -q 'exit 2 without a verdict' "$chaos_sum" && { echo "FAIL a named pair still exits 2 per step"; fail=1; }
[ "$chaos_rc" -eq 0 ] && echo "ok   named pair: no step said no, exit 0" || { echo "FAIL named pair exit $chaos_rc"; fail=1; }
grep -q 'NVRM memMap_IMPL lines' "$tmp/pair-same"/*/kernel/*.txt "$tmp/pair-same"/*/c_kernel.verdict 2>/dev/null && { echo "FAIL a RADV-only pair's kernel verdict mentions NVIDIA"; fail=1; } || echo "ok   RADV-only pair: kernel verdict does not mention NVIDIA"
# a cross-driver pair runs c1_no_b (the stub vkcheck writes no layer log: no) and the script exits 1 for it
via_stage3 pair-cross amdgpu nvidia c1_no_b,c_kernel
awk '$1 == "c1_no_b" && $2 == "no"' "$chaos_sum" | grep -q . && echo "ok   named pair (two drivers): c1_no_b runs (verdict no without a layer log)" || { echo "FAIL cross pair c1_no_b: $(cat "$chaos_sum")"; fail=1; }
[ "$chaos_rc" -eq 1 ] && echo "ok   a step that said no: exit 1" || { echo "FAIL exit $chaos_rc with a step saying no"; fail=1; }
grep -q 'NVRM memMap_IMPL lines' "$tmp/pair-cross"/*/c_kernel.verdict && echo "ok   pair with NVIDIA: kernel verdict keeps the NVIDIA note" || { echo "FAIL pair with NVIDIA lost the note"; fail=1; }
# skipped / n/a is success: the missing wdb_smoke tool skips c2_mirror
via_stage3 pair-skip amdgpu amdgpu c2_mirror
[ "$chaos_rc" -eq 0 ] && echo "ok   a skipped step (n/a) is success: exit 0" || { echo "FAIL skipped step exit $chaos_rc"; fail=1; }

[ "$fail" -eq 0 ] && echo "test-kit-chaos: PASS" || echo "test-kit-chaos: FAIL"
exit "$fail"
