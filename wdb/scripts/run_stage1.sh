#!/usr/bin/env bash
# WDB Stage 1 run kit (mirror mode on one RX 9070 XT, RADV; also one NVIDIA card, see NVIDIA_RUNBOOK.md). One command:  ./run_stage1.sh
# Creates $HOME/wdb-logs/stage1-<host>-<YYYYmmdd-HHMMSS>/, runs every step independently (each with a timeout; one
# failure never stops the rest), writes summary.txt (step table plus the RADV-sensitive outcomes: ICD path and build-id,
# topology, vm_isolated, bda_replay_b, host rung, dirty backend, B bring-up) and tars the run directory to
# $HOME/wdb-logs/<dirname>.tar.gz. Then follow the printed Darktide steps (MIRROR_RUNBOOK.md).
#   ./run_stage1.sh --finish <rundir>   collect the game logs, kernel log, SUMMARY.md and REPORT.md (kit_report.py), re-tar
#   ./run_stage1.sh [--single-gpu|--dual-gpu]   force the GPU mode (default: count the DISCRETE GPUs (AMD, NVIDIA, Intel) in sysfs, as run_stage0.sh;
#                       an enabled iGPU is logged as "igpu present: <bdf>" and never counts, see display_devices below)
# When more than one display device is present (the iGPU, or a second card) every launch line the kit runs or prints
# sets WDB_GPU_A=<BDF of the discrete card>, so GPU A is never the iGPU whatever boot_vga says.
# The mirror smoke steps, vkcube_mirror, hud_pv and the printed Darktide lines set WDB_HUD=compact (docs/HUD.md: HUD_STATS /
# HUD_LAYER lines and the drawn overlay); summary.txt carries their HUD_SWAPCHAIN line and the overlay's present-path
# cost (HUD_LAYER present_cpu_*). hud_fixtures copies each AMD card's HUD sources (and DRM fdinfo samples of a Vulkan
# process) into hud-fixtures/; hud_pv checks what the HUD can read, and draw, inside pressure-vessel.
# Never needs root (sudo -n is tried for dmesg only). Env: WDB_STAGE1_LOGROOT (default $HOME/wdb-logs); WDB_SYSFS_ROOT
# (testing only: replaces /sys for the GPU count and the HUD fixture capture).
set -u

# MangoHud is switched off for the kit's own programs. MangoHud 0.8.4 crashes in its own "mangohud-amdgpu" thread while a
# short-lived program exits (glibc "free(): invalid size" / SIGSEGV from libMangoHud.so; 4 of 5 vkcheck runs without any
# WDB layer on the first RX 9070 XT machine, 2026-11-17, none with MangoHud off), which turned passing steps into exit 134.
# The game launch lines printed below still enable MangoHud: a game does not exit every few milliseconds.
export DISABLE_MANGOHUD=1

self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
here=$(dirname "$self")
bin=$here/bin
logroot=${WDB_STAGE1_LOGROOT:-$HOME/wdb-logs}
APPID=1361210   # Warhammer 40,000: Darktide

usage() {
  cat <<'EOF'
usage: run_stage1.sh [--single-gpu | --dual-gpu] [--with-isolation] [--finish RUNDIR] [--help]
  (no arguments)      run all Stage 1 steps (inventory, install, mirror vkcheck, icd_bringup, RADV wdb_smoke pass,
                      vkcube, shadow write-back on this kernel, HUD source capture and pressure-vessel check, and - only when a
                      second display device such as the iGPU is present - the chaos_report step), then print
                      the manual Darktide steps
  --single-gpu        force single-GPU mode
  --dual-gpu          force dual-GPU mode (this kit still tests one card as A and B: WDB_TEST_SAME_DEVICE=1)
                      (default: auto-detect discrete GPUs (AMD, NVIDIA, Intel), an iGPU is not counted: 0 = inventory/install/kernel log only)
  --with-isolation    also run the one-card isolation steps (WDB_TEST_ISOLATE=got; smoke_mirror_iso). OFF by default (ruling 62):
                      this mode reset two machines on 2026-11-20; use it only attended, on a machine whose owner agrees.
                      Without it those steps are SKIPPED with that reason (not failed, not passed)
  env WDB_KIT_SKIP=a,b  leave those steps out (each a SKIPPED row "skipped by WDB_KIT_SKIP")
  --finish RUNDIR     collect game logs and the kernel log into RUNDIR, write SUMMARY.md and REPORT.md, re-tar it; prints the file to send back
EOF
}

# ---- shared with run_stage0.sh --------------------------------------------------------------------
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
. "$here/kit_gpus.sh" || { echo "run_stage1: $here/kit_gpus.sh is missing or broken: the kit is incomplete" >&2; exit 2; }

skip() { echo "SKIP: $*"; exit 77; }
note() { echo "$*" >> "$rundir/.notes/$step_name"; }
gpu_required() { [ "${WDB_STAGE1_GPUS:-1}" -gt 0 ] || skip "no discrete GPU detected"; }
have_display() { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }

# GPU A for every launch line: WDB_GPU_A from the environment, else gpu_a_bdf (empty on a one-GPU machine). ga_opt is the text for
# printed launch lines ("WDB_GPU_A=<bdf> " or nothing), gpu_a_env the same for env command lines, export_gpu_a for steps.
kit_init_min_vram
gpu_a=${WDB_GPU_A:-$(gpu_a_bdf)}
ga_opt=""
gpu_a_env=()
if [ -n "$gpu_a" ]; then
  ga_opt="WDB_GPU_A=$gpu_a "
  gpu_a_env=("WDB_GPU_A=$gpu_a")
fi
export_gpu_a() { [ -z "$gpu_a" ] || export WDB_GPU_A=$gpu_a; }

# field <record line> <key>: the value of key=<value> in a log record ("" when absent); fv: the same, "-" when absent.
field() { printf '%s\n' "$1" | grep -oE "(^| )$2=(\"[^\"]*\"|[^ ]*)" | head -1 | cut -d= -f2-; }
fv() { local v; v=$(field "$1" "$2"); printf '%s' "${v:--}"; }

# Mirror mode on one card: the same physical device is A and B (topology SameShared; B only records).
mirror_env() {
  export WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 VK_LOADER_DEBUG=layer AMD_VULKAN_ICD=RADV
  export_gpu_a
}

# The lines that describe how mirror came up on this driver.
mirror_lines() {  # mirror_lines <out-file> <files...>
  local out=$1
  shift
  grep -hE ' (MIRROR_ICD|MIRROR_ICD_DIAG|MIRROR_TOPOLOGY|MIRROR_DIRTY|MIRROR_MEM_INIT|MIRROR_FALLBACK|MIRROR_INSTANCE|MIRROR_DEVICE) ' "$@" \
    > "$out" 2>/dev/null || true
}

# ---- Steps (each runs in its own process: ./run_stage1.sh --step NAME RUNDIR) -----------------------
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

# Judge a mirror vkcheck run: layer inserted, mirror engaged (MIRROR_TOPOLOGY) or the fallback reason. $1 = output, $2 = log dir.
judge_mirror_vkcheck() {
  local out=$1 ld=$2 rc=0 logs
  if grep -qE 'Insert instance layer.*VK_LAYER_WDB_afr' "$out"; then
    note "layer inserted"
  else
    echo "loader debug: no 'Insert instance layer VK_LAYER_WDB_afr' line"; note "NO loader line for the layer"; rc=1
  fi
  logs=$(find "$ld" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | sort)
  if [ -z "$logs" ]; then
    echo "no layer-vkcheck-*.log in $ld"; note "NO layer log"; return 1
  fi
  # shellcheck disable=SC2086  # file list from find, no spaces in the run dir (checked at start)
  mirror_lines "$ld/mirror-lines.txt" $logs
  cat "$ld/mirror-lines.txt"
  if grep -q ' MIRROR_FALLBACK ' "$ld/mirror-lines.txt"; then
    echo "mirror did NOT engage: $(grep -m1 -oE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$ld/mirror-lines.txt")"
    note "fallback: $(grep -m1 -oE 'reason=[^ ]+' "$ld/mirror-lines.txt")"; rc=1
  elif grep -q ' MIRROR_TOPOLOGY ' "$ld/mirror-lines.txt"; then
    note "mirror engaged: $(grep -m1 -oE 'topology=[^ ]+' "$ld/mirror-lines.txt") $(grep -m1 -oE 'MIRROR_DIRTY backend=[^ ]+' "$ld/mirror-lines.txt" | sed 's/MIRROR_DIRTY //; s/backend/dirty/')"
  else
    echo "no MIRROR_TOPOLOGY and no MIRROR_FALLBACK: mirror mode did not run"; note "no mirror lines"; rc=1
  fi
  return "$rc"
}

step_vkcheck_host() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  mirror_env
  export WDB_LOG_DIR=$rundir/vkcheck-host
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$?
  local vk_rc=$rc  # vkcheck's own status: the judge below may turn rc into 1, and a signal death must still run the controls
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcheck.out" | head -40
  judge_mirror_vkcheck "$WDB_LOG_DIR/vkcheck.out" "$WDB_LOG_DIR" || rc=1
  if [ "$vk_rc" -ge 128 ]; then
    note "vkcheck died on signal $((vk_rc - 128)) (exit $vk_rc)"
    abort_controls "$rundir/vkcheck-abort"
    rc=$vk_rc
  fi
  return "$rc"
}

