#!/usr/bin/env bash
# HUD test bench on lavapipe (docs/HUD.md), modelled on test-mirror-lavapipe.sh: builds this tree and the baseline
# (WDB_HUD_BASE_REF, default db22878: the stage1 commit before the HUD) in an arm64 Debian trixie container and runs:
#
#   Step 1  unit tests (ctest)
#   Step 2  WDB_HUD unset (invariant H1): 2.1 no wdb-hud thread and no HUD_ line (recon and mirror); 2.2 the GDPA pointers are
#           identical to a WDB_HUD=log run of the same build (recon and mirror) and resolve to the same libraries as the
#           baseline; 2.3 SWAPCHAIN_CREATE usage (what the application asked for, logged by recon above the HUD) identical
#           to the baseline and to WDB_HUD=compact; with WDB_HUD unset no HUD_SWAPCHAIN, with compact usage_added=1
#   Step 3  recon equivalence: vkcube --c 3000 with WDB_HUD unset, the normalised layer log equals the baseline's (and two
#           baseline runs equal each other); with WDB_HUD=compact it equals the WDB_HUD-unset run but for its HUD_ lines
#   Step 4  fake sysfs (WDB_TEST_SYSFS_ROOT + WDB_TEST_HUD_BDF): 4.1 recon and 4.2 mirror same-device: HUD_STATS equal the
#           fixture values, the root is removed mid-run, the fields go to '-' and the process finishes; 4.3 no gpu_metrics:
#           the sysfs / hwmon / pp_dpm fall-backs; 4.4 live reload of WDB_HUD / WDB_HUD_POS through WDB_CONFIG; 4.5-4.8 an
#           NVIDIA card (vendor 0x10de) read through a fake libnvidia-ml.so.1 (<build>/nvml_stub): recon and mirror figures,
#           NVML unavailable (no library, nvmlInit_v2 failing, no device at the address: nvml:<reason>), a 4 s NVML call
#           (reason=timeout while HUD_LAYER keeps about 1 Hz)
#   Step 6  HUD-2 overlay (Xvfb 1280x720 with -fbdir: the framebuffer is an XWD file; parsed by a python3 stdlib script
#           written into the container): 6.1 wdb_smoke present_static (one clear colour, TRANSFER_DST-only swapchain:
#           usage_added=1) with WDB_HUD=full in recon and in mirror same-device (b_exec full and record_only): the HUD
#           rectangle has drawn pixels, everything else is the clear colour; 6.2 --surface-format srgb: mode=srgb, the
#           text is white (255 +- 2); 6.3 the same under the Khronos validation layer: 0 errors; 6.4 vkcube --c 1500 with
#           the HUD (recon, mirror); 6.7 runtime toggle: started with WDB_HUD=log, WDB_CONFIG switched to full mid-run:
#           the one-time WARN, and no overlay on the existing swapchain; 6.8 presents without wait semaphores under
#           sync validation: drawn, 0 errors; 6.9 33 wait semaphores: HUD_SKIP and no overlay; 6.10 oldSwapchain
#           recreates (frames 40 and 80, the old one destroyed at once) under validation, recon and mirror: drawn on the
#           new one, 0 errors; 6.11 two swapchains (two windows) in one present: the first drawn, the second untouched;
#           6.12 WDB_MODE=afr (exec owner, same device) with WDB_HUD=full, patterns ab and b, and compact with ab and b: HUD_LAYER mode=afr afr=on and
#           its afr_strip, handovers in AFR_STATS, and the frame-owner strip's cells in the framebuffer (ab: A / B colours
#           alternating, b: all B, never the forced-A colour), everything outside the panel the clear colour.
#           Not covered: a present on a queue family other than the overlay's (lavapipe has one queue family; the
#           count is printed). (The brief's 6.5 / 6.6 are steps 4 and 2.)
#           Every run reports HUD_LAYER present_cpu_p50_us / present_cpu_p99_us.
#
#   scripts/test-hud-lavapipe.sh [--steps 1,2,3,4,6] [--rebuild-image]
# Docker rules: always --rm, a hard timeout on every in-container command, a named container killed on timeout/interrupt.
# Env: WDB_LAVAPIPE_PLATFORM (linux/arm64), WDB_LAVAPIPE_BASE (debian:trixie), WDB_HUD_BUILD (build-lavapipe-hud),
#      WDB_HUD_BASE_REF (db22878), WDB_LAVAPIPE_TIMEOUT (total seconds, 3600), WDB_LAVAPIPE_DOCKER_ARGS (extra `docker run`
#      arguments, e.g. --cpus=4 -e LP_NUM_THREADS=2: LP_NUM_THREADS reaches the runs). Logs land in <build>/hud-logs/ on the host.
# The step functions are called through run_step / run_sub.
# shellcheck disable=SC2329
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_HUD_BUILD:-build-lavapipe-hud}
base_ref=${WDB_HUD_BASE_REF:-db22878}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps="1,2,3,4,6"
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
    esac
    shift
  done
  cd /src
  B=/src/$build_dir
  BB=/src/$build_dir-base  # baseline: src/ (git archive, made on the host) and build/
  logs=$B/hud-logs
  smoke=$B/tools/wdb_smoke/wdb_smoke
  probe=$B/hud_probe
  export HOME=/root
  failed=0
  rows=()
  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; step_ok=0; sub_ok=0; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  # Clean environment; the layer manifest is chosen per run through XDG_DATA_HOME (new build or baseline).
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1 ${LP_NUM_THREADS:+"LP_NUM_THREADS=$LP_NUM_THREADS"})
  new_mf=(XDG_DATA_HOME=/tmp/mf-new)
  base_mf=(XDG_DATA_HOME=/tmp/mf-base)
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | sed -n 1p | cut -d= -f2-; }

  run_step() {
    local n=$1 title=$2 fn=$3
    case ",$steps," in *",$n,"*) ;; *) return 0 ;; esac
    say "STEP $n: $title"
    step_ok=1
    local row=${#rows[@]}
    rows+=("")
    "$fn" || step_ok=0
    local res=PASS
    [ "$step_ok" -eq 1 ] || { res=FAIL; failed=1; }
    rows[row]="$n|$res|$title|"
  }
  run_sub() {
    local id=$1 title=$2; shift 2
    say "$id: $title"
    sub_ok=1; sub_note=""
    "$@" || sub_ok=0
    local res=PASS
    if [ "$sub_ok" -ne 1 ]; then res=FAIL; failed=1; step_ok=0; fi
    rows+=("  $id|$res|$title|$sub_note")
  }

  build_all() {
    say "configure + build ($build_dir)"
    to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; return 1; }
    to 3000 cmake --build "$B" >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; bad "build failed"; return 1; }
    [ -x "$smoke" ] && [ -x "$probe" ] || { bad "wdb_smoke / hud_probe not built"; return 1; }
    say "configure + build the baseline ($base_ref, layer only)"
    [ -f "$BB/src/CMakeLists.txt" ] || { bad "baseline sources missing in $BB/src"; return 1; }
    to 1500 cmake -S "$BB/src" -B "$BB/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_TESTS=OFF >/tmp/cmake-base.log 2>&1 \
      || { tail -30 /tmp/cmake-base.log; bad "baseline cmake failed"; return 1; }
    to 3000 cmake --build "$BB/build" --target layer >/tmp/build-base.log 2>&1 || { tail -30 /tmp/build-base.log; bad "baseline build failed"; return 1; }
    local d
    for d in new base; do
      mkdir -p "/tmp/mf-$d/vulkan/implicit_layer.d"
      local so=$B/libVkLayer_wdb_afr.so
      [ "$d" = base ] && so=$BB/build/libVkLayer_wdb_afr.so
      sed "s|@WDB_LIBRARY_PATH@|$so|" layer/VkLayer_wdb_afr.json.in >"/tmp/mf-$d/vulkan/implicit_layer.d/VkLayer_wdb_afr.json"
    done
    echo "built: layer, wdb_smoke, hud_probe; baseline layer $base_ref"
  }

  # probe_run <label> <mf-array-name> [ENV=VAL...] -- [hud_probe args]: stdout in $logs/<label>/stdout.txt, layer log in the same dir.
  probe_run() {
    local label=$1 mfname=$2; shift 2
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local dir=$logs/$label
    local -n mf=$mfname
    mkdir -p "$dir"
    local rc=0
    to 120 "${cenv[@]}" "${mf[@]}" WDB_LOG_DIR="$dir" "${envs[@]}" "$probe" "$@" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
    [ "$rc" -eq 0 ] || { bad "$label: hud_probe exited $rc"; tail -5 "$dir/stderr.txt"; }
    grep -q '^HUD_PROBE done' "$dir/stdout.txt" || bad "$label: hud_probe did not finish"
    return 0
  }
  layer_logs() { ls "$logs/$1"/layer-*.log 2>/dev/null; }
  hud_lines() { cat "$logs/$1"/layer-*.log 2>/dev/null | grep -E ' HUD_[A-Z]+ ' || true; }

  # ---- step 1 ------------------------------------------------------------------------------------------------------
  step1() { to 600 ctest --test-dir "$B" --output-on-failure || bad "ctest failed"; }

  # ---- step 2: H1 ------------------------------------------------------------------------------------------------
  menv=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1)
  renv=(WDB_ENABLE=1 WDB_MODE=recon)
  off_threads() {  # 2.1
    local m
    for m in recon mirror; do
      local e=("${renv[@]}"); [ "$m" = mirror ] && e=("${menv[@]}")
      probe_run "off-$m" new_mf "${e[@]}" -- --hold-ms 1500
      probe_run "log-$m" new_mf "${e[@]}" WDB_HUD=log -- --hold-ms 1500
      [ -n "$(layer_logs "off-$m")" ] || bad "off-$m: no layer log"
      grep '^THREADS' "$logs/off-$m/stdout.txt"
      if grep '^THREADS' "$logs/off-$m/stdout.txt" | grep -q 'wdb-hud'; then bad "off-$m: a wdb-hud thread exists with WDB_HUD unset"; fi
      grep '^THREADS' "$logs/log-$m/stdout.txt" | grep -q 'wdb-hud' || bad "log-$m: no wdb-hud thread with WDB_HUD=log (the check would prove nothing)"
      if [ -n "$(hud_lines "off-$m")" ]; then hud_lines "off-$m" | head -3; bad "off-$m: HUD_ lines with WDB_HUD unset"; fi
      [ -n "$(hud_lines "log-$m")" ] || bad "log-$m: no HUD_ lines with WDB_HUD=log"
    done
    sub_note="no wdb-hud thread / HUD_ line when unset (recon, mirror); both present with log"
  }
  gdpa() { grep '^GDPA ' "$logs/$1/stdout.txt"; }
  gdpa_libs() { gdpa "$1" | sed -E 's/\+0x[0-9a-f]+$//'; }
  off_gdpa() {  # 2.2
    local m
    for m in recon mirror; do
      [ "$(gdpa "off-$m" | wc -l)" -ge 20 ] || bad "off-$m: GDPA list incomplete"
      if ! diff <(gdpa "off-$m") <(gdpa "log-$m") >"$logs/gdpa-$m-off-vs-log.diff"; then
        cat "$logs/gdpa-$m-off-vs-log.diff"; bad "$m: GDPA differs between WDB_HUD unset and WDB_HUD=log"
      fi
      local e=("${renv[@]}"); [ "$m" = mirror ] && e=("${menv[@]}")
      probe_run "base-$m" base_mf "${e[@]}" -- --hold-ms 200
      if ! diff <(gdpa_libs "off-$m") <(gdpa_libs "base-$m") >"$logs/gdpa-$m-vs-base.diff"; then
        cat "$logs/gdpa-$m-vs-base.diff"; bad "$m: GDPA resolves to other libraries than with the baseline layer"
      fi
    done
    gdpa off-recon | head -4
    sub_note="$(gdpa off-recon | wc -l | tr -d ' ') entry points; same offsets unset/log, same libraries as $base_ref"
  }
  sc_usage() { cat "$logs/$1"/layer-*.log 2>/dev/null | grep -oE ' SWAPCHAIN_CREATE .*' | grep -oE ' usage=[^ ]+' | sort | uniq -c; }
  off_swapchain() {  # 2.3
    local runner=() l
    command -v xvfb-run >/dev/null 2>&1 && runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    for l in sc-base sc-off sc-compact; do
      local mf=("${new_mf[@]}") extra=()
      [ "$l" = sc-base ] && mf=("${base_mf[@]}")
      [ "$l" = sc-compact ] && extra=(WDB_HUD=compact)
      mkdir -p "$logs/$l"
      to 300 "${cenv[@]}" "${mf[@]}" "${renv[@]}" "${extra[@]}" WDB_LOG_DIR="$logs/$l" "${runner[@]}" "$smoke" --out "$logs/$l" --timeout 120 \
        --windowed --scenario present --frames 10 >"$logs/$l/stdout.txt" 2>&1 || bad "$l: wdb_smoke present failed"
    done
    sc_usage sc-base
    [ -n "$(sc_usage sc-base)" ] || bad "no SWAPCHAIN_CREATE in the baseline run"
    [ "$(sc_usage sc-off)" = "$(sc_usage sc-base)" ] || { sc_usage sc-off; bad "SWAPCHAIN_CREATE usage with WDB_HUD unset differs from the baseline"; }
    [ "$(sc_usage sc-compact)" = "$(sc_usage sc-base)" ] || { sc_usage sc-compact; bad "SWAPCHAIN_CREATE usage with WDB_HUD=compact differs (recon logs the application's request)"; }
    grep -h ' HUD_INIT ' "$logs"/sc-compact/layer-*.log | sed -n 1p | grep -q 'draw=overlay' || bad "sc-compact: no 'HUD_INIT ... draw=overlay'"
    if cat "$logs"/sc-off/layer-*.log | grep -q ' HUD_SWAPCHAIN '; then bad "sc-off: HUD_SWAPCHAIN with WDB_HUD unset"; fi
    cat "$logs"/sc-compact/layer-*.log | grep ' HUD_SWAPCHAIN ' | sed -n 1p | sed -E 's/^.* (HUD_)/\1/'
    cat "$logs"/sc-compact/layer-*.log | grep -q ' HUD_SWAPCHAIN .*usage_added=1 mode=unorm' || bad "sc-compact: no 'HUD_SWAPCHAIN ... usage_added=1 mode=unorm'"
    sub_note="$(sc_usage sc-base | awk '{print $2}' | sort -u | paste -sd, -) in base, unset and compact; compact adds COLOR_ATTACHMENT below recon"
  }
  step2() {
    run_sub 2.1 "WDB_HUD unset: no thread, no HUD_ lines" off_threads
    run_sub 2.2 "WDB_HUD unset: GDPA unchanged" off_gdpa
    run_sub 2.3 "SWAPCHAIN_CREATE usage unchanged" off_swapchain
  }

  # ---- step 3: recon equivalence ---------------------------------------------------------------------------------
  # vkcube --c 3000 (xvfb; long enough for STATS lines) in recon mode: the baseline layer twice, this build once, WDB_HUD unset. Each layer log, up to frame 120, is
  # normalised (record text only: no timestamp / thread, header, config or pci lines, no STATS lines (written once a
  # second, so where they fall among the frame records is timing); handles, pids, paths and timing values masked), kept in order, and must be identical. The two baseline runs prove the normalisation removes all
  # run-to-run noise. Then this build with WDB_HUD=compact against the WDB_HUD-unset run, its HUD_ records dropped (eqcmp
  # <a> <b> drop_hud): the sampler adds lines and nothing else. STATS counters are compared per present (see below).
  # Exact leg (eqcmp ... exact): vkcube --c 200, baseline vs this build unset vs compact, the whole log in order and the
  # count of every record type exact, so a leak of a single recorded call fails. STATS cannot be compared exactly: it
  # is written once a wall-clock second from the next call and never flushed at exit, so a 200-frame run (under a
  # second on lavapipe) has none and in a longer one the cut-off falls at a different frame each run.
  # (wdb_smoke is not used here: its scenario children leave with _exit(), so the tail of their logs is lost by a
  # varying amount.)
  eqcmp() {
    python3 - "$@" <<'PY'
import glob, os, re, sys
HDR = re.compile(r'^\d+ T\d+/\S* ')
# SIG_DEFER: ruling 47's process-start record (the SIGQUIT disposition), newer than the baseline layer and not a recorded call
SKIP = re.compile(r'^(INFO|WARN|ERROR|DEBUG) (header:|config:|pci:|STATS |SIG_DEFER )')
STATS = re.compile(r'^(INFO|WARN|ERROR|DEBUG) STATS ')
exact = 'exact' in sys.argv[3:]
# The ordered comparison stops at frame 120 (later, recon rate-limits host-sync lines by time); the exact leg's runs
# are short enough to compare whole.
ORDERED_FRAMES = 1 << 30 if exact else 120
FRAME = re.compile(r'\bframe=(\d+)')
NOT_COUNTS = {'dt_ms', 'fps', 'frame', 'outstanding', 'host_sync_lines_suppressed'}  # timing, an index, a snapshot, log rate limiting
HUD = re.compile(r'^(INFO|WARN|ERROR|DEBUG) HUD_[A-Z]+ ')
drop_hud = 'drop_hud' in sys.argv[3:]
dropped = 0
SUBS = [(re.compile(r'0x[0-9a-fA-F]+'), '0x?'),
        (re.compile(r'\b(pid|tid|fps|hz|ms|ns|us|\w+_ms|\w+_us|\w+_ns)=[0-9.]+'), r'\1=?'),
        (re.compile(r'/(tmp|src)/\S*'), '/?'), (re.compile(r'layer-\S*\.log'), 'layer-?.log')]
def counters(rec):
    # The counts of one STATS record (per interval): every numeric field but the timing / index / snapshot ones; the
    # per-queue and per-thread lists (queues=Q0:n,... threads=T<tid>/<name>:n,...) summed.
    out = {}
    for tok in rec.split()[2:]:
        k, _, v = tok.partition('=')
        if not k or k in NOT_COUNTS:
            continue
        if re.fullmatch(r'\d+', v):
            out[k] = int(v)
        elif ':' in v:
            out[k] = sum(int(x) for x in re.findall(r':(\d+)', v))
    return out
def norm(path):
    global dropped
    out = []
    last_stats = None
    ordered = True
    for line in open(path, errors='replace'):
        m = HDR.match(line)
        if not line.endswith('\n') or not m:
            break
        rec = line[m.end():].rstrip('\n')
        if STATS.match(rec):
            c = counters(rec)
            last_stats = c if last_stats is None else {k: last_stats.get(k, 0) + c.get(k, 0) for k in set(last_stats) | set(c)}
        if SKIP.match(rec):
            continue
        fm = FRAME.search(rec)
        if fm and int(fm.group(1)) >= ORDERED_FRAMES:
            ordered = False
        if not ordered:
            continue
        if drop_hud and HUD.match(rec):
            dropped += 1
            continue
        for r, s in SUBS:
            rec = r.sub(s, rec)
        out.append(rec)
    return out, last_stats
def logs(d):
    return sorted(glob.glob(os.path.join(d, 'layer-*.log')), key=lambda p: int(re.search(r'-(\d+)\.log$', p).group(1)))
a, b = logs(sys.argv[1]), logs(sys.argv[2])
bad = len(a) != len(b) or not a
for x, y in zip(a, b):
    (nx, sx), (ny, sy) = norm(x), norm(y)
    diffs = [i for i in range(min(len(nx), len(ny))) if nx[i] != ny[i]]
    print(f'  {os.path.basename(x)} {len(nx)} records, {os.path.basename(y)} {len(ny)} records, differing {len(diffs)}')
    bad = bad or bool(diffs) or len(nx) != len(ny)
    for i in diffs[:10]:
        print('    <', nx[i]); print('    >', ny[i])
    if exact:
        # Every record type counted over the whole run, exactly (one leaked call is one more record).
        kind = lambda r: r.split()[1] if len(r.split()) > 1 else r
        cx, cy = {}, {}
        for r in nx: cx[kind(r)] = cx.get(kind(r), 0) + 1
        for r in ny: cy[kind(r)] = cy.get(kind(r), 0) + 1
        kd = sorted(k for k in set(cx) | set(cy) if cx.get(k, 0) != cy.get(k, 0))
        print(f'  record counts: {len(cx)} types (SUBMIT {cx.get("SUBMIT", 0)}, PRESENT {cx.get("PRESENT", 0)}, ACQUIRE {cx.get("ACQUIRE", 0)}), '
              f'differing {len(kd)}' + ''.join(f'; {k}: {cx.get(k, 0)} vs {cy.get(k, 0)}' for k in kd))
        bad = bad or bool(kd)
        continue
    # The STATS lines are out of the ordered comparison. Their counters are per interval and the last interval is never
    # written, so the totals depend on timing; per present they do not: every counter summed over all STATS lines,
    # divided by the presents summed likewise, must match within the edge of one interval (3 / presents: a run's cut-off
    # and the call that triggers each line move a counter by up to one per line). HUD work counted by recon once per
    # present moves a ratio by 1; smaller leaks are the exact leg's.
    px, py = (sx or {}).get('presents', 0), (sy or {}).get('presents', 0)
    if min(px, py) < 100:
        print(f'  STATS: too few presents counted ({px}, {py}): the run was too short for a STATS line')
        bad = True
    else:
        tol = 3.0 / min(px, py)
        cdiff = sorted(k for k in set(sx) | set(sy) if abs(sx.get(k, 0) / px - sy.get(k, 0) / py) > tol)
        print(f'  STATS per present: {len(sx)} counters over {px} / {py} presents, differing {len(cdiff)}'
              + ''.join(f'; {k}: {sx.get(k, 0) / px:.3f} vs {sy.get(k, 0) / py:.3f}' for k in cdiff))
        bad = bad or bool(cdiff)
if drop_hud:
    print(f'  HUD_ records dropped: {dropped}')
    bad = bad or dropped == 0  # no HUD_ line at all: the comparison would prove nothing
sys.exit(1 if bad else 0)
PY
  }
  step3() {
    local l runner=()
    command -v xvfb-run >/dev/null 2>&1 || { bad "xvfb-run missing: vkcube cannot run"; return 0; }
    runner=(xvfb-run -a -s "-screen 0 1280x720x24")
    for l in eq-base eq-base2 eq-new eq-compact; do
      local mf=("${new_mf[@]}") hud=()
      case $l in eq-base*) mf=("${base_mf[@]}") ;; eq-compact) hud=(WDB_HUD=compact) ;; esac
      mkdir -p "$logs/$l"
      to 300 "${cenv[@]}" "${mf[@]}" "${renv[@]}" "${hud[@]}" WDB_LOG_DIR="$logs/$l" "${runner[@]}" vkcube --c 3000 >"$logs/$l/stdout.txt" 2>&1 \
        || bad "$l: vkcube exited non-zero"
    done
    echo "noise check (baseline vs baseline):"
    eqcmp "$logs/eq-base" "$logs/eq-base2" || bad "two baseline runs differ after normalisation: the equivalence check cannot be trusted"
    echo "equivalence ($base_ref vs this build, WDB_HUD unset):"
    eqcmp "$logs/eq-base" "$logs/eq-new" || bad "recon logs differ from the baseline"
    echo "equivalence (this build: WDB_HUD unset vs WDB_HUD=compact without its HUD_ lines):"
    eqcmp "$logs/eq-new" "$logs/eq-compact" drop_hud || bad "WDB_HUD=compact changes the recon log beyond its HUD_ lines (or has none)"
    # Negative check, the smallest leak the per-present comparison is meant to catch: one extra submit per present
    # (submits += presents on every STATS line) in a copy of the compact run.
    local f
    rm -rf "$logs/eq-tamper"
    cp -r "$logs/eq-compact" "$logs/eq-tamper"
    for f in "$logs"/eq-tamper/layer-*.log; do
      python3 - "$f" <<'PY'