# abort_controls <dir>: vkcheck died on a signal. On the first RADV run (Stage 1, RX 9070 XT, MangoHud 0.8.4 enabled globally)
# glibc aborted in free() ("free(): invalid size" / "invalid pointer") during exit(), after the loader had printed "Unloading
# layer library" for every layer; one plain `vulkaninfo --summary` with no WDB died the same way. That the WDB code was gone
# by then is NOT established: the layer's thread-local Arena (src/layer/mirror/runtime.h) has a destructor registered through
# __cxa_thread_atexit_impl, so glibc keeps the library mapped past dlclose and Arena::release_all() makes the first free()
# calls in exit(). A backtrace through it is ambiguous: the culprit, or the first victim of earlier heap damage.
# Re-runs vkcheck in six configurations, round-robin so drift hits all alike, MangoHud set explicitly in each (never inherited):
#   wdb+mh           WDB layer, MANGOHUD=1                      wdb      WDB layer, MangoHud off
#   mh               no WDB, MANGOHUD=1                         none     no WDB, MangoHud off
#   wdb+noprobe      WDB with WDB_TEST_MEM=no_probe (the host-pointer and dma-buf probes skipped), MangoHud off
#   wdb+malloccheck  WDB, MangoHud off, GLIBC_TUNABLES=glibc.malloc.check=3 MALLOC_CHECK_=3, plus LD_PRELOAD of glibc's
#                    libc_malloc_debug.so.0 when present (since glibc 2.34 the two settings do nothing without it)
# and saves the systemd-coredump record (with its backtrace when coredumpctl can read it) of the first abort of each.
# Budget: 3 runs per configuration (18 runs; vkcheck takes about a second), a 20 s watchdog per run, at most one coredumpctl
# per configuration, and nothing new is started after 130 s, so the step stays inside its 180 s. Record only: changes no status.
abort_controls() {
  local d=$1 cfg i f pid wd rc dbg="" t0=$SECONDS
  local -a cfgs=(wdb+mh wdb mh none wdb+noprobe wdb+malloccheck) e
  local -A res=()
  mkdir -p "$d"
  for f in /usr/lib/libc_malloc_debug.so.0 /usr/lib64/libc_malloc_debug.so.0 /lib/x86_64-linux-gnu/libc_malloc_debug.so.0 /usr/lib/x86_64-linux-gnu/libc_malloc_debug.so.0; do
    [ -e "$f" ] && { dbg=$f; break; }
  done
  [ -n "$dbg" ] || dbg=$(ldconfig -p 2>/dev/null | awk '/libc_malloc_debug\.so\.0 / && !/lib32|i386|i686/ {print $NF; exit}')
  for i in 1 2 3; do
    for cfg in "${cfgs[@]}"; do
      if [ $((SECONDS - t0)) -ge 130 ]; then res[$cfg]="${res[$cfg]:-}${res[$cfg]:+,}budget"; continue; fi
      case $cfg in
        wdb+mh) e=(-u DISABLE_MANGOHUD MANGOHUD=1 WDB_LOG_DIR="$d") ;;
        wdb) e=(-u MANGOHUD DISABLE_MANGOHUD=1 WDB_LOG_DIR="$d") ;;
        mh) e=(-u WDB_ENABLE -u DISABLE_MANGOHUD MANGOHUD=1) ;;
        none) e=(-u WDB_ENABLE -u MANGOHUD DISABLE_MANGOHUD=1) ;;
        wdb+noprobe) e=(-u MANGOHUD DISABLE_MANGOHUD=1 WDB_TEST_MEM=no_probe WDB_LOG_DIR="$d") ;;
        wdb+malloccheck) e=(-u MANGOHUD DISABLE_MANGOHUD=1 GLIBC_TUNABLES=glibc.malloc.check=3 MALLOC_CHECK_=3 WDB_LOG_DIR="$d")
          [ -n "$dbg" ] && e+=(LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD:}$dbg") ;;
      esac
      env "${e[@]}" "$bin/vkcheck" > "$d/$cfg-$i.out" 2>&1 &
      pid=$!
      # watchdog: a hung vkcheck is killed after 20 s and recorded as "hang", not as a signal death
      ( sleep 20 & sp=$!; trap 'kill "$sp" 2>/dev/null; exit 0' TERM; wait "$sp"; kill -KILL "$pid" 2>/dev/null && : > "$d/$cfg-$i.hang" ) &
      wd=$!
      wait "$pid"; rc=$?
      kill "$wd" 2>/dev/null; wait "$wd" 2>/dev/null
      [ -e "$d/$cfg-$i.hang" ] && rc=hang
      res[$cfg]="${res[$cfg]:-}${res[$cfg]:+,}$rc"
      if [ "$rc" != hang ] && [ "$rc" -ge 128 ] && [ ! -s "$d/$cfg-backtrace.txt" ] && command -v coredumpctl >/dev/null 2>&1 \
         && [ $((SECONDS - t0)) -lt 130 ]; then
        sleep 2  # systemd-coredump writes the record asynchronously
        timeout -k 2 15 coredumpctl --no-pager info "$pid" > "$d/$cfg-backtrace.txt" 2>&1 || true
      fi
    done
  done
  local line=""
  for cfg in "${cfgs[@]}"; do line="$line ${cfg}=${res[$cfg]:-}"; done
  echo "abort controls (vkcheck exit codes, 3 runs each; 134 = SIGABRT; malloc debug library: ${dbg:-not found}):$line"
  grep -h 'free()\|malloc\|corrupted' "$d"/*-[123].out 2>/dev/null | sort | uniq -c | head -10
  note "abort_controls:$line (backtraces: vkcheck-abort/*-backtrace.txt; malloc_debug=${dbg:-none})"
}

# Pressure-vessel is where Proton runs: the ICD path and the dirty backend found here are what the game will get.
step_vkcheck_pv() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  local sniper
  sniper=$(find_sniper) || skip "SteamLinuxRuntime_sniper not found under any Steam library"
  note "sniper: $sniper"
  mirror_env
  export WDB_LOG_DIR=$rundir/vkcheck-pv
  mkdir -p "$WDB_LOG_DIR"
  # Is $HOME (hence the run directory) shared into the container? Without it the layer log cannot land here. Is the
  # kit's bin/ visible there? Without it neither vkcheck here nor MANGOHUD_CONFIGFILE in the launch lines can work.
  # One container start answers both; pv=ok tells "not visible" apart from "pressure-vessel did not run at all".
  local probe
  : > "$rundir/.home_marker"
  # shellcheck disable=SC2016  # expanded by the shell inside the container
  probe=$(pv_run "$sniper" sh -c 'echo pv=ok; [ -f "$1" ] && echo home=yes; [ -x "$2" ] && echo kit=yes; :' sh \
    "$rundir/.home_marker" "$bin/vkcheck" 2>/dev/null)
  rm -f "$rundir/.home_marker"
  case $probe in
    *home=yes*) note "home_shared=yes" ;;
    *) echo "home shared into pressure-vessel: NO (run dir not visible inside the container)"; note "home_shared=NO" ;;
  esac
  case $probe in
    *kit=yes*) note "kit_visible=yes" ;;
    *pv=ok*) skip "kit at $here not visible in pressure-vessel; unpack under \$HOME" ;;
  esac
  pv_run "$sniper" "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcheck.out" | head -40
  judge_mirror_vkcheck "$WDB_LOG_DIR/vkcheck.out" "$WDB_LOG_DIR" || rc=1
  return "$rc"
}

# Device B brought up directly through the ICD (no layer), topology probe, one fenced submit on B.
step_icd_bringup() {
  gpu_required
  [ -x "$bin/icd_bringup" ] || skip "bin/icd_bringup missing"
  mkdir -p "$rundir/icd_bringup"
  env WDB_TEST_SAME_DEVICE=1 AMD_VULKAN_ICD=RADV ${gpu_a_env[@]+"${gpu_a_env[@]}"} "$bin/icd_bringup" --selfcheck=warn > "$rundir/icd_bringup/icd_bringup.out" 2>&1
  local rc=$?
  cat "$rundir/icd_bringup/icd_bringup.out"
  local l
  l=$(grep -m1 -E '^ICD_BRINGUP( icd_path=|_ERROR )' "$rundir/icd_bringup/icd_bringup.out")
  [ -n "$l" ] && note "${l:0:200}"
  # the chaos collector self-check (a device against itself must diff to nothing) only warns in the kit; the differing items are listed
  if grep -q '^ICD_BRINGUP WARN chaos_selfcheck' "$rundir/icd_bringup/icd_bringup.out"; then
    echo "WARN: chaos collector self-check found differences on one device:"; grep '^ICD_BRINGUP chaos_selfcheck_diff' "$rundir/icd_bringup/icd_bringup.out" | head -20
    note "WARN chaos_selfcheck: $(grep -c '^ICD_BRINGUP chaos_selfcheck_diff' "$rundir/icd_bringup/icd_bringup.out") differing item(s) (see step log)"
  fi
  # NVIDIA: icd_bringup's own replay probe may log one "NVRM: ... VA Space alloc failed" kernel line; the layer runs no probe there
  if [ "$(kit_driver 2>/dev/null)" = nvidia ]; then
    note "an NVRM 'VA Space alloc failed' line in this step's window is icd_bringup's own probe, not the layer's (vm_basis=driver_rule)"
  fi
  [ "$rc" -eq 3 ] && echo "FAIL: structured bring-up error (exit 3), see ICD_BRINGUP_ERROR"
  return "$rc"
}

# wdb_smoke <label> <scenarios> [--windowed] with the environment the caller exported. Judged on SMOKE_RESULT.
run_smoke() {
  local label=$1 scen=$2
  shift 2
  gpu_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  local d=$rundir/smoke-$label
  mkdir -p "$d"
  export WDB_LOG_DIR=$d
  echo "wdb_smoke --scenario $scen $* (WDB_ENABLE=${WDB_ENABLE:-unset} WDB_MODE=${WDB_MODE:-unset} WDB_TEST_B_EXEC=${WDB_TEST_B_EXEC:-auto} WDB_VERIFY=${WDB_VERIFY:-0})"
  # Global watchdog below the step limit (1200 s headless, 600 s windowed) so wdb_smoke reports before it is killed.
  "$bin/wdb_smoke" --scenario "$scen" --out "$d" --timeout 240 --global-timeout "${smoke_global:-1000}" "$@" > "$d/stdout.txt" 2> "$d/stderr.txt"
  local rc=$?
  grep -E '^(SMOKE|DIAG|FAIL|  mismatch|  device)' "$d/stdout.txt" | cut -c1-300
  local res
  res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" | tail -1)
  [ -n "$res" ] || { echo "FAIL: no SMOKE_RESULT line (exit $rc)"; tail -5 "$d/stderr.txt"; return 1; }
  note "$res"
  local fails
  fails=$(grep -oE '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
  [ -n "$fails" ] && note "failed: $fails"
  if ls "$d"/layer-*.log >/dev/null 2>&1; then
    mirror_lines "$d/mirror-lines.txt" "$d"/layer-*.log
    local deg
    deg=$(grep -hoE 'MIRROR_B_(DEGRADED|LOST) reason=[^ ]+' "$d"/layer-*.log 2>/dev/null | head -1)
    [ -n "$deg" ] && note "$deg"
    local vm
    vm=$(grep -hc 'VERIFY_MISMATCH ' "$d"/layer-*.log 2>/dev/null | awk '{t += $1} END {print t + 0}')
    [ "$vm" -gt 0 ] && note "VERIFY_MISMATCH=$vm"
  fi
  return "$rc"
}

windowed_or_skip() {
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  smoke_global=500
}

# Every scenario except bda: B executing work that dereferences device addresses in a shared VM (one GPU: A and B share
# the GPU virtual address space and B's replay of A's capture addresses is refused) writes through A's addresses, i.e.
# into A's buffers. See MIRROR_RUNBOOK.md.
scenarios_without_bda() {
  "$bin/wdb_smoke" --list 2>/dev/null | awk '$1 != "bda" && $1 != "" {print $1}' | paste -sd, -
}

step_smoke_plain() { unset WDB_ENABLE; export AMD_VULKAN_ICD=RADV; run_smoke plain all; }
step_smoke_recon() { export WDB_ENABLE=1 WDB_MODE=recon AMD_VULKAN_ICD=RADV; export_gpu_a; run_smoke recon all; }
step_smoke_mirror() { mirror_env; export WDB_VERIFY=1 WDB_HUD=compact; run_smoke mirror all; }
step_smoke_mirror_full() {
  gpu_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  local list
  list=$(scenarios_without_bda)
  [ -n "$list" ] || { echo "FAIL: wdb_smoke --list gave no scenarios"; return 1; }
  case ",$list," in *,bda,*) echo "FAIL: bda still in the scenario list"; return 1 ;; esac
  note "scenarios: $list (bda excluded: shared VM)"
  mirror_env
  export WDB_VERIFY=1 WDB_TEST_B_EXEC=full WDB_HUD=compact
  run_smoke mirror-full "$list"
}
step_smoke_plain_win() { windowed_or_skip; unset WDB_ENABLE; export AMD_VULKAN_ICD=RADV; run_smoke plain-win bda,present --windowed --frames 60; }
step_smoke_recon_win() { windowed_or_skip; export WDB_ENABLE=1 WDB_MODE=recon AMD_VULKAN_ICD=RADV; export_gpu_a; run_smoke recon-win bda,present --windowed --frames 60; }
step_smoke_mirror_win() { windowed_or_skip; mirror_env; export WDB_VERIFY=1 WDB_HUD=compact; run_smoke mirror-win bda,present --windowed --frames 60; }
step_smoke_mirror_full_win() {
  windowed_or_skip
  mirror_env
  export WDB_VERIFY=1 WDB_TEST_B_EXEC=full WDB_HUD=compact
  note "present only (bda excluded: shared VM)"
  run_smoke mirror-full-win present --windowed --frames 60
}

# WP12: single-card VM isolation (WDB_TEST_ISOLATE=got). This is the only pre-two-card hardware test of the shadow path and
# B-side BDA replay on RADV: when the GOT patch gives B its own VM, B executes everything (incl. bda) and host memory goes
# through shadows + dirty tracking, with WDB_VERIFY comparing B against A. WDB_TEST_MEM=no_shared keeps the ceiling at shadow.
# The GOT core is implemented (docs/WP12_GOT_CORE.md), so on RADV every fallback is a FAIL, no_slot included (RADV imports
# amdgpu_device_initialize from a shared libdrm_amdgpu: no slot means the scan went wrong, or this driver is built
# differently); the fallback's reason and detail are printed. noop is a FAIL too (WDB_TEST_SAME_DEVICE=1 puts A and B on one
# card).
iso_result_of() {  # iso_result_of <log dir>: ok | fallback:<reason> | noop | none
  local d=$1 iso r
  iso=$(grep -h ' MIRROR_ISOLATE ' "$d"/layer-*.log 2>/dev/null | head -1)
  [ -n "$iso" ] || { echo none; return; }
  r=$(field "$iso" result)
  case $r in
    ok) echo ok ;;
    noop) echo noop ;;
    *) echo "fallback:$(field "$iso" reason)" ;;
  esac
}

judge_iso_ok() {  # judge_iso_ok <label>: 0 if the ok-path invariants hold for the run
  # Two verdicts, kept apart so a wrong activity expectation cannot hide a successful isolation (or the reverse):
  #   isolation: per layer log (one per process): result=ok, SameIso, final b_exec=full, verify_mismatch=0.
  #   activity:  over the whole run, not per log: b_submits, VERIFY_OK, shadow_allocs and diff_bytes each > 0. wdb_smoke's
  #              parent process creates a device for its DIAG lines and submits nothing, and several scenarios allocate no
  #              host-visible memory, so per-log counts would fail a perfectly isolated run (the first RADV run's
  #              record_only logs have b_submits=0 and direct_allocs=0 in several of them). No hardware run has yet shown
  #              these counts on RADV under WDB_TEST_MEM=no_shared: an activity FAIL with isolation=ok says exactly that.
  # Both verdicts go to the step notes and to smoke-<label>/iso-verdict.txt (read by the summary's VM isolation block).
  local label=$1 iso_rc=0 act_rc=0 f st n=0 v why_iso="" why_act=""
  local d=$rundir/smoke-$label
  local bsub=0 vok=0 salloc=0 dbytes=0
  for f in "$d"/layer-*.log; do
    [ -f "$f" ] || continue
    n=$((n + 1))
    [ "$(iso_result_of_file "$f")" = ok ] || { echo "FAIL (isolation) iso $label: ${f##*/}: isolate=$(iso_result_of_file "$f")"; iso_rc=1; }
    [ "$(fv "$(grep -h ' MIRROR_TOPOLOGY ' "$f" | head -1)" topology)" = SameIso ] || { echo "FAIL (isolation) iso $label: ${f##*/}: topology not SameIso"; iso_rc=1; }
    st=$(grep -h 'MIRROR_STATS ' "$f" | tail -1)
    if [ -n "$st" ]; then
      [ "$(fv "$st" b_exec)" = full ] || { echo "FAIL (isolation) iso $label: ${f##*/}: final b_exec=$(fv "$st" b_exec), expected full"; iso_rc=1; }
    else
      # No MIRROR_STATS at all: the process ended before its first periodic line and never destroyed its device
      # (wdb_smoke thread_exit ends with exit() while its threads are gone; a crash ends it too: the scenario's own
      # SMOKE line carries that verdict). The device's b_exec then comes from MIRROR_MEM_INIT, written at device creation.
      v=$(fv "$(grep -h ' MIRROR_MEM_INIT ' "$f" | head -1)" b_exec)
      [ "$v" = full ] || { echo "FAIL (isolation) iso $label: ${f##*/}: no MIRROR_STATS line and b_exec at device creation=$v, expected full"; iso_rc=1; }
    fi
    v=$(field "$st" verify_mismatch)
    [ "${v:-0}" -eq 0 ] 2>/dev/null || { echo "FAIL (isolation) iso $label: ${f##*/}: verify_mismatch=$v"; iso_rc=1; }
    v=$(field "$st" b_submits); [ "${v:-0}" -ge 0 ] 2>/dev/null && bsub=$((bsub + ${v:-0}))
    v=$(field "$st" verify_ok); [ "${v:-0}" -ge 0 ] 2>/dev/null && vok=$((vok + ${v:-0}))
    v=$(field "$(grep -h 'MIRROR_MEM why=destroy ' "$f" | tail -1)" shadow_allocs)
    [ "${v:-0}" -ge 0 ] 2>/dev/null && salloc=$((salloc + ${v:-0}))
    v=$(field "$(grep -h 'MIRROR_MEM_TOTAL ' "$f" | tail -1)" diff_bytes)
    [ "${v:-0}" -ge 0 ] 2>/dev/null && dbytes=$((dbytes + ${v:-0}))
  done
  [ "$n" -gt 0 ] || { echo "FAIL (isolation) iso $label: no layer logs"; iso_rc=1; }
  [ "$bsub" -gt 0 ] || why_act="$why_act b_submits=0"
  [ "$vok" -gt 0 ] || why_act="$why_act verify_ok=0"
  [ "$salloc" -gt 0 ] || why_act="$why_act shadow_allocs=0"
  [ "$dbytes" -gt 0 ] || why_act="$why_act diff_bytes=0"
  local act=ok verdict
  [ -z "$why_act" ] || { act_rc=1; act="FAIL(${why_act# })"; }
  [ "$iso_rc" -eq 0 ] && why_iso=ok || why_iso=FAIL
  verdict="isolation=$why_iso activity=$act logs=$n b_submits=$bsub verify_ok=$vok shadow_allocs=$salloc diff_bytes=$dbytes"
  note "iso $label: $verdict"
  [ -d "$d" ] && echo "$verdict" > "$d/iso-verdict.txt"
  if [ "$act_rc" -ne 0 ]; then
    if [ "$iso_rc" -eq 0 ]; then
      echo "FAIL (activity) iso $label: isolation ok; B / shadow path not exercised over the run:${why_act}"
    else
      echo "FAIL (activity) iso $label:${why_act}"
    fi
  fi
  [ "$iso_rc" -eq 0 ] && [ "$act_rc" -eq 0 ]
}

iso_result_of_file() {  # iso_result_of_file <layer log>: ok | fallback:<reason> | noop | none
  local iso
  iso=$(grep -h ' MIRROR_ISOLATE ' "$1" 2>/dev/null | head -1)
  [ -n "$iso" ] || { echo none; return; }
  case $(field "$iso" result) in
    ok) echo ok ;;
    noop) echo noop ;;
    *) echo "fallback:$(field "$iso" reason)" ;;
  esac
}

iso_run() {  # iso_run <label> <scenarios> <global timeout s> [WDB_DIRTY] [wdb_smoke args...]: one smoke run with the iso env
  local label=$1 scen=$2 glob=$3 dirty=${4:-}
  shift 4
  mirror_env
  export WDB_TEST_ISOLATE=got WDB_VERIFY=1 WDB_TEST_MEM=no_shared WDB_HUD=compact
  if [ -n "$dirty" ]; then export WDB_DIRTY=$dirty; else unset WDB_DIRTY; fi
  smoke_global=$glob  # explicit per run: nothing carries over from a previous run
  run_smoke "$label" "$scen" "$@"
}

step_smoke_mirror_iso() {
  gpu_required
  kit_iso_gate
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  local list rc=0 first reason d smoke_global
  list=$("$bin/wdb_smoke" --list 2>/dev/null | awk '$1 != "" {print $1}' | paste -sd, -)
  [ -n "$list" ] || { echo "FAIL: wdb_smoke --list gave no scenarios"; return 1; }
  note "scenarios: $list (bda included: isolation gives B its own VM)"

  # First run, auto dirty backend, all scenarios including bda. Global timeouts: 4 runs x 520 s fit the 2400 s step limit.
  iso_run iso "$list" 520 "" || rc=1
  first=$(iso_result_of "$rundir/smoke-iso")
  note "isolate: $first"
  # Where the scan found the slot(s) (MIRROR_ISOLATE_SCAN, logged when there was one) and the verdict's own words.
  local scanl isol
  scanl=$(grep -h ' MIRROR_ISOLATE_SCAN ' "$rundir"/smoke-iso/layer-*.log 2>/dev/null | head -1)
  [ -n "$scanl" ] && note "scan: relocs=$(fv "$scanl" relocs) symver=$(fv "$scanl" symver) path=$(fv "$scanl" path) how=$(fv "$scanl" how)"
  isol=$(grep -h ' MIRROR_ISOLATE ' "$rundir"/smoke-iso/layer-*.log 2>/dev/null | head -1)
  [ -n "$isol" ] && echo "${isol#* MIRROR_ISOLATE }" | cut -c1-400
  case $first in
    ok)
      judge_iso_ok iso || rc=1
      for d in fullcopy uffd_sync; do
        iso_run "iso-$d" "$list" 520 "$d" || rc=1
        judge_iso_ok "iso-$d" || rc=1
      done
      if have_display; then
        iso_run iso-win bda,present 520 "" --windowed --frames 60 || rc=1
        judge_iso_ok iso-win || rc=1
      else
        note "no display: iso-win skipped"
      fi
      ;;
    fallback:*)
      reason=${first#fallback:}
      note "isolation fallback reason=$reason detail=$(fv "$isol" detail): FAIL; remaining iso runs skipped"
      echo "FAIL: isolation fell back with reason=$reason (docs/WP12_GOT_CORE.md section 5a); skipping the fullcopy / uffd_sync / windowed iso runs"
      rc=1
      # What the driver file itself says about the import, for a no_slot / interposed diagnosis.
      local icdp
      icdp=$(fv "$(grep -h ' MIRROR_ICD path=' "$rundir"/smoke-iso/layer-*.log 2>/dev/null | head -1)" path)
      if [ -f "$icdp" ] && command -v readelf >/dev/null 2>&1; then
        echo "relocations for amdgpu_device_initialize in $icdp:"
        readelf -rW "$icdp" 2>/dev/null | grep -E 'amdgpu_device_initialize' | head -4
        readelf -lW "$icdp" 2>/dev/null | grep -E 'GNU_RELRO' | head -1
        readelf -dW "$icdp" 2>/dev/null | grep -E 'FLAGS|NEEDED.*drm' | head -4
      fi
      ;;
    noop)
      note "isolation noop: FAIL (WDB_TEST_SAME_DEVICE=1 should give one card, not two)"
      echo "FAIL: MIRROR_ISOLATE result=noop (two physical devices) although WDB_TEST_SAME_DEVICE=1 asks for one card"
      rc=1
      ;;
    *)
      echo "FAIL: no MIRROR_ISOLATE line in the iso run"; rc=1
      ;;
  esac

  # icd_bringup with got (no layer; the probe path and the ICD_BRINGUP isolate= fields). It exits non-zero itself when
  # isolation says ok without an exact BDA replay; only result=ok passes. The iso runs above exported the layer's
  # environment (WDB_ENABLE=1 among it): it is removed here, because with the layer loaded into icd_bringup's own instance
  # VK_EXT_pci_bus_info is not visible and WDB_GPU_A matched no device (first RADV run, 2026-11-17). WDB_DISABLE=1 (the
  # manifest's disable_environment) keeps the layer out whatever else iso_run exported; the unset list keeps its knobs out.
  if [ -x "$bin/icd_bringup" ]; then
    local ib=$rundir/icd_bringup-iso l ibrc ires
    mkdir -p "$ib"
    env -u WDB_ENABLE -u WDB_MODE -u WDB_VERIFY -u WDB_TEST_MEM -u WDB_HUD -u WDB_DIRTY -u WDB_LOG_DIR -u VK_LOADER_DEBUG \
      WDB_DISABLE=1 WDB_TEST_SAME_DEVICE=1 WDB_TEST_ISOLATE=got AMD_VULKAN_ICD=RADV ${gpu_a_env[@]+"${gpu_a_env[@]}"} "$bin/icd_bringup" --selfcheck=warn > "$ib/out.txt" 2>&1
    ibrc=$?
    grep -E '^ICD_BRINGUP' "$ib/out.txt" | head -3
    if grep -q '^ICD_BRINGUP WARN chaos_selfcheck' "$ib/out.txt"; then
      echo "WARN: chaos collector self-check found differences on one device:"; grep '^ICD_BRINGUP chaos_selfcheck_diff' "$ib/out.txt" | head -20
      note "WARN chaos_selfcheck (iso run): $(grep -c '^ICD_BRINGUP chaos_selfcheck_diff' "$ib/out.txt") differing item(s)"
    fi
    l=$(grep -m1 '^ICD_BRINGUP icd_path=' "$ib/out.txt")
    if [ -z "$l" ]; then
      grep -E '^ICD_BRINGUP(_ERROR| FAIL)' "$ib/out.txt" | head -3
      echo "FAIL: icd_bringup (iso) printed no result line (exit $ibrc)"; rc=1
    else
      ires=$(fv "$l" result):$(fv "$l" reason)
      note "icd_bringup isolate=$(fv "$l" isolate) result=$(fv "$l" result) reason=$(fv "$l" reason) bda_replay=$(fv "$l" bda_replay) exit=$ibrc"
      case $ires in
        ok:*) [ "$ibrc" -eq 0 ] || { echo "FAIL: icd_bringup (iso) exit $ibrc ($ires)"; rc=1; } ;;
        *) echo "FAIL: icd_bringup (iso) result=$ires (only ok is accepted)"; rc=1 ;;
      esac
    fi
  fi
  return "$rc"
}