import re, sys
p = sys.argv[1]
out = []
for line in open(p, errors='replace'):
    if ' STATS ' in line:
        n = int(re.search(r' presents=(\d+)', line).group(1))
        line = re.sub(r' submits=(\d+)', lambda m: f' submits={int(m.group(1)) + n}', line, count=1)
    out.append(line)
open(p, 'w').writelines(out)
PY
    done
    echo "negative check (compact vs a copy with submits +1 per present; must differ):"
    if eqcmp "$logs/eq-compact" "$logs/eq-tamper"; then
      bad "the STATS counter comparison did not catch one extra submit per present"
    else
      echo "  caught"
    fi
    # Exact leg: a fixed 200-frame run, whole log in order, every record type counted exactly.
    for l in ex-base ex-base2 ex-new ex-compact; do
      local mf=("${new_mf[@]}") hud=()
      case $l in ex-base*) mf=("${base_mf[@]}") ;; ex-compact) hud=(WDB_HUD=compact) ;; esac
      mkdir -p "$logs/$l"
      to 300 "${cenv[@]}" "${mf[@]}" "${renv[@]}" "${hud[@]}" WDB_LOG_DIR="$logs/$l" "${runner[@]}" vkcube --c 200 >"$logs/$l/stdout.txt" 2>&1 \
        || bad "$l: vkcube exited non-zero"
    done
    echo "exact, 200 frames: noise check (baseline vs baseline):"
    eqcmp "$logs/ex-base" "$logs/ex-base2" exact || bad "exact leg: two baseline runs differ"
    echo "exact, 200 frames: $base_ref vs this build, WDB_HUD unset:"
    eqcmp "$logs/ex-base" "$logs/ex-new" exact || bad "exact leg: recon records differ from the baseline"
    echo "exact, 200 frames: this build, WDB_HUD unset vs compact without its HUD_ lines:"
    eqcmp "$logs/ex-new" "$logs/ex-compact" exact drop_hud || bad "exact leg: WDB_HUD=compact changes recon's records"
    # Negative check: a single leaked call (one SUBMIT record more) must fail the exact leg.
    rm -rf "$logs/ex-tamper"
    cp -r "$logs/ex-compact" "$logs/ex-tamper"
    for f in "$logs"/ex-tamper/layer-*.log; do
      awk '{print} / SUBMIT / && !d {print; d = 1}' "$f" >"$f.tmp" && mv "$f.tmp" "$f"
    done
    echo "negative check, exact leg (compact vs a copy with one SUBMIT record more; must differ):"
    if eqcmp "$logs/ex-compact" "$logs/ex-tamper" exact drop_hud; then
      bad "the exact leg did not catch one extra submit"
    else
      echo "  caught"
    fi
    sub_note=""
  }

  # ---- step 4: fake sysfs ----------------------------------------------------------------------------------------------
  bdf=0000:03:00.0
  # make_tree <root> <with gpu_metrics: 1|0>: one AMD card with the fixture values (tests/unit/fixtures/hud/README.md).
  make_tree() {
    local t=$1 metrics=$2 d hw
    rm -rf "$t"
    d=$t/bus/pci/devices/$bdf; hw=$d/hwmon/hwmon3
    mkdir -p "$hw"
    echo 0x030000 >"$d/class"; echo 0x1002 >"$d/vendor"; echo 0x7550 >"$d/device"; echo 1 >"$d/boot_vga"
    [ "$metrics" = 1 ] && cp tests/unit/fixtures/hud/gpu_metrics_v1_3.bin "$d/gpu_metrics"
    echo 91 >"$d/gpu_busy_percent"
    echo 4294967296 >"$d/mem_info_vram_used"; echo 17163091968 >"$d/mem_info_vram_total"
    printf '0: 500Mhz\n1: 1200Mhz\n2: 2970Mhz *\n' >"$d/pp_dpm_sclk"
    printf '0: 96Mhz\n1: 456Mhz\n2: 1124Mhz *\n' >"$d/pp_dpm_mclk"
    echo amdgpu >"$hw/name"
    echo edge >"$hw/temp1_label"; echo 54000 >"$hw/temp1_input"
    echo junction >"$hw/temp2_label"; echo 70000 >"$hw/temp2_input"
    echo mem >"$hw/temp3_label"; echo 66000 >"$hw/temp3_input"
    echo 230000000 >"$hw/power1_input"; echo 1600 >"$hw/fan1_input"
  }
  # expect_stats <label> <gpu> <expected "k=v ..."> : the first HUD_STATS line of that gpu carries every k=v.
  expect_stats() {
    local label=$1 gpu=$2 want=$3 line kv k
    line=$(hud_lines "$label" | grep -E " HUD_STATS gpu=$gpu " | sed -n 1p | sed -E 's/^.* HUD_STATS /HUD_STATS /')
    echo "first: $line"
    [ -n "$line" ] || { bad "$label: no HUD_STATS gpu=$gpu"; return 0; }
    for kv in $want; do
      k=${kv%%=*}
      [ "$(field "$line" "$k")" = "${kv#*=}" ] || bad "$label gpu=$gpu: $k=$(field "$line" "$k"), expected ${kv#*=}"
    done
  }
  # expect_gone <label> <gpu>: after the root was removed, the last HUD_STATS line of that gpu shows '-' for every sysfs field.
  expect_gone() {
    local label=$1 gpu=$2 line k
    grep -q '^REMOVED .* rc=0' "$logs/$label/stdout.txt" || bad "$label: the fake root was not removed"
    line=$(hud_lines "$label" | grep -E " HUD_STATS gpu=$gpu " | tail -1 | sed -E 's/^.* HUD_STATS /HUD_STATS /')
    echo "last:  $line"
    [ "$(field "$line" src)" = none ] || bad "$label gpu=$gpu: src=$(field "$line" src) after the root was removed, expected none"
    for k in busy gfx_act umc_act sclk_mhz mclk_mhz vram_used_mib vram_total_mib t_edge_c t_junc_c t_mem_c power_w fan_rpm throttle link stale_ms; do
      [ "$(field "$line" "$k")" = - ] || bad "$label gpu=$gpu: $k=$(field "$line" "$k") after the root was removed, expected -"
    done
    hud_lines "$label" | grep -q " HUD_SOURCE gpu=$gpu .*reason=gone" || bad "$label: no HUD_SOURCE ... reason=gone"
  }
  want_metrics="bdf=$bdf src=metrics busy=91 gfx_act=87 umc_act=34 sclk_mhz=2510 mclk_mhz=1258 vram_used_mib=4096 vram_total_mib=16368 t_edge_c=54 t_junc_c=70 t_mem_c=66 power_w=230.0 fan_rpm=1600 throttle=0x00000004 link=x16@16.0 proc_src=none"
  want_sysfs="bdf=$bdf src=sysfs busy=91 gfx_act=- umc_act=- sclk_mhz=2970 mclk_mhz=1124 vram_used_mib=4096 vram_total_mib=16368 t_edge_c=54 t_junc_c=70 t_mem_c=66 power_w=230.0 fan_rpm=1600 throttle=- link=-"
  henv=(WDB_HUD=log WDB_HUD_PERIOD_MS=100 "WDB_TEST_HUD_BDF=A=$bdf")
  fake_recon() {  # 4.1
    local t=/tmp/fake-recon
    make_tree "$t" 1
    probe_run fake-recon new_mf "${renv[@]}" "${henv[@]}" WDB_TEST_SYSFS_ROOT="$t" -- --hold-ms 6000 --remove-dir "$t" --remove-after-ms 2500
    expect_stats fake-recon A "$want_metrics"
    expect_gone fake-recon A
    hud_lines fake-recon | grep -E ' HUD_(INIT|DEVICE|THREAD) ' | sed -E 's/^.* (HUD_)/\1/'
    hud_lines fake-recon | grep ' HUD_LAYER ' | sed -n 1p | grep -q 'mode=recon .*budget_pct=100 hud_draw=log' || bad "fake-recon: HUD_LAYER is not mode=recon budget_pct=100 hud_draw=log"
    sub_note="$(hud_lines fake-recon | grep -c ' HUD_STATS ') HUD_STATS lines"
  }
  fake_mirror() {  # 4.2
    local t=/tmp/fake-mirror
    make_tree "$t" 1
    probe_run fake-mirror new_mf "${menv[@]}" "${henv[@]}" WDB_TEST_SYSFS_ROOT="$t" -- --hold-ms 6000 --remove-dir "$t" --remove-after-ms 2500
    expect_stats fake-mirror A "$want_metrics"
    expect_stats fake-mirror B "${want_metrics/proc_src=none/proc_src==A}"
    expect_gone fake-mirror A
    hud_lines fake-mirror | grep ' HUD_LAYER ' | sed -n 1p | sed -E 's/^.* (HUD_)/\1/'
    hud_lines fake-mirror | grep ' HUD_LAYER ' | sed -n 1p | grep -qE 'mode=mirror topo=[A-Za-z_]+ b_exec=[a-z_]+ host_rung=[a-z_]+ dirty=[a-z_]+ b_state=healthy degrade_events=0 ' \
      || bad "fake-mirror: HUD_LAYER does not carry the mirror state"
    sub_note="A and B (B proc columns =A)"
  }
  fake_sysfs_only() {  # 4.3
    local t=/tmp/fake-nometrics
    make_tree "$t" 0
    probe_run fake-nometrics new_mf "${renv[@]}" "${henv[@]}" WDB_TEST_SYSFS_ROOT="$t" -- --hold-ms 1500
    expect_stats fake-nometrics A "$want_sysfs"
    hud_lines fake-nometrics | grep -q 'HUD_SOURCE gpu=A bdf=0000:03:00.0 src=gpu_metrics state=unavailable reason=open:ENOENT' || bad "fake-nometrics: no gpu_metrics unavailable line"
    hud_lines fake-nometrics | grep -q 'src=pp_dpm_sclk state=ok' || bad "fake-nometrics: pp_dpm_sclk was not used"
  }
  fake_reload() {  # 4.4
    # The layer reads WDB_CONFIG only from a directory no other user can write (config.h): not straight from /tmp (1777).
    local t=/tmp/fake-reload cfg=/tmp/wdb-hud-conf/hud-reload.conf
    install -d -m 0755 /tmp/wdb-hud-conf
    make_tree "$t" 1
    printf 'WDB_HUD=log\n' >"$cfg"
    ( sleep 2; printf 'WDB_HUD=full\nWDB_HUD_POS=bottom-left\nWDB_HUD_SCALE=2\n' >"$cfg" ) &
    local w=$!
    probe_run fake-reload new_mf "${renv[@]}" WDB_HUD_PERIOD_MS=100 "WDB_TEST_HUD_BDF=A=$bdf" WDB_TEST_SYSFS_ROOT="$t" WDB_CONFIG="$cfg" -- --hold-ms 4500
    wait "$w" || true
    hud_lines fake-reload | grep ' HUD_CONFIG ' | sed -E 's/^.* (HUD_)/\1/'
    hud_lines fake-reload | grep -q ' HUD_CONFIG source=reload hud=full pos=bottom-left scale=2' || bad "fake-reload: no HUD_CONFIG reload line"
    hud_lines fake-reload | grep ' HUD_LAYER ' | sed -n 1p | grep -q 'hud_draw=log' || bad "fake-reload: first HUD_LAYER is not hud_draw=log"
    hud_lines fake-reload | grep ' HUD_LAYER ' | tail -1 | grep -q 'hud_draw=full' || bad "fake-reload: last HUD_LAYER is not hud_draw=full"
  }
  # NVIDIA (docs/HUD.md "NVIDIA: NVML"): a vendor-0x10de card in the fake tree, read through the fake libnvidia-ml.so.1
  # (<build>/nvml_stub, tests/nvml_stub/nvml_stub.c) on LD_LIBRARY_PATH.
  nvbdf=0000:0b:00.0
  make_nv_tree() {
    local t=$1 d
    rm -rf "$t"
    d=$t/bus/pci/devices/$nvbdf
    mkdir -p "$d"
    echo 0x030000 >"$d/class"; echo 0x10de >"$d/vendor"; echo 0x2c02 >"$d/device"; echo 0 >"$d/boot_vga"
  }
  nvenv=(WDB_HUD=log WDB_HUD_PERIOD_MS=100 "WDB_TEST_HUD_BDF=A=$nvbdf")
  want_nvml="bdf=$nvbdf src=nvml busy=97 gfx_act=- umc_act=41 sclk_mhz=2737 mclk_mhz=15001 vram_used_mib=3072 vram_total_mib=16303 t_edge_c=- t_junc_c=- t_mem_c=- power_w=301.5 fan_rpm=- throttle=- link=- proc_src=nvml proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=512 t_gpu_c=62 fan_pct=45"
  # nv_no_amd <label>: none of the amdgpu sources is opened or logged for an NVIDIA card.
  nv_no_amd() {
    if hud_lines "$1" | grep -qE ' HUD_SOURCE .* src=(gpu_metrics|gpu_busy_percent|mem_info_|pp_dpm_|hwmon_|fdinfo)'; then
      bad "$1: amdgpu sources logged for an NVIDIA card"
    fi
  }
  nvml_ok() {  # 4.5
    local t=/tmp/fake-nv
    make_nv_tree "$t"
    probe_run nv-ok new_mf "${renv[@]}" "${nvenv[@]}" WDB_TEST_SYSFS_ROOT="$t" "LD_LIBRARY_PATH=$B/nvml_stub" -- --hold-ms 2000
    hud_lines nv-ok | grep -E ' HUD_SOURCE ' | sed -E 's/^.* (HUD_)/\1/'
    expect_stats nv-ok A "$want_nvml"
    hud_lines nv-ok | grep -q "HUD_SOURCE gpu=A bdf=$nvbdf src=nvml state=ok" || bad "nv-ok: no src=nvml state=ok"
    # The stub does not export the compute-process query: the graphics list alone gives proc_vram_mib.
    hud_lines nv-ok | grep -q "src=nvml_proc state=ok" || bad "nv-ok: nvml_proc not ok"
    nv_no_amd nv-ok
    sub_note="$(hud_lines nv-ok | grep -c ' HUD_STATS ') HUD_STATS lines"
  }
  nvml_mirror() {  # 4.6
    local t=/tmp/fake-nv-mirror
    make_nv_tree "$t"
    probe_run nv-mirror new_mf "${menv[@]}" "${nvenv[@]}" WDB_TEST_SYSFS_ROOT="$t" "LD_LIBRARY_PATH=$B/nvml_stub" -- --hold-ms 2000
    expect_stats nv-mirror A "$want_nvml"
    expect_stats nv-mirror B "${want_nvml/proc_src=nvml proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=512/proc_src==A proc_gfx_pct==A proc_cmp_pct==A proc_vram_mib==A}"
    nv_no_amd nv-mirror
  }
  nvml_unavailable() {  # 4.7
    local t=/tmp/fake-nv-un c reason
    make_nv_tree "$t"
    for c in "nolib:dlopen_failed:" "init:init_driver_not_loaded:WDB_NVML_STUB_INIT_RC=9" "nodev:no_device_not_found:WDB_NVML_STUB_BDF=0000:0c:00.0"; do
      local name=${c%%:*} rest=${c#*:}
      reason=${rest%%:*}
      local extra=${rest#*:} lp=$B/nvml_stub
      [ "$name" = nolib ] && lp=/nonexistent
      local e=("${renv[@]}" "${nvenv[@]}" WDB_TEST_SYSFS_ROOT="$t" "LD_LIBRARY_PATH=$lp")
      [ -n "$extra" ] && e+=("$extra")
      probe_run "nv-$name" new_mf "${e[@]}" -- --hold-ms 1500
      hud_lines "nv-$name" | grep -E ' HUD_SOURCE ' | sed -E 's/^.* (HUD_)/\1/'
      hud_lines "nv-$name" | grep -q "HUD_SOURCE gpu=A bdf=$nvbdf src=nvml state=unavailable reason=$reason\$" \
        || bad "nv-$name: no src=nvml state=unavailable reason=$reason"
      expect_stats "nv-$name" A "src=none busy=- sclk_mhz=- vram_used_mib=- power_w=- proc_src=none t_gpu_c=- fan_pct=- stale_ms=-"
      nv_no_amd "nv-$name"
    done
    sub_note="dlopen_failed, init_driver_not_loaded, no_device_not_found"
  }
  nvml_hang() {  # 4.8
    # Every NVML utilisation call takes 4 s: the source goes unavailable (timeout) and the sampler keeps its pace.
    local t=/tmp/fake-nv-hang n
    make_nv_tree "$t"
    probe_run nv-hang new_mf "${renv[@]}" "${nvenv[@]}" WDB_TEST_SYSFS_ROOT="$t" "LD_LIBRARY_PATH=$B/nvml_stub" WDB_NVML_STUB_HANG_MS=4000 -- --hold-ms 6000
    hud_lines nv-hang | grep -E ' HUD_SOURCE ' | sed -E 's/^.* (HUD_)/\1/'
    hud_lines nv-hang | grep -q "src=nvml state=unavailable reason=timeout" || bad "nv-hang: no reason=timeout"
    # About one HUD_LAYER a second for the 6 s hold: a stalled sampler would log one per NVML answer (4 s).
    n=$(hud_lines nv-hang | grep -c ' HUD_LAYER ')
    echo "HUD_LAYER lines in 6 s: $n"
    [ "$n" -ge 4 ] || bad "nv-hang: $n HUD_LAYER lines in 6 s: the sampler waited on NVML"
    # The 4 s answer still arrives and is used.
    hud_lines nv-hang | grep -q ' HUD_STATS gpu=A .* src=nvml busy=97 ' || bad "nv-hang: the slow answer was never used"
    sub_note="$n HUD_LAYER lines in 6 s"
  }
  step4() {
    run_sub 4.1 "recon: fixture values, root removed mid-run" fake_recon
    run_sub 4.2 "mirror same-device: fixture values, root removed" fake_mirror
    run_sub 4.3 "no gpu_metrics: sysfs / hwmon / pp_dpm fall-backs" fake_sysfs_only
    run_sub 4.4 "live reload through WDB_CONFIG" fake_reload
    run_sub 4.5 "NVIDIA recon: NVML figures (fake libnvidia-ml)" nvml_ok
    run_sub 4.6 "NVIDIA mirror same-device: A and B (=A)" nvml_mirror
    run_sub 4.7 "NVIDIA, NVML unavailable: nvml:<reason>" nvml_unavailable
    run_sub 4.8 "NVIDIA, NVML hangs: timeout, sampler keeps pace" nvml_hang
  }

  # ---- step 6: HUD-2 overlay -------------------------------------------------------------------------------------------
  shot_py=/tmp/hudshot.py
  # The XWD reader and checker (python3 stdlib; lives in the test container only). Reads Xvfb's -fbdir framebuffer
  # (an XWD file), crops the smoke window (640x360 at the origin: no window manager), writes the crop as a PNG and checks:
  # every pixel outside the HUD rectangle equals the clear colour (taken at the window's bottom-left, compared with
  # --expect-clear), and inside it at least --min-drawn pixels differ from it (--none: none may). --min-white: pixels
  # within 2 of 255 in all channels (the text). --strip x,y,n,scale --strip-expect ab|b: the AFR frame-owner strip, n cells
# from (x, y) (the strip row's top-left), each sampled at the centre of its 7x8 block and classified by the palette's
# strip colours (A cyan 110,200,245; B green 90,220,110; forced-A yellow 245,200,70; within 3).
  cat >"$shot_py" <<'PY'
import struct, sys, zlib, argparse
ap = argparse.ArgumentParser()
ap.add_argument('xwd'); ap.add_argument('png')
ap.add_argument('--win', default='640x360'); ap.add_argument('--rect', default='272,0,640,168')
ap.add_argument('--expect-clear', default=''); ap.add_argument('--min-drawn', type=int, default=0)
ap.add_argument('--none', action='store_true'); ap.add_argument('--min-white', type=int, default=0)
ap.add_argument('--strip', default=''); ap.add_argument('--strip-expect', default='')
a = ap.parse_args()
d = open(a.xwd, 'rb').read()
for order in ('>', '<'):
    h = struct.unpack(order + '25I', d[:100])
    if h[1] == 7: break
else:
    sys.exit('not an XWD v7 file')
hsize, ver, fmt, depth, W, H, xoff, border, bunit, bbo, bpad, bpp, bpl, vclass, rm, gm, bm, bprgb, cmapn, ncolors = h[:20]
off = hsize + ncolors * 12
px_order = '<' if border == 0 else '>'
def shift(m): return (m & -m).bit_length() - 1
rs, gs, bs = shift(rm), shift(gm), shift(bm)
ww, wh = map(int, a.win.split('x'))
def pix(x, y):
    o = off + y * bpl + x * (bpp // 8)
    v = struct.unpack(px_order + 'I', d[o:o + 4])[0] if bpp == 32 else int.from_bytes(d[o:o + 3], 'little' if border == 0 else 'big')
    return ((v & rm) >> rs, (v & gm) >> gs, (v & bm) >> bs)
x0, y0, x1, y1 = map(int, a.rect.split(','))
clear = pix(4, wh - 4)
rows, drawn, white, outside_bad, first_bad = [], 0, 0, 0, None
for y in range(wh):
    row = bytearray(b'\0')
    for x in range(ww):
        p = pix(x, y)
        row += bytes(p)
        inside = x0 <= x < x1 and y0 <= y < y1
        if p != clear:
            if inside: drawn += 1
            else:
                outside_bad += 1
                first_bad = first_bad or (x, y, p)
        if inside and min(p) >= 253: white += 1
    rows.append(bytes(row))
def chunk(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
open(a.png, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', ww, wh, 8, 2, 0, 0, 0))
                        + chunk(b'IDAT', zlib.compress(b''.join(rows), 9)) + chunk(b'IEND', b''))
print(f'SHOT screen={W}x{H} window={ww}x{wh} rect={a.rect} clear={clear[0]},{clear[1]},{clear[2]} drawn={drawn} white={white} '
      f'outside_differs={outside_bad} first_outside={first_bad} png={a.png}')
ok = outside_bad == 0
if a.expect_clear:
    e = tuple(map(int, a.expect_clear.split(',')))
    ok = ok and all(abs(c - x) <= 2 for c, x in zip(clear, e))
    if not all(abs(c - x) <= 2 for c, x in zip(clear, e)): print(f'clear colour {clear} is not {e} +- 2')
ok = ok and (drawn == 0 if a.none else drawn >= a.min_drawn) and white >= a.min_white
if a.strip:
    sx, sy, sn, ss = map(int, a.strip.split(','))
    pal = {'a': (110, 200, 245), 'b': (90, 220, 110), 'f': (245, 200, 70)}
    cells = ''
    for c in range(sn):
        p = pix(sx + c * 8 * ss + 3 * ss + ss // 2, sy + 5 * ss)
        cells += next((k for k, v in pal.items() if all(abs(x - y) <= 3 for x, y in zip(p, v))), '?')
    print(f'STRIP cells={cells}')
    if a.strip_expect == 'b':
        sok = cells == 'b' * sn
    elif a.strip_expect == 'ab':
        sok = set(cells) <= {'a', 'b'} and all(cells[i] != cells[i + 1] for i in range(sn - 1))
    else:
        sok = '?' not in cells
    if not sok: print(f'strip is not pattern {a.strip_expect}: {cells}')
    ok = ok and sok
sys.exit(0 if ok else 1)
PY
  # shot_run <label> [ENV=VAL...] -- [wdb_smoke args]: present_static for --frames 240 (~4 s) in Xvfb with -fbdir; the
  # framebuffer is copied 1.5 s after "present_static: steady" (the hook named by $shot_hook, if any, runs first).
  shot_hook=""
  shot_run() {
    local label=$1; shift
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local dir=$logs/$label fb=/tmp/fb-$label rc=0 _
    mkdir -p "$dir" "$fb"
    rm -f "$fb"/*
    to 300 "${cenv[@]}" "${new_mf[@]}" WDB_LOG_DIR="$dir" "${envs[@]}" xvfb-run -a -s "-screen 0 1280x720x24 -fbdir $fb" \
      "$smoke" --out "$dir" --timeout 200 --windowed --scenario present_static --frames 240 --width 640 --height 360 "$@" >"$dir/stdout.txt" 2>&1 &
    local pid=$!
    for _ in $(seq 1 900); do
      grep -q 'present_static: steady' "$dir/stdout.txt" 2>/dev/null && break
      kill -0 "$pid" 2>/dev/null || break
      sleep 0.1
    done
    [ -n "$shot_hook" ] && "$shot_hook"
    sleep 1.5
    cp "$fb/Xvfb_screen0" "$dir/screen.xwd" 2>/dev/null || bad "$label: no Xvfb framebuffer file"
    wait "$pid" || rc=$?
    grep -E '^(SMOKE scenario=present_static|present_static: clear|swapchain:|VALIDATION|  )' "$dir/stdout.txt" | cut -c1-300 || true
    [ "$rc" -eq 0 ] || bad "$label: wdb_smoke present_static exited $rc"
    grep -q '^SMOKE scenario=present_static result=pass' "$dir/stdout.txt" || bad "$label: present_static did not pass"
  }
  hud_log() { cat "$logs/$1"/layer-*.log 2>/dev/null | grep -E " $2 " | sed -E "s/^.* ($2 )/\1/"; }
  # present_cost <label>: the last HUD_LAYER present-path figures of a run (into $cost_rows).
  cost_rows=()
  present_cost() {
    local l
    l=$(hud_log "$1" HUD_LAYER | grep -v 'present_cpu_p50_us=-' | tail -1)
    [ -n "$l" ] || { bad "$1: no HUD_LAYER with present_cpu figures"; return 0; }
    cost_rows+=("$1 cpu_p50_us=$(field "$l" present_cpu_p50_us) cpu_p99_us=$(field "$l" present_cpu_p99_us) submit_p50_us=$(field "$l" present_submit_p50_us) submit_p99_us=$(field "$l" present_submit_p99_us) presents/s=$(field "$l" presents) fps=$(field "$l" fps)")
    echo "cost: ${cost_rows[-1]}"
  }
  # check_shot <label> <python args...>
  check_shot() {
    local label=$1; shift
    [ -f "$logs/$label/screen.xwd" ] || return 0
    python3 "$shot_py" "$logs/$label/screen.xwd" "$logs/$label/screen.png" "$@" || bad "$label: screenshot check failed"
  }
  hud_env=(WDB_HUD=full WDB_HUD_PERIOD_MS=100)
  shots_unorm() {  # 6.1
    local l
    shot_run shot-recon "${renv[@]}" "${hud_env[@]}" --
    shot_run shot-mirror-full "${menv[@]}" WDB_TEST_B_EXEC=full "${hud_env[@]}" --
    shot_run shot-mirror-ronly "${menv[@]}" WDB_TEST_B_EXEC=record_only "${hud_env[@]}" --
    for l in shot-recon shot-mirror-full shot-mirror-ronly; do
      hud_log "$l" HUD_SWAPCHAIN | sed -n 1p
      hud_log "$l" HUD_SWAPCHAIN | grep -q 'usage_added=1 mode=unorm' || bad "$l: no 'HUD_SWAPCHAIN ... usage_added=1 mode=unorm'"
      check_shot "$l" --expect-clear 64,128,191 --min-drawn 20000 --min-white 200
      present_cost "$l"
    done
    hud_log shot-mirror-ronly HUD_LAYER | tail -1 | grep -q 'b_exec=record_only' || bad "shot-mirror-ronly: HUD_LAYER is not b_exec=record_only"
    hud_log shot-mirror-full HUD_LAYER | tail -1 | grep -q 'b_state=healthy' || bad "shot-mirror-full: B is not healthy"
    if cat "$logs"/shot-mirror-*/layer-*.log | grep -E 'MIRROR_STATS' | tail -2 | grep -qE 'b_calls_after_degrade=[1-9]'; then bad "mirror: b_calls_after_degrade > 0"; fi
    sub_note="drawn in the HUD rectangle only (recon, mirror full, mirror record_only)"
  }
  shots_srgb() {  # 6.2
    shot_run shot-srgb "${renv[@]}" "${hud_env[@]}" -- --surface-format srgb
    hud_log shot-srgb HUD_SWAPCHAIN | sed -n 1p
    hud_log shot-srgb HUD_SWAPCHAIN | grep -q 'format=VK_FORMAT_[BR]8G8R8A8_SRGB .*usage_added=1 mode=srgb' || bad "shot-srgb: no sRGB HUD_SWAPCHAIN"
    check_shot shot-srgb --expect-clear 137,188,225 --min-drawn 20000 --min-white 200
    present_cost shot-srgb
    sub_note="mode=srgb, white text 255 +- 2"
  }
  shots_vvl() {  # 6.3
    if [ ! -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then bad "vulkan-validationlayers is not installed in the image"; return 0; fi
    local vvl=(VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT VK_LOADER_DEBUG=layer) l
    shot_run vvl-recon "${renv[@]}" "${hud_env[@]}" "${vvl[@]}" --
    shot_run vvl-mirror "${menv[@]}" "${hud_env[@]}" "${vvl[@]}" --
    for l in vvl-recon vvl-mirror; do
      grep -q '^DIAG vvl_loaded=1' "$logs/$l/stdout.txt" || bad "$l: the validation layer is not loaded"
      if grep -E 'val_errors=[1-9]|^VALIDATION .*errors=[1-9]' "$logs/$l/stdout.txt"; then bad "$l: validation errors"; fi
      hud_log "$l" HUD_SWAPCHAIN | grep -q 'mode=unorm' || bad "$l: the overlay was not set up"
      echo "device layer call stack (application first): $(device_stack "$l" | paste -sd' ' -)"
      # The HUD's own calls are validated only when the validation layer sits below WDB (implicit layers go first).
      device_stack "$l" | grep -E 'WDB|validation' | sed -n 1p | grep -q WDB \
        || bad "$l: VK_LAYER_WDB_afr is not above the validation layer: the HUD's commands were not validated"
      check_shot "$l" --min-drawn 20000
    done
    sub_note="0 validation errors (sync validation on), WDB above VVL"
  }
  # The first "vkCreateDevice layer callstack" the loader printed (VK_LOADER_DEBUG=layer), application side first.
  device_stack() {
    awk '/vkCreateDevice layer callstack setup to:/ {on = 1; next} on && /<Device>|<Drivers>|Physical Device/ {exit}
         on && match($0, /VK_LAYER_[A-Za-z_]+[[:space:]]*$/) {print substr($0, RSTART, RLENGTH)}' "$logs/$1/stdout.txt" | tr -d ' '
  }
  vkcube_hud() {  # 6.4
    local m
    command -v vkcube >/dev/null 2>&1 || { bad "vkcube missing"; return 0; }
    for m in recon mirror; do
      local e=("${renv[@]}"); [ "$m" = mirror ] && e=("${menv[@]}")
      local dir=$logs/vkcube-$m; mkdir -p "$dir"
      to 300 "${cenv[@]}" "${new_mf[@]}" "${e[@]}" "${hud_env[@]}" WDB_LOG_DIR="$dir" xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 1500 \
        >"$dir/stdout.txt" 2>&1 || bad "vkcube-$m: vkcube exited non-zero"
      hud_log "vkcube-$m" HUD_SWAPCHAIN | head -2
      hud_log "vkcube-$m" HUD_SWAPCHAIN | grep -q 'usage_added=0 mode=' || bad "vkcube-$m: no drawing HUD_SWAPCHAIN (vkcube asks for COLOR_ATTACHMENT itself)"
      if hud_log "vkcube-$m" HUD_DISABLED | grep -q .; then bad "vkcube-$m: HUD_DISABLED"; fi
      present_cost "vkcube-$m"
    done
    sub_note="vkcube --c 1500 with WDB_HUD=full, recon and mirror"
  }
  toggle_to_full() { printf 'WDB_HUD=full\n' >/tmp/wdb-hud-conf/hud-toggle.conf; echo "toggle: WDB_CONFIG now WDB_HUD=full"; }
  toggle() {  # 6.7
    install -d -m 0755 /tmp/wdb-hud-conf  # not /tmp itself: see fake_reload
    printf 'WDB_HUD=log\n' >/tmp/wdb-hud-conf/hud-toggle.conf
    shot_hook=toggle_to_full
    shot_run shot-toggle "${renv[@]}" WDB_HUD_PERIOD_MS=100 WDB_CONFIG=/tmp/wdb-hud-conf/hud-toggle.conf --
    shot_hook=""
    hud_log shot-toggle HUD_SWAPCHAIN
    hud_log shot-toggle HUD_SWAPCHAIN | sed -n 1p | grep -q 'usage_added=0 mode=skip reason=not_drawing' || bad "shot-toggle: the swapchain was not created HUD-less"
    hud_log shot-toggle HUD_CONFIG | grep -q 'hud=full' || bad "shot-toggle: no HUD_CONFIG reload to full"
    [ "$(cat "$logs"/shot-toggle/layer-*.log | grep -c 'reason=created_without_drawing')" = 1 ] || bad "shot-toggle: expected exactly one created_without_drawing WARN"
    check_shot shot-toggle --expect-clear 64,128,191 --none
    sub_note="one WARN, existing swapchain stays without overlay"
  }
  vvl_env=(VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT)
  no_vvl_errors() {
    grep -q '^DIAG vvl_loaded=1' "$logs/$1/stdout.txt" || bad "$1: the validation layer is not loaded"
    if grep -E 'val_errors=[1-9]|^VALIDATION .*errors=[1-9]' "$logs/$1/stdout.txt"; then bad "$1: validation errors"; fi
  }
  no_wait() {  # 6.8
    shot_run vvl-nowait "${renv[@]}" "${hud_env[@]}" "${vvl_env[@]}" -- --present-case no_wait
    no_vvl_errors vvl-nowait
    hud_log vvl-nowait HUD_SWAPCHAIN | grep -q 'usage_added=1 mode=unorm' || bad "vvl-nowait: the overlay was not set up"
    check_shot vvl-nowait --expect-clear 64,128,191 --min-drawn 20000 --min-white 200
    sub_note="drawn, 0 validation errors (sync validation on)"
  }
  waits33() {  # 6.9
    shot_run shot-waits33 "${renv[@]}" "${hud_env[@]}" -- --present-case waits33
    hud_log shot-waits33 HUD_SKIP
    hud_log shot-waits33 HUD_SKIP | grep -q 'reason=wait_semaphores count=33' || bad "shot-waits33: no 'HUD_SKIP reason=wait_semaphores count=33'"
    check_shot shot-waits33 --expect-clear 64,128,191 --none
    sub_note="HUD_SKIP wait_semaphores count=33, no overlay"
  }
  recreate() {  # 6.10
    local l
    shot_run vvl-recreate "${renv[@]}" "${hud_env[@]}" "${vvl_env[@]}" -- --present-case recreate
    shot_run vvl-recreate-mirror "${menv[@]}" "${hud_env[@]}" "${vvl_env[@]}" -- --present-case recreate
    for l in vvl-recreate vvl-recreate-mirror; do
      no_vvl_errors "$l"
      [ "$(hud_log "$l" HUD_SWAPCHAIN | grep -c 'usage_added=1 mode=unorm')" = 3 ] || bad "$l: expected 3 drawing HUD_SWAPCHAIN lines (create + 2 recreates)"
      if hud_log "$l" HUD_DISABLED | grep -q .; then bad "$l: HUD_DISABLED"; fi
      if grep -q 'did not finish within 2 s' "$logs/$l"/layer-*.log; then bad "$l: a destroy timed out waiting for the overlay"; fi
      check_shot "$l" --expect-clear 64,128,191 --min-drawn 20000 --min-white 200
    done
    sub_note="3 swapchains each, drawn after the recreates, 0 validation errors (recon, mirror; lavapipe's submit is synchronous, so the old swapchain's overlay is rarely still running)"
  }
  two_sc() {  # 6.11
    shot_run vvl-two "${renv[@]}" "${hud_env[@]}" "${vvl_env[@]}" -- --present-case two_swapchains
    no_vvl_errors vvl-two
    hud_log vvl-two HUD_SWAPCHAIN
    [ "$(hud_log vvl-two HUD_SWAPCHAIN | grep -c 'usage_added=1 mode=unorm')" = 2 ] || bad "vvl-two: expected 2 drawing HUD_SWAPCHAIN lines"
    # The second window (0,200 320x160) has the clear colour throughout: only the first swapchain was drawn.
    check_shot vvl-two --expect-clear 64,128,191 --min-drawn 20000 --min-white 200
    sub_note="first swapchain drawn, second untouched, 0 validation errors"
  }
  # 6.12: the frame-owner strip. The full AFR panel is 44 x 20 cells; on the 640x360 smoke window (scale 1, top-right)
  # it sits at (280, 8), 352x200 pixels, and the strip is its last row: y = 8 + 19 * 10 = 198 (tests/unit/test_hud_draw.cpp
  # "strip geometry"). Compact: 30 x 5 cells at (392, 8), the strip at y = 48. The AFR bench's environment
  # (test-afr-lavapipe.sh afr_env, without the debug level).
  afr_hud_env=(WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_AFR_EXEC=owner)
  afr_strip() {
    local c p m l s ho rect strip_at
    for c in ab:full b:full ab:compact b:compact; do
      p=${c%%:*} m=${c##*:}
      l=shot-afr-$p; [ "$m" = full ] || l=$l-$m
      rect=272,0,640,216 strip_at=280,198,44,1
      [ "$m" = compact ] && rect=384,0,640,64 strip_at=392,48,30,1
      shot_run "$l" "${afr_hud_env[@]}" WDB_AFR_PATTERN=$p WDB_HUD=$m WDB_HUD_PERIOD_MS=100 --
      hud_log "$l" HUD_SWAPCHAIN | grep -q 'usage_added=1 mode=unorm' || bad "$l: no drawing HUD_SWAPCHAIN"
      hud_log "$l" AFR_INIT | sed -n 1p
      hud_log "$l" AFR_INIT | grep -q 'state=on' || bad "$l: AFR_INIT is not state=on"
      if hud_log "$l" AFR_OFF | grep -q .; then bad "$l: AFR turned off: $(hud_log "$l" AFR_OFF | sed -n 1p)"; fi
      s=$(hud_log "$l" HUD_LAYER | grep ' afr=on ' | tail -1)
      [ -n "$s" ] || { bad "$l: no HUD_LAYER with afr=on"; continue; }
      echo "HUD_LAYER (last, AFR fields): $(printf '%s\n' "$s" | grep -oE ' (mode|afr[a-z0-9_]*)=[^ ]*' | paste -sd' ' -)"
      [ "$(field "$s" mode)" = afr ] || bad "$l: HUD_LAYER mode is not afr"
      [ "$(field "$s" afr_pattern)" = "$p" ] || bad "$l: HUD_LAYER afr_pattern is not $p"
      [ "$(field "$s" afr_handover_fail)" = 0 ] || bad "$l: afr_handover_fail is not 0"
      local strip; strip=$(field "$s" afr_strip | tr -d '.')
      case $p in
        ab) printf '%s\n' "$strip" | grep -qE '^(ab)+a?$|^(ba)+b?$' || bad "$l: afr_strip '$strip' does not alternate" ;;
        b) printf '%s\n' "$strip" | grep -qE '^b+$' || bad "$l: afr_strip '$strip' is not all b" ;;
      esac
      ho=$(hud_log "$l" AFR_STATS | tail -1)
      [ "$(field "$ho" handovers)" -gt 0 ] 2>/dev/null || bad "$l: AFR_STATS handovers=$(field "$ho" handovers)"
      local mind=20000; [ "$m" = compact ] && mind=5000
      check_shot "$l" --rect "$rect" --expect-clear 64,128,191 --min-drawn "$mind" --min-white 100 --strip "$strip_at" --strip-expect "$p"
      present_cost "$l"
    done
    sub_note="ab and b (full and compact): strip cells in the framebuffer, HUD_LAYER afr fields"
  }
  step6() {
    command -v xvfb-run >/dev/null 2>&1 || { bad "xvfb-run missing"; return 0; }
    if command -v vulkaninfo >/dev/null 2>&1; then
      echo "lavapipe queue families: $(vulkaninfo 2>/dev/null | grep -c 'queueFlags') (a queue-family mismatch cannot be tested with one)"
    fi
    run_sub 6.1 "overlay screenshots: recon, mirror (b_exec full / record_only)" shots_unorm
    run_sub 6.2 "sRGB surface format: white text" shots_srgb
    run_sub 6.3 "under the validation layer: 0 errors" shots_vvl
    run_sub 6.4 "vkcube --c 1500 with the HUD" vkcube_hud
    run_sub 6.7 "runtime toggle log -> full: WARN, no overlay" toggle
    run_sub 6.8 "present without wait semaphores (sync validation)" no_wait
    run_sub 6.9 "33 wait semaphores: over the cap" waits33
    run_sub 6.10 "oldSwapchain recreate (validation)" recreate
    run_sub 6.11 "two swapchains in one present" two_sc
    run_sub 6.12 "AFR: frame-owner strip and AFR lines (patterns ab, b)" afr_strip
    say "present-path cost (HUD_LAYER, last line per run)"
    printf '  %s\n' "${cost_rows[@]}"
  }

  mkdir -p "$logs"
  rm -rf "${logs:?}"/* 2>/dev/null || true
  step_ok=1
  build_all || { echo "BUILD FAILED"; exit 1; }
  run_step 1 "unit tests" step1
  run_step 2 "WDB_HUD unset (H1)" step2
  run_step 3 "recon equivalence with $base_ref" step3
  run_step 4 "fake sysfs" step4
  run_step 6 "HUD-2 overlay" step6
  say "summary"
  printf '%-6s %-5s %-48s %s\n' STEP RESULT CHECK DETAIL
  for r in "${rows[@]}"; do
    IFS='|' read -r r_id r_res r_title r_note <<<"$r"
    printf '%-6s %-5s %-48s %s\n' "$r_id" "$r_res" "$r_title" "$r_note"
  done
  if [ "$failed" -eq 0 ]; then echo "test-hud-lavapipe: PASS"; exit 0; fi
  echo "test-hud-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: the baseline sources, the (cached) image, then this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-hud-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
# The same recipe as test-mirror-lavapipe.sh, so both scripts share one cached image.
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-mirror-lavapipe:$sum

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
    -h|--help) sed -n '2,28p' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

# Baseline sources for the equivalence checks (git is on the host, not in the image).
basesrc=$root/$build_dir-base/src
if [ ! -f "$basesrc/.ref" ] || [ "$(cat "$basesrc/.ref")" != "$base_ref" ]; then
  rm -rf "$basesrc"
  mkdir -p "$basesrc"
  # From the repository's top level: run inside a subdirectory (wdb/ in the meat3 tree) git archive keeps only that
  # subdirectory of the commit, and the baseline is a commit of WDB's own history, whose tree is the layer's root.
  top=$(git -C "$root" rev-parse --show-toplevel)
  git -C "$top" archive --format=tar "$base_ref" | tar -x -C "$basesrc" || { echo "test-hud-lavapipe: git archive $base_ref failed" >&2; exit 2; }
  [ -f "$basesrc/CMakeLists.txt" ] || { echo "test-hud-lavapipe: $base_ref has no CMakeLists.txt at its root" >&2; exit 2; }
  echo "$base_ref" >"$basesrc/.ref"
fi

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-hud-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-hud-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-hud-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && kill "$watcher" 2>/dev/null || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-hud-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-hud-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

rc=0
read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_HUD_BUILD=$build_dir" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-hud-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