# hud_draw_note <dir>: the overlay's HUD_SWAPCHAIN line and its last present-path cost (HUD_LAYER) into the step's notes.
hud_draw_note() {
  local sc hl
  sc=$(grep -hoE 'HUD_SWAPCHAIN .*' "$1"/layer-*.log 2>/dev/null | head -1)
  hl=$(grep -hoE 'HUD_LAYER .*' "$1"/layer-*.log 2>/dev/null | grep -v 'present_cpu_p50_us=-' | tail -1)
  note "HUD_SWAPCHAIN usage_added=$(fv "$sc" usage_added) mode=$(fv "$sc" mode) format=$(fv "$sc" format)"
  note "HUD present_cpu_p50_us=$(fv "$hl" present_cpu_p50_us) p99_us=$(fv "$hl" present_cpu_p99_us) submit_p50_us=$(fv "$hl" present_submit_p50_us) submit_p99_us=$(fv "$hl" present_submit_p99_us)"
}

step_vkcube_mirror() {
  gpu_required
  command -v vkcube >/dev/null 2>&1 || skip "vkcube not installed (package vulkan-tools)"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  mirror_env
  export WDB_HUD=compact WDB_LOG_DIR=$rundir/vkcube-mirror
  mkdir -p "$WDB_LOG_DIR"
  vkcube --c 600 > "$WDB_LOG_DIR/vkcube.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcube.out" | tail -20
  if ls "$WDB_LOG_DIR"/layer-*.log >/dev/null 2>&1; then
    mirror_lines "$WDB_LOG_DIR/mirror-lines.txt" "$WDB_LOG_DIR"/layer-*.log
    local st
    st=$(grep -h 'MIRROR_STATS ' "$WDB_LOG_DIR"/layer-*.log | tail -1)
    [ -n "$st" ] && note "b_state=$(field "$st" b_state) b_exec=$(field "$st" b_exec) a_submits=$(field "$st" a_submits) b_submits=$(field "$st" b_submits)"
    grep -q ' MIRROR_TOPOLOGY ' "$WDB_LOG_DIR"/layer-*.log || { echo "FAIL: mirror did not engage in vkcube"; rc=1; }
    hud_draw_note "$WDB_LOG_DIR"
  else
    echo "FAIL: no layer log from vkcube"; rc=1
  fi
  return "$rc"
}

# Chaos report (WDB_TEST_CHAOS=1, docs/DESIGN.md "Chaos mode", C0/C1): optional, only when a second display device is present (the
# iGPU or another card, i.e. WDB_GPU_A is set). A short wdb_smoke run (else vkcheck) with that device as B: the layer logs MIRROR_CHAOS
# and the CHAOS_DIFF report (what differs between A and B) and the application runs on A alone, B does not execute yet. The vulkaninfo
# JSON of every display device goes into the bundle too (host, layer off). Judged on the report existing (CHAOS_DIFF_SUMMARY), not on B.
# GPU index in `vulkaninfo --summary` of the n-th device (default 1st) with this PCI vendor / device ID: "GPU<i>:" blocks list vendorID then
# deviceID. Prints nothing when there is none. The summary has no PCI bus info, so the PCI IDs (the same ones sysfs and MIRROR_CHAOS carry) are the key.
vk_summary_index() { # <summary file> <vendor 0x....> <device 0x....> [nth]
  awk -v v="$2" -v dv="$3" -v nth="${4:-1}" '
    /^GPU[0-9]+:/ {idx = $1; sub(/^GPU/, "", idx); sub(/:.*/, "", idx); vid = ""}
    /vendorID[ ]*=/ {vid = tolower($NF)}
    /deviceID[ ]*=/ {if (vid == tolower(v) && tolower($NF) == tolower(dv) && ++n == nth) {print idx; exit}}
  ' "$1"
}

step_chaos_report() {
  gpu_required
  local gb="" row bdf pick
  # B (kit_gpus.sh chaos_pick_b): A's vendor or AMD, the integrated one first; a pair on two vendors' drivers is skipped for now.
  pick=$(chaos_pick_b "${gpu_a:-}")
  case $pick in skip\ *) skip "${pick#skip }" ;; esac
  gb=${pick#ok}
  gb=${gb# }
  command -v vulkaninfo >/dev/null 2>&1 || note "vulkaninfo not installed: no JSON captured"
  [ -x "$bin/wdb_smoke" ] || [ -x "$bin/vkcheck" ] || skip "bin/wdb_smoke and bin/vkcheck missing"
  local d=$rundir/chaos_report rc=0 i sum pci pvend seen
  mkdir -p "$d"
  if command -v vulkaninfo >/dev/null 2>&1; then
    # vulkaninfo --summary first: find the GPU index of A and of B (by PCI vendor / device ID, the n-th match when both share an ID), then dump
    # --json=<idx> for exactly those two. --json=<n> writes VP_VULKANINFO_<device>.json into the current directory.
    DISABLE_MANGOHUD=1 timeout -k 5 60 vulkaninfo --summary > "$d/vulkaninfo-summary.txt" 2>&1 || note "vulkaninfo --summary failed"
    seen=""
    for row in "A:$gpu_a" "B:$gb"; do
      bdf=${row#*:}
      [ -n "$bdf" ] || continue
      pci=$(cat "${WDB_SYSFS_ROOT:-/sys}/bus/pci/devices/$bdf/device" 2>/dev/null)
      pvend=$(cat "${WDB_SYSFS_ROOT:-/sys}/bus/pci/devices/$bdf/vendor" 2>/dev/null)
      i=""
      if [ -n "$pci" ] && [ -n "$pvend" ]; then
        local nth=1
        case " $seen " in *" $pci "*) nth=2 ;; esac
        i=$(vk_summary_index "$d/vulkaninfo-summary.txt" "$pvend" "$pci" "$nth")
        seen="$seen $pci"
      fi
      if [ -z "$i" ]; then note "vulkaninfo: no GPU in --summary for ${row%%:*}=$bdf (device ${pci:-unknown}); its JSON is not captured"; continue; fi
      mkdir -p "$d/vulkaninfo-json$i"
      (cd "$d/vulkaninfo-json$i" && DISABLE_MANGOHUD=1 timeout -k 5 60 vulkaninfo --json="$i" > stdout.txt 2> stderr.txt) || note "vulkaninfo --json=$i failed"
      note "vulkaninfo ${row%%:*}=$bdf -> GPU$i (json in vulkaninfo-json$i)"
    done
    note "vulkaninfo json: $(find "$d" -name 'VP_VULKANINFO_*.json' | wc -l | tr -d ' ') file(s)"
  fi
  # No mirror_env: that sets WDB_TEST_SAME_DEVICE=1, which is a conflict under chaos.
  local -a chaos_env=(env -u WDB_TEST_SAME_DEVICE -u WDB_TEST_ISOLATE -u WDB_MIRROR_STRICT -u WDB_GPU_B WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_CHAOS=1
    "WDB_GPU_A=$gpu_a" AMD_VULKAN_ICD=RADV VK_LOADER_DEBUG=layer "WDB_LOG_DIR=$d")
  [ -z "$gb" ] || chaos_env+=("WDB_GPU_B=$gb")
  if [ -x "$bin/wdb_smoke" ]; then
    echo "wdb_smoke --scenario compute,fences (WDB_TEST_CHAOS=1 WDB_GPU_A=$gpu_a${gb:+ WDB_GPU_B=$gb})"
    "${chaos_env[@]}" "$bin/wdb_smoke" --scenario compute,fences --out "$d" --timeout 120 --global-timeout 300 > "$d/stdout.txt" 2> "$d/stderr.txt" || rc=$?
    grep -E '^(SMOKE|FAIL)' "$d/stdout.txt" | cut -c1-300
    grep -q '^SMOKE_RESULT ' "$d/stdout.txt" || { echo "FAIL: no SMOKE_RESULT line (exit $rc)"; rc=1; }
    # Chaos exec (docs/CHAOS_EXEC.md): a hetero B now executes; what the layer allocated on B stays below its cap (critique 14)
    grep -q '^SMOKE_RESULT .* fail=0 ' "$d/stdout.txt" || { echo "FAIL: $(grep '^SMOKE_RESULT' "$d/stdout.txt")"; rc=1; }
    local bl peak cap
    while IFS= read -r bl; do
      peak=$(printf '%s\n' "$bl" | grep -oE 'peak=[0-9]+' | cut -d= -f2); cap=$(printf '%s\n' "$bl" | grep -oE 'cap_mb=[0-9]+' | cut -d= -f2)
      [ -n "$peak" ] && [ -n "$cap" ] && [ "$peak" -lt $((cap << 20)) ] || { echo "FAIL: B budget: ${bl##*MIRROR_CHAOS_BUDGET }"; rc=1; }
    done < <(grep -h ' MIRROR_CHAOS_BUDGET ' "$d"/layer-*.log 2>/dev/null)
    grep -h ' MIRROR_CHAOS_BUDGET ' "$d"/layer-*.log 2>/dev/null | sed 's/.*MIRROR_CHAOS_BUDGET /chaos budget: /' | head -3
  else
    echo "vkcheck (WDB_TEST_CHAOS=1 WDB_GPU_A=$gpu_a${gb:+ WDB_GPU_B=$gb})"
    "${chaos_env[@]}" timeout -k 5 120 "$bin/vkcheck" > "$d/stdout.txt" 2> "$d/stderr.txt" || rc=$?
  fi
  if ls "$d"/layer-*.log >/dev/null 2>&1; then
    grep -hE ' (MIRROR_CHAOS|MIRROR_CHAOS_MAP|MIRROR_CHAOS_INTERSECT|MIRROR_CHAOS_DEVICE_B|MIRROR_CHAOS_BUDGET|MIRROR_B_DEGRADED|MIRROR_FALLBACK|CHAOS_DIFF|CHAOS_DIFF_SUMMARY|CHAOS_DIFF_SKIPPED|MIRROR_CHAOS_ISOLATE_IGNORED) ' "$d"/layer-*.log > "$d/chaos-lines.txt" 2>/dev/null
    sum=$(grep -h ' CHAOS_DIFF_SUMMARY ' "$d"/layer-*.log 2>/dev/null | head -1)
    if [ -n "$sum" ]; then
      note "${sum#*CHAOS_DIFF_SUMMARY }"
      echo "chaos report: ${sum#*CHAOS_DIFF_SUMMARY } ($(grep -c ' CHAOS_DIFF kind=' "$d/chaos-lines.txt") difference records, $d/chaos-lines.txt)"
    else
      echo "FAIL: no CHAOS_DIFF_SUMMARY: $(grep -h ' MIRROR_FALLBACK ' "$d"/layer-*.log | head -1 | grep -oE 'reason=[^ ]+ ?(strict=[01])?')"
      note "no report: $(grep -hoE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$d"/layer-*.log | head -1)"
      rc=1
    fi
  else
    echo "FAIL: no layer log (did the layer load? see step-chaos_report.log)"
    rc=1
  fi
  return "$rc"
}

# mem_shadow (tests/integration) on this kernel (WP11a): the twin-diff write-back of shadowed memory is byte-exact on A (gpu_half: a
# GPU write into the same page survives a CPU write next to it), the initial contents of A match the shadow (dirty_init), what the
# GPU wrote before the first map survives (gpu_first), freed never-mapped shadows leave the tracker (never_mapped), and the
# dirty backend's faults / scans work here, under each backend the game can get. One card, so B only records: this proves the A
# side. Then the same inside pressure-vessel (what Proton gets) when the kit is visible there. One MEM_SHADOW_RESULT line per run
# in shadow_uffd/results.txt (summarised in summary.txt); a run killed after 90 s is recorded as result=TIMEOUT.
# `shadow` means the shadow rung: no direct_a under record_only, and (since 2026-11-17) the shared rungs capped as by no_shared,
# which mem_shadow also adds itself. On the first RADV run `shadow` only did the former, the dma-buf probe passed and the ceiling
# was dmabuf (every allocation shared, nothing shadowed: shadow_allocs=0 made every check that needs a shadow fail and the rest
# pass without testing anything). shadow_allocs= in the summary must be > 0.
shadow_backends=(uffd_async uffd_sync fullcopy)
shadow_modes=(default gpu_half dirty_init gpu_first never_mapped)

# run_mem_shadow_set <host|pv> [pv_run prefix...]: every backend x mode; returns the number of failed runs.
run_mem_shadow_set() {
  local where=$1
  shift
  local d=$rundir/shadow_uffd/$where b m arg rc res fails=0
  mkdir -p "$d"
  for b in "${shadow_backends[@]}"; do
    for m in "${shadow_modes[@]}"; do
      arg=$m
      [ "$m" = default ] && arg=""
      "$@" env WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=record_only WDB_DIRTY="$b" AMD_VULKAN_ICD=RADV ${gpu_a_env[@]+"${gpu_a_env[@]}"} \
        MEM_SHADOW_BIG_MIB=256 timeout -k 10 90 "$bin/mem_shadow" "$d/$b-$m.log" shadow ${arg:+"$arg"} > "$d/$b-$m.txt" 2>&1
      rc=$?
      if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "TIMEOUT: $where WDB_DIRTY=$b mode=$m killed after 90 s"
        res="MEM_SHADOW_RESULT mode=$m backend=- result=TIMEOUT(90s)"
      else
        res=$(grep -m1 '^MEM_SHADOW_RESULT ' "$d/$b-$m.txt")
        [ -n "$res" ] || res="MEM_SHADOW_RESULT mode=$m backend=- result=FAIL(exit_$rc,no_result_line)"
      fi
      [ "$rc" -eq 0 ] || fails=$((fails + 1))
      echo "$where requested=$b exit=$rc ${res#MEM_SHADOW_RESULT }" | tee -a "$rundir/shadow_uffd/results.txt"
      [ "$rc" -eq 0 ] || grep -E '^FAIL' "$d/$b-$m.txt" | head -3
    done
  done
  return "$fails"
}

step_shadow_uffd() {
  gpu_required
  [ -x "$bin/mem_shadow" ] || skip "bin/mem_shadow missing"
  mkdir -p "$rundir/shadow_uffd"
  : > "$rundir/shadow_uffd/results.txt"
  local rc=0 hf pf sniper probe lp
  run_mem_shadow_set host
  hf=$?
  note "host: $hf failed of $((${#shadow_backends[@]} * ${#shadow_modes[@]}))"
  [ "$hf" -eq 0 ] || rc=1
  if sniper=$(find_sniper); then
    # shellcheck disable=SC2016  # expanded by the shell inside the container
    probe=$(pv_run "$sniper" sh -c 'echo pv=ok; [ -x "$1" ] && [ -d "$2" ] && echo kit=yes; :' sh "$bin/mem_shadow" "$rundir/shadow_uffd" 2>/dev/null)
    case $probe in
      *kit=yes*)
        # The layer must load inside the container too (its manifest under $HOME is shared in): one vkcheck with the loader's
        # layer debug, as in vkcheck_pv. Without the loader line every mem_shadow run there would test no layer at all.
        lp=$rundir/shadow_uffd/pv-vkcheck.out
        : > "$lp"
        [ -x "$bin/vkcheck" ] && pv_run "$sniper" env WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 VK_LOADER_DEBUG=layer AMD_VULKAN_ICD=RADV ${gpu_a_env[@]+"${gpu_a_env[@]}"} \
          WDB_LOG_DIR="$rundir/shadow_uffd" timeout -k 5 60 "$bin/vkcheck" > "$lp" 2>&1
        if grep -qE 'Insert instance layer.*VK_LAYER_WDB_afr' "$lp"; then
          run_mem_shadow_set pv pv_run "$sniper"
          pf=$?
          note "pressure-vessel: $pf failed"
          [ "$pf" -eq 0 ] || rc=1
        else
          note "pressure-vessel: skipped, the WDB layer is not loaded there (no loader line for VK_LAYER_WDB_afr in shadow_uffd/pv-vkcheck.out)"
          echo "pressure-vessel: skipped: the WDB layer manifest is not visible inside pressure-vessel (see shadow_uffd/pv-vkcheck.out)"
        fi
        ;;
      *pv=ok*) note "pressure-vessel: kit or run dir not visible (unpack under \$HOME)"; echo "pressure-vessel: kit or run dir not visible; host only" ;;
      *) note "pressure-vessel: did not run"; echo "pressure-vessel: did not run; host only" ;;
    esac
  else
    note "pressure-vessel: SteamLinuxRuntime_sniper not found"
  fi
  return "$rc"
}

# ---- HUD (docs/HUD.md) -----------------------------------------------------------------------------------------
# Each AMD card's HUD sources, copied as they are (gpu_metrics is binary) so the parsers can be checked against this kernel
# and card: hud-fixtures/<bdf>/. Then DRM fdinfo samples of a running Vulkan process (the HUD's per-process source).
step_hud_fixtures() {
  local sys=${WDB_SYSFS_ROOT:-/sys} out=$rundir/hud-fixtures d v c b n=0 f h hd
  display_devices | awk '$6 == "amd" {f = 1} END {exit !f}' || skip "no AMD device: the HUD sources captured here (gpu_metrics, hwmon, mem_info_*, pp_dpm_*) are amdgpu's; the driver is $(kit_driver)"
  mkdir -p "$out"
  for d in "$sys"/bus/pci/devices/*; do
    [ -r "$d/vendor" ] && [ -r "$d/class" ] || continue
    v=$(cat "$d/vendor" 2>/dev/null)
    c=$(cat "$d/class" 2>/dev/null)
    case $v:$c in 0x1002:0x03????) ;; *) continue ;; esac
    b=$(basename "$d")
    n=$((n + 1))
    mkdir -p "$out/$b"
    for f in vendor device class boot_vga gpu_metrics gpu_busy_percent mem_info_vram_used mem_info_vram_total pp_dpm_sclk pp_dpm_mclk \
      current_link_speed current_link_width; do
      [ -e "$d/$f" ] || { echo "$f" >> "$out/$b/MISSING"; continue; }
      # dd, not a text tool: gpu_metrics is binary
      timeout 10 dd if="$d/$f" of="$out/$b/$f" bs=4096 count=1 2>/dev/null || echo "$f (read failed)" >> "$out/$b/MISSING"
    done
    for h in "$d"/hwmon/hwmon*; do
      [ -d "$h" ] || continue
      hd=$out/$b/hwmon/$(basename "$h")
      mkdir -p "$hd"
      for f in "$h"/name "$h"/temp*_label "$h"/temp*_input "$h"/power1_* "$h"/fan1_input; do
        [ -e "$f" ] || continue
        timeout 10 cat "$f" > "$hd/$(basename "$f")" 2>/dev/null || echo "hwmon/$(basename "$h")/$(basename "$f") (read failed)" >> "$out/$b/MISSING"
      done
    done
    if [ -s "$out/$b/gpu_metrics" ]; then
      note "$b: gpu_metrics $(wc -c < "$out/$b/gpu_metrics" | tr -d ' ') bytes, structure_size $(od -An -tu2 -N2 "$out/$b/gpu_metrics" | tr -d ' ') v$(od -An -tu1 -j2 -N1 "$out/$b/gpu_metrics" | tr -d ' ')_$(od -An -tu1 -j3 -N1 "$out/$b/gpu_metrics" | tr -d ' ')"
    else
      note "$b: no gpu_metrics"
    fi
    [ -f "$out/$b/MISSING" ] && note "$b: missing $(paste -sd, "$out/$b/MISSING")"
  done
  ls -l /dev/dri > "$out/dev-dri.txt" 2>&1
  for f in "$sys"/class/drm/*/device; do
    [ -e "$f" ] && echo "$f -> $(readlink "$f")"
  done > "$out/drm-links.txt" 2>/dev/null
  echo "AMD cards captured: $n"
  [ "$n" -gt 0 ] || note "no AMD card under $sys"
  hud_fdinfo_sample "$out/fdinfo"
  (cd "$rundir" && find hud-fixtures -type f | sort | head -80)
  return 0
}

# hud_fdinfo_sample <dir>: three samples, 1 s apart, of the DRM fds' fdinfo of a running Vulkan process without the layer
# (vkcube when there is a display, else wdb_smoke, which runs its scenarios in child processes), so that drm-engine-*
# deltas and the drm-*-vram keys of this kernel can be checked. The application runs in its own process group (setsid),
# killed as a whole afterwards: wdb_smoke's scenario children must not outlive the step. wdb_smoke's own results go to
# the run dir (hud-fdinfo-smoke/), not among the samples.
hud_fdinfo_sample() {
  local out=$1 app pid i p fd l nf na sid=()
  mkdir -p "$out"
  command -v setsid >/dev/null 2>&1 && sid=(setsid)
  if have_display && command -v vkcube >/dev/null 2>&1; then
    app=vkcube
    AMD_VULKAN_ICD=RADV "${sid[@]}" vkcube --c 400 > "$out/app.out" 2>&1 &
  elif [ -x "$bin/wdb_smoke" ]; then
    app=wdb_smoke
    mkdir -p "$rundir/hud-fdinfo-smoke"
    AMD_VULKAN_ICD=RADV "${sid[@]}" "$bin/wdb_smoke" --scenario all --out "$rundir/hud-fdinfo-smoke" --timeout 60 --global-timeout 90 \
      > "$out/app.out" 2>&1 &
  else
    note "fdinfo: no vkcube (or no display) and no bin/wdb_smoke: not sampled"
    echo "fdinfo: no Vulkan application to sample"
    return 0
  fi
  pid=$!
  for i in 1 2 3; do
    sleep 1
    for p in $(pgrep -u "$(id -u)" -x "$app" 2>/dev/null); do
      for fd in /proc/"$p"/fd/*; do
        l=$(readlink "$fd" 2>/dev/null) || continue
        case $l in /dev/dri/*) cat "/proc/$p/fdinfo/${fd##*/}" > "$out/s$i-pid$p-fd${fd##*/}.txt" 2>/dev/null || true ;; esac
      done
    done
  done
  # The whole group when setsid made one (its leader is $pid), else the process alone.
  if [ ${#sid[@]} -gt 0 ]; then kill -- "-$pid" 2>/dev/null; else kill "$pid" 2>/dev/null; fi
  wait "$pid" 2>/dev/null
  nf=$(find "$out" -name 's*-pid*-fd*.txt' | wc -l | tr -d ' ')
  na=$(grep -l 'drm-driver:.*amdgpu' "$out"/s*-pid*-fd*.txt 2>/dev/null | wc -l | tr -d ' ')
  note "fdinfo: $nf samples from $app ($na amdgpu)"
  echo "fdinfo: $nf samples from $app ($na amdgpu)"
  return 0
}

# The HUD inside pressure-vessel, where the game runs: which sysfs sources and whether the process's own DRM fdinfo are
# readable there (vkcheck with WDB_HUD=compact; wdb_smoke, longer-lived, when vkcheck exits before the first HUD sample),
# and, with a display, the overlay itself (wdb_smoke present_static, windowed).
step_hud_pv() {
  gpu_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  local sniper how=vkcheck st un
  sniper=$(find_sniper) || skip "SteamLinuxRuntime_sniper not found under any Steam library"
  mirror_env
  export WDB_HUD=compact WDB_HUD_PERIOD_MS=100 WDB_LOG_DIR=$rundir/hud-pv
  mkdir -p "$WDB_LOG_DIR"
  pv_run "$sniper" "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  if ! grep -qs ' HUD_STATS ' "$WDB_LOG_DIR"/layer-*.log && [ -x "$bin/wdb_smoke" ]; then
    how=wdb_smoke
    pv_run "$sniper" "$bin/wdb_smoke" --scenario compute,upload_readback,churn --out "$WDB_LOG_DIR" --timeout 60 --global-timeout 120 \
      > "$WDB_LOG_DIR/wdb_smoke.out" 2>&1
  fi
  if have_display && [ -x "$bin/wdb_smoke" ]; then
    pv_run "$sniper" "$bin/wdb_smoke" --scenario present_static --windowed --frames 180 --out "$WDB_LOG_DIR" --timeout 60 --global-timeout 120 \
      > "$WDB_LOG_DIR/wdb_smoke-present.out" 2>&1
    hud_draw_note "$WDB_LOG_DIR"
  else
    note "overlay not tried (no display or no bin/wdb_smoke)"
  fi
  grep -hE ' HUD_(INIT|THREAD|DEVICE|SOURCE|STATS|LAYER|SWAPCHAIN|SKIP|DISABLED|BUDGET) ' "$WDB_LOG_DIR"/layer-*.log 2>/dev/null | sed -E 's/^.* (HUD_)/\1/' \
    | awk '!seen[$0]++' > "$WDB_LOG_DIR/hud-lines.txt"
  head -40 "$WDB_LOG_DIR/hud-lines.txt"
  st=$(grep -m1 '^HUD_STATS ' "$WDB_LOG_DIR/hud-lines.txt")
  [ -n "$st" ] || { note "no HUD_STATS ($how)"; echo "FAIL: no HUD_STATS line inside pressure-vessel"; return 1; }
  note "via $how: src=$(fv "$st" src) proc_src=$(fv "$st" proc_src) busy=$(fv "$st" busy) sclk_mhz=$(fv "$st" sclk_mhz) t_junc_c=$(fv "$st" t_junc_c) power_w=$(fv "$st" power_w)"
  un=$(grep -oE '^HUD_SOURCE gpu=[A-Z] bdf=[^ ]+ src=[a-z0-9_]+ state=unavailable reason=[^ ]+' "$WDB_LOG_DIR/hud-lines.txt" \
    | sed -E 's/.* src=([a-z0-9_]+) state=unavailable reason=/\1:/' | sort -u | paste -sd, -)
  note "unavailable: ${un:-none}"
  return 0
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
outcome() {  # outcome <label> <files...>: one block of key=value facts from the mirror lines of a run
  local label=$1
  shift
  local files=() f
  for f in "$@"; do [ -f "$f" ] && files+=("$f"); done
  if [ ${#files[@]} -eq 0 ]; then
    printf '  %-17s (no output: step skipped or failed before the layer ran)\n' "$label"
    return
  fi
  local icd diag topo mem dirty fb bring berr br pk=path
  icd=$(grep -h ' MIRROR_ICD ' "${files[@]}" 2>/dev/null | head -1)
  diag=$(grep -h ' MIRROR_ICD_DIAG icd ' "${files[@]}" 2>/dev/null | head -1)
  topo=$(grep -h ' MIRROR_TOPOLOGY ' "${files[@]}" 2>/dev/null | head -1)
  mem=$(grep -h ' MIRROR_MEM_INIT ' "${files[@]}" 2>/dev/null | head -1)
  dirty=$(grep -h ' MIRROR_DIRTY backend=' "${files[@]}" 2>/dev/null | head -1)
  fb=$(grep -h ' MIRROR_FALLBACK ' "${files[@]}" 2>/dev/null | head -1)
  bring=$(grep -h '^ICD_BRINGUP icd_path=' "${files[@]}" 2>/dev/null | head -1)
  berr=$(grep -hE '^ICD_BRINGUP(_ERROR | FAIL )' "${files[@]}" 2>/dev/null | head -1)
  if [ -n "$bring" ]; then
    # icd_bringup's result line carries the ICD and topology fields itself (no MIRROR_* lines without the layer)
    br="icd_bringup b_submit=$(fv "$bring" b_submit)"
    diag=$bring; topo=$bring; pk=icd_path
  elif [ -n "$berr" ]; then
    case $berr in
      ICD_BRINGUP_ERROR*) br="icd_bringup ERROR code=$(fv "$berr" code) vk=$(fv "$berr" vk) detail=$(fv "$berr" detail)" ;;
      *) br="icd_bringup FAIL step=$(printf '%s' "$berr" | cut -d' ' -f3) vk=$(fv "$berr" vk)" ;;
    esac
  elif [ -n "$fb" ]; then
    br="FAILED $(field "$fb" reason)"
  elif [ -n "$topo" ]; then
    br="ok (match=$(fv "$icd" match))"
  else
    br="no mirror lines"
  fi
  printf '  %-17s b_bringup=%s\n' "$label" "$br"
  [ -n "$bring$diag$topo" ] || return 0
  printf '  %-17s icd_path=%s build_id=%s iface=%s\n' "" "$(fv "$diag" "$pk")" "$(fv "$diag" build_id)" "$(fv "$diag" iface)"
  # WP12: with WDB_TEST_ISOLATE=got the isolation verdict is printed next to the topology, so a fallback run's probe-derived
  # vm_isolated / topology are never read as "isolated".
  local isov="" isol
  isol=$(grep -h ' MIRROR_ISOLATE ' "${files[@]}" 2>/dev/null | head -1)
  if [ -n "$isol" ]; then
    isov=" isolate=$(fv "$isol" result):$(fv "$isol" reason)"
  elif [ -n "$bring" ] && [ "$(fv "$bring" isolate)" = got ]; then
    isov=" isolate=$(fv "$bring" result):$(fv "$bring" reason)"
  fi
  # host_rung is MIRROR_TOPOLOGY's ceiling; host_rung_used is what the allocations got (MIRROR_MEM, every process's values: "dmabuf+shadow"
  # or "shadow" under a dmabuf ceiling means the shared rung fell back), "-" from a layer that does not log it.
  local used
  used=$(grep -ho ' MIRROR_MEM why=.* host_rung_used=[a-z+]*' "${files[@]}" 2>/dev/null | sed 's/.*host_rung_used=//' | grep -vx none | sort -u | paste -sd, -)
  printf '  %-17s topology=%s vm_isolated=%s (basis %s) bda_replay_b=%s b_exec=%s host_rung=%s host_rung_used=%s%s\n' "" "$(fv "$topo" topology)" \
    "$(fv "$topo" vm_isolated)" "$(fv "$topo" vm_basis)" "$(fv "$topo" bda_replay_b)" "$(fv "$topo" b_exec)" "$(fv "$topo" host_rung)" "${used:--}" "$isov"
  kit_addr_space "${files[@]}" | sed "s/^/  $(printf '%-17s' '') /"
  [ -n "$mem" ] && printf '  %-17s host_rung_ceiling=%s basis=%s dirty_tracking=%s\n' "" "$(fv "$mem" host_rung_ceiling)" \
    "$(fv "$mem" host_rung_basis)" "$(fv "$mem" dirty_tracking)"
  [ -n "$dirty" ] && printf '  %-17s dirty_backend=%s requested=%s flavour=%s kernel=%s tried=%s\n' "" "$(fv "$dirty" backend)" \
    "$(fv "$dirty" requested)" "$(fv "$dirty" flavour)" "$(fv "$dirty" kernel)" "$(fv "$dirty" tried)"
  return 0
}

write_outcomes() {  # write_outcomes <rundir>
  local r=$1
  echo
  echo "$(kit_driver_label)-sensitive outcomes (pressure-vessel is what Proton gets; '-' = not logged):"
  outcome vkcheck-host "$r"/vkcheck-host/layer-vkcheck-*.log
  outcome vkcheck-pv "$r"/vkcheck-pv/layer-vkcheck-*.log
  outcome icd_bringup "$r/icd_bringup/icd_bringup.out"
  outcome smoke-mirror "$r"/smoke-mirror/layer-*.log
  outcome smoke-mirror-full "$r"/smoke-mirror-full/layer-*.log
  outcome smoke-iso "$r"/smoke-iso/layer-*.log
  outcome icd_bringup-iso "$r/icd_bringup-iso/out.txt"
  if [ -d "$r/chaos_report" ]; then
    echo
    echo "chaos report (WDB_TEST_CHAOS=1; the second AMD device as B; chaos exec: B executes, docs/CHAOS_EXEC.md):"
    local cl
    for cl in MIRROR_CHAOS CHAOS_DIFF_SUMMARY MIRROR_CHAOS_INTERSECT MIRROR_TOPOLOGY MIRROR_B_DEGRADED MIRROR_CHAOS_BUDGET MIRROR_FALLBACK; do
      grep -h " $cl " "$r"/chaos_report/layer-*.log 2>/dev/null | head -1 | cut -c1-400 | sed 's/^[0-9]* T[^ ]* [A-Z]* /  /'
    done
    echo "  records: chaos_report/chaos-lines.txt; vulkaninfo JSON: chaos_report/vulkaninfo-json*/"
  fi
  echo
  echo "VM isolation (WDB_TEST_ISOLATE=got, WP12; the MIRROR_ISOLATE verdict per iso run):"
  kit_iso_note
  local isod isol
  for isod in smoke-iso smoke-iso-fullcopy smoke-iso-uffd_sync smoke-iso-win; do
    [ -d "$r/$isod" ] || continue
    isol=$(grep -h ' MIRROR_ISOLATE ' "$r/$isod"/layer-*.log 2>/dev/null | head -1)
    if [ -z "$isol" ]; then printf '  %-20s (no MIRROR_ISOLATE)\n' "$isod"; continue; fi
    printf '  %-20s result=%s reason=%s relocs=%s client=%s restored=%s calls=%s va=%s libdrm=%s\n' "$isod" "$(fv "$isol" result)" \
      "$(fv "$isol" reason)" "$(fv "$isol" relocs)" "$(fv "$isol" client)" "$(fv "$isol" restored)" "$(fv "$isol" calls)" "$(fv "$isol" va)" "$(fv "$isol" libdrm)"
    [ -s "$r/$isod/iso-verdict.txt" ] && printf '  %-20s %s\n' "" "$(head -1 "$r/$isod/iso-verdict.txt")"
    [ "$(fv "$isol" result)" = fallback ] && printf '  %-20s detail=%s\n' "" "$(fv "$isol" detail)"
    [ "$(fv "$isol" result)" = fallback ] && printf '  %-20s (fallback: B only records; topology / vm_isolated above are the probes, not isolation)\n' ""
  done
  local ibi
  ibi=$(grep -h '^ICD_BRINGUP icd_path=' "$r"/icd_bringup-iso/out.txt 2>/dev/null | head -1)
  [ -n "$ibi" ] && printf '  %-20s isolate=%s result=%s reason=%s bda_replay=%s\n' "icd_bringup-iso" "$(fv "$ibi" isolate)" \
    "$(fv "$ibi" result)" "$(fv "$ibi" reason)" "$(fv "$ibi" bda_replay)"
  echo
  echo "shadow write-back on this kernel (mem_shadow, record_only B; A-side exactness; 'requested' -> the backend actually selected):"
  if [ -s "$r/shadow_uffd/results.txt" ]; then
    awk '{
      delete f
      for (i = 2; i <= NF; i++) { k = $i; sub(/=.*/, "", k); v = $i; sub(/^[^=]*=/, "", v); f[k] = v }
      printf "  %-4s %-10s -> %-10s %-10s %-5s gpu_lost=%s cpu_lost=%s garbage=%s diff_bytes=%s scan_us=%s diff_us=%s init_zero_us_max=%s shadow_allocs=%s\n",
        $1, f["requested"], f["backend"], f["mode"], f["result"], f["gpu_lost"], f["cpu_lost"], f["garbage"], f["diff_bytes"], f["scan_us"], f["diff_us"], f["init_zero_us_max"], f["shadow_allocs"]
    }' "$r/shadow_uffd/results.txt"
  else
    echo "  (no results: step skipped or failed before mem_shadow ran)"
  fi
  echo
  echo "HUD (docs/HUD.md; the first HUD_STATS line, and the sources that were unavailable):"
  local hl hf
  for hl in smoke-mirror hud-pv; do
    hf=$(grep -lsE ' HUD_STATS ' "$r/$hl"/layer-*.log | head -1)
    if [ -z "$hf" ]; then
      printf '  %-17s no HUD_STATS\n' "$hl"
      continue
    fi
    printf '  %-17s %s\n' "$hl" "$(grep -m1 -oE 'HUD_STATS .*' "$hf" | cut -c1-300)"
    printf '  %-17s unavailable: %s\n' "" "$(grep -hoE 'HUD_SOURCE gpu=[A-Z] bdf=[^ ]+ src=[a-z0-9_]+ state=unavailable reason=[^ ]+' "$r/$hl"/layer-*.log \
      | sed -E 's/.* src=([a-z0-9_]+) state=unavailable reason=/\1:/' | sort -u | paste -sd, -)"
  done
  echo
  echo "HUD overlay (HUD_SWAPCHAIN, and the last HUD_LAYER present-path cost: us, the driver's vkQueueSubmit included / alone):"
  local sc hc
  for hl in vkcube-mirror hud-pv; do
    sc=$(grep -hoE 'HUD_SWAPCHAIN .*' "$r/$hl"/layer-*.log 2>/dev/null | head -1)
    hc=$(grep -hoE 'HUD_LAYER .*' "$r/$hl"/layer-*.log 2>/dev/null | grep -v 'present_cpu_p50_us=-' | tail -1)
    printf '  %-17s %s\n' "$hl" "${sc:-no HUD_SWAPCHAIN}"
    [ -n "$hc" ] && printf '  %-17s present_cpu_p50_us=%s present_cpu_p99_us=%s present_submit_p50_us=%s present_submit_p99_us=%s fps=%s\n' "" \
      "$(fv "$hc" present_cpu_p50_us)" "$(fv "$hc" present_cpu_p99_us)" "$(fv "$hc" present_submit_p50_us)" "$(fv "$hc" present_submit_p99_us)" "$(fv "$hc" fps)"
    grep -hoE '(HUD_SKIP|HUD_DISABLED|HUD_BUDGET) .*' "$r/$hl"/layer-*.log 2>/dev/null | sort -u | head -3 | sed "s/^/  $(printf '%-17s' '') /"
  done
  echo
  echo "wdb_smoke results (failed and skipped scenarios, then each distinct failure reason with its count):"
  local v d res
  for v in plain recon mirror mirror-full iso iso-fullcopy iso-uffd_sync plain-win recon-win mirror-win mirror-full-win iso-win; do
    d=$r/smoke-$v
    [ -d "$d" ] || continue
    res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" 2>/dev/null | tail -1)
    printf '  %-17s %s\n' "$v" "${res:-no result}"
    res=$(grep -oE '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" 2>/dev/null | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
    [ -n "$res" ] && printf '  %-17s failed: %s\n' "" "$res"
    grep -E '^SMOKE scenario=[a-z_]+ result=skip' "$d/stdout.txt" 2>/dev/null | sed -E 's/^SMOKE scenario=([a-z_]+) result=skip reason=("[^"]*"|[^ ]*).*/\1 \2/' \
      | sed "s/^/  $(printf '%-17s' '') skipped: /" | cut -c1-200
    grep -E '^SMOKE scenario=[a-z_]+ result=fail' "$d/stdout.txt" 2>/dev/null | grep -oE 'reason=("[^"]*"|[^ ]*)' | cut -c1-160 | sort | uniq -c | sort -rn | head -3 \
      | sed "s/^ */  $(printf '%-17s' '') x/"
  done
  return 0
}

# ---- Manual steps -----------------------------------------------------------------------------
# The WDB_GPU_A line of the manual-steps text: why the launch lines carry it (or that one GPU needs no naming).
manual_gpu_a_note() {
  if [ -n "$gpu_a" ]; then
    echo "WDB_GPU_A=$gpu_a is in every line below: it is the discrete card (lspci -nn lists your GPUs; the iGPU, if enabled, must NOT be A)."
  else
    echo "Only one display device was found, so the lines carry no WDB_GPU_A. If you enable the iGPU later, add WDB_GPU_A=<BDF of the discrete card> (lspci -nn)."
  fi
}

# M1c: the optional chaos report-only run. Only printed with a second display device present (WDB_GPU_A set), as it needs a B that is not A.
manual_chaos_step() {
  local r=$1 mh=$2 pick
  [ -n "$gpu_a" ] || return 0
  pick=$(chaos_pick_b "$gpu_a")
  case $pick in
    skip\ *)
      # No launch line that cannot work (an NVIDIA A cannot see an AMD iGPU B: bring_up:gpu_b_not_found).
      printf 'M1c (optional) chaos report: not offered on this machine: %s.\n' "${pick#skip }"
      return 0
      ;;
  esac
  cat <<EOF2
M1c (optional, iGPU enabled) chaos report: the iGPU as B. Nothing is mirrored; the layer logs MIRROR_CHAOS and CHAOS_DIFF lines (what
    differs between A and the iGPU) and the game runs on A alone. Play 1 minute, then grep the layer log for MIRROR_CHAOS and
    CHAOS_DIFF (MIRROR_RUNBOOK.md M1c):
  $bin/gpu_log.sh $r/m1c-chaos
WDB_ENABLE=1 WDB_GPU_A=$gpu_a WDB_MODE=mirror WDB_TEST_CHAOS=1 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m1c-chaos AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m1c-chaos,log_duration=120,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m1c-chaos VKD3D_DEBUG=warn %command%
EOF2
}

manual_steps() {
  local r=$1 mh="MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf"
  cat <<EOF
================================================================================
NEXT: manual Darktide sessions (Steam app id $APPID). Full text: MIRROR_RUNBOOK.md
Before EACH run, in a terminal:   $bin/gpu_log.sh <that run's directory>   (Ctrl-C after quitting the game)
Steam > Darktide > Properties > General > Launch Options (one line each). Each run logs into its own directory.
$(manual_gpu_a_note)

M0  budget check, NO mirror (reach the Mourningstar, play 2 minutes)
  $bin/gpu_log.sh $r/m0-budget50
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m0-budget50 AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m0-budget50,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m0-budget50 VKD3D_DEBUG=warn %command%
  If the game refuses to start, crashes, stutters badly or warns about video memory: retry at 75% and write what happened
  into $r/notes.txt:
  $bin/gpu_log.sh $r/m0-budget75
WDB_ENABLE=1 ${ga_opt}WDB_MODE=recon WDB_HUD=compact WDB_BUDGET_PCT=75 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m0-budget75 AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m0-budget75,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m0-budget75 VKD3D_DEBUG=warn %command%

M1  mirror (in-game: LOW textures; 10 minutes: Mourningstar hub, then a Psykhanium session)
    Expected: about 0.4-0.55x the M0 FPS, no hangs. Use the line with the budget that worked in M0:
  $bin/gpu_log.sh $r/m1-mirror
WDB_ENABLE=1 ${ga_opt}WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_RECON=1 WDB_VERIFY=1 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m1-mirror AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m1-mirror,log_duration=600,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m1-mirror VKD3D_DEBUG=warn %command%
  (M0 needed 75%:)
WDB_ENABLE=1 ${ga_opt}WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_HUD=compact WDB_BUDGET_PCT=75 WDB_RECON=1 WDB_VERIFY=1 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m1-mirror AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m1-mirror,log_duration=600,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m1-mirror VKD3D_DEBUG=warn %command%

M2  (optional) M1 with WDB_B_FAIL=lost: does B ever fail? (the game stops with a device-lost error if it does)
  $bin/gpu_log.sh $r/m2-blost
WDB_ENABLE=1 ${ga_opt}WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_RECON=1 WDB_VERIFY=1 WDB_B_FAIL=lost WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/m2-blost AMD_VULKAN_ICD=RADV $mh MANGOHUD_CONFIG=read_cfg,output_folder=$r/m2-blost,log_duration=600,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/m2-blost VKD3D_DEBUG=warn %command%
  (use WDB_BUDGET_PCT=75 here too if M0 needed it)

$(manual_chaos_step "$r" "$mh")
Stage 0 recon runs (RECON_RUNBOOK.md, run 1-3) can be done in the same session: run ./run_stage0.sh for its own run
directory, or use its launch lines with WDB_LOG_DIR / output_folder / PROTON_LOG_DIR set to $r/run1-baseline,
$r/run2-hide and $r/run3-cmds so --finish below collects them too.

Write anything you noticed (crash, black screen, stutter, FPS) into $r/notes.txt.

FINISH (collects the game logs and the kernel log, writes SUMMARY.md, re-tars; prints the file to send back):
  $self --finish $r
Then remove the launch options (the layer stays inactive without WDB_ENABLE=1); ./uninstall.sh removes it completely.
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

game_outcomes() {  # game_outcomes <rundir>: what the game runs logged (process filter ACTIVE logs only)
  local r=$1 f b st
  echo
  echo "Game runs (layer logs with 'process filter: ACTIVE'):"
  while IFS= read -r f; do
    head -c 4194304 "$f" 2>/dev/null | grep -q 'process filter: ACTIVE' || continue
    echo "  ${f#"$r"/}"
    # The last budget query the game made (VK_EXT_memory_budget), else its last memory-properties query.
    b=$(grep -hE ' (MIRROR_)?BUDGET src=budget ' "$f" | tail -1)
    [ -n "$b" ] || b=$(grep -hE ' (MIRROR_)?BUDGET src=props ' "$f" | tail -1)
    [ -n "$b" ] && echo "    budget seen ($(fv "$b" src)): pct=$(fv "$b" pct) h0_size=$(fv "$b" h0_size) h0_real_size=$(fv "$b" h0_real_size) h0_budget=$(fv "$b" h0_budget) h0_real_budget=$(fv "$b" h0_real_budget) h0_usage=$(fv "$b" h0_usage)"
    if grep -qE ' (MIRROR_TOPOLOGY|MIRROR_FALLBACK) ' "$f"; then outcome mirror "$f" | sed 's/^/  /'; fi
    st=$(grep -h 'MIRROR_STATS ' "$f" | tail -1)
    [ -n "$st" ] && echo "    final MIRROR_STATS: b_state=$(field "$st" b_state) b_exec=$(field "$st" b_exec) a_submits=$(field "$st" a_submits) b_submits=$(field "$st" b_submits) verify_mismatch=$(field "$st" verify_mismatch) device_lost_a=$(field "$st" device_lost_a) device_lost_b=$(field "$st" device_lost_b)"
    grep -hoE 'MIRROR_B_(DEGRADED|LOST) reason=[^ ]+ what=[^ ]+' "$f" | head -3 | sed 's/^/    /'
    grep -q 'LOG_TRUNCATED' "$f" && echo "    log truncated (WDB_LOG_MAX_MB)"
  done < <(find "$r" -name 'layer-*.log' 2>/dev/null | sort)
  return 0
}

do_finish() {
  local r=${1%/}
  [ -d "$r" ] || { echo "run_stage1: $r is not a directory" >&2; exit 2; }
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
  [ "$n" -gt 0 ] || echo "WARNING: no layer log has 'process filter: ACTIVE': did the layer load in the game (WDB_ENABLE / WDB_PROCESS / WDB_LOG_DIR)?"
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
  # REPORT.md (kit_gpus.sh kit_write_report), after summary.txt is complete.
  kit_write_report "$r" "$here"
  du -sh "$r" | sed 's/^/run dir size: /'
  local tb
  tb=$(make_tarball "$r") || { echo "run_stage1: tar failed" >&2; exit 1; }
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
      vkcheck_host) step_vkcheck_host ;;
      vkcheck_pv) step_vkcheck_pv ;;
      icd_bringup) step_icd_bringup ;;
      smoke_plain) step_smoke_plain ;;
      smoke_recon) step_smoke_recon ;;
      smoke_mirror) step_smoke_mirror ;;
      smoke_mirror_full) step_smoke_mirror_full ;;
      smoke_plain_win) step_smoke_plain_win ;;
      smoke_recon_win) step_smoke_recon_win ;;
      smoke_mirror_win) step_smoke_mirror_win ;;
      smoke_mirror_full_win) step_smoke_mirror_full_win ;;
      smoke_mirror_iso) step_smoke_mirror_iso ;;
      chaos_report) step_chaos_report ;;
      vkcube_mirror) step_vkcube_mirror ;;
      shadow_uffd) step_shadow_uffd ;;
      hud_fixtures) step_hud_fixtures ;;
      hud_pv) step_hud_pv ;;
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
export WDB_STAGE1_MODE=$mode WDB_STAGE1_GPUS=$gpus

host=$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
stamp=$(date +%Y%m%d-%H%M%S)
rundir=$logroot/stage1-$host-$stamp
mkdir -p "$rundir/.notes" "$rundir/m0-budget50" "$rundir/m0-budget75" "$rundir/m1-mirror" "$rundir/m2-blost" "$rundir/m1c-chaos" \
  "$rundir/run1-baseline" "$rundir/run2-hide" "$rundir/run3-cmds" || { echo "run_stage1: cannot create $rundir" >&2; exit 1; }
date +%s > "$rundir/.started_epoch"
export WDB_LOG_DIR=$rundir
# tee ignores Ctrl-C (it reaches the whole foreground group) so the interrupt trap's last lines are still shown and logged
exec > >(trap '' INT; exec tee -a "$rundir/stage1-console.log") 2>&1

# The Vulkan driver of this run, decided once (kit_gpus.sh: vkcheck without the layer, else vulkaninfo, else the kernel driver in sysfs)
# and written to facts.txt; every step process inherits KIT_DRIVER and the RADV-specific steps skip themselves on any other driver.
kit_decide_driver "$rundir" "$bin"
kit_with_isolation && echo with_isolation=1 >> "$rundir/facts.txt"  # ruling 62: --with-isolation, for --finish and the report
version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
summary=$rundir/summary.txt
display="none"
# The kit's bin/ is in the launch lines too (MANGOHUD_CONFIGFILE, gpu_log.sh) and must be visible inside pressure-vessel.
kitwarn=""
case $here in *" "*) kitwarn="WARNING: kit path $here contains spaces; MANGOHUD_CONFIGFILE in the launch options will break
" ;; esac
case $here/ in "$HOME"/*) ;; *) kitwarn="${kitwarn}WARNING: kit at $here is outside \$HOME; pressure-vessel may not see it (vkcheck_pv, MANGOHUD_CONFIGFILE); unpack under \$HOME
" ;; esac
have_display && display="${WAYLAND_DISPLAY:+wayland:$WAYLAND_DISPLAY }${DISPLAY:+x11:$DISPLAY}"
{
  echo "WDB Stage 1 summary"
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
  [ "$mode" = dual ] && echo "note: dual-GPU machine (two discrete cards); this kit still mirrors one card onto itself (WDB_TEST_SAME_DEVICE=1)"
  [ "$mode" = zero ] && echo "note: no discrete GPU detected: the Vulkan steps are SKIPPED"
  [ -n "$kitwarn" ] && printf '%s' "$kitwarn"
  printf '%-22s %-8s %-5s %-6s %s\n' step status exit secs note
} > "$summary"
echo "WDB Stage 1: run directory $rundir"
echo "GPU mode: $mode ($how; discrete GPUs detected: $gpus); display: $display"
display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
[ -n "$gpu_a" ] && echo "GPU A: $gpu_a (WDB_GPU_A is set in every launch line)"
case $rundir in *" "*) echo "WARNING: run dir contains spaces; Steam launch options will break" ;; esac
[ -n "$kitwarn" ] && printf '%s' "$kitwarn"

# name:timeout-seconds
steps="recon:300 install:60 vkcheck_host:180 vkcheck_pv:600 icd_bringup:180"
steps="$steps smoke_plain:1200 smoke_recon:1200 smoke_mirror:1200 smoke_mirror_full:1200"
steps="$steps smoke_plain_win:600 smoke_recon_win:600 smoke_mirror_win:600 smoke_mirror_full_win:600"
steps="$steps smoke_mirror_iso:2400 chaos_report:900"
steps="$steps vkcube_mirror:180 shadow_uffd:3000 hud_fixtures:180 hud_pv:600 kernel:120"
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
  printf '%-22s %-8s %-5s %-6s %s\n' "$name" INTERRUPTED 130 "$(($(date +%s) - start))" "$1 during this step" >> "$summary"
  echo "INTERRUPTED: run stopped by $1 during step $name ($n/$total); the remaining steps did not run" >> "$summary"
  rm -rf "$rundir/.notes"
  write_outcomes "$rundir" >> "$summary"
kit_xid_alert "$rundir" >> "$summary"
  echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ) (interrupted)" >> "$summary"
  local t
  t=$(make_tarball "$rundir") && echo "run_stage1: interrupted ($1); partial run archived: $t"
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
    reason=$(grep -m1 -iE 'fail|cannot|error' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -v '^[[:space:]]*$' "$rundir/step-$name.log" | tail -1 | cut -c1-160)
  fi
  [ "$status" = TIMEOUT ] && reason="hit the ${limit}s step limit"
  extra=""
  [ -f "$rundir/.notes/$name" ] && extra=$(tr '\n' ';' < "$rundir/.notes/$name")
  printf '%-22s %-8s %-5s %-6s %s\n' "$name" "$status" "$rc" "$secs" "$reason $extra" >> "$summary"
  printf '[%d/%d] %-22s %-8s (exit %s, %ss) %s\n' "$n" "$total" "$name" "$status" "$rc" "$secs" "$reason"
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

tb=$(make_tarball "$rundir") && echo && echo "Run directory archived: $tb (re-run with --finish after the game sessions)"
kit_exit_status run_stage1 "$summary" || exit 1
exit 0
