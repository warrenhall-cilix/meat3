#!/usr/bin/env bash
# WDB Stage 3 run kit (TWO RX 9070 XT cards, RADV): the measuring day. One command:  ./run_stage3.sh
# Creates $HOME/wdb-logs/stage3-<host>-<YYYYmmdd-HHMMSS>/, runs every step independently (each with a timeout; one failure never
# stops the rest), writes summary.txt (step table, the per-card facts, transfer speeds, mirror / AFR outcomes, per-card utilisation
# and power, and a closing decision table of the design gates) and tars the run directory to $HOME/wdb-logs/<dirname>.tar.gz.
# Method, expected results and what each failure means: TWOCARD_RUNBOOK.md. Design: DESIGN.md, AFR.md, stage2b/ARCH.md.
#   ./run_stage3.sh --finish <rundir>   after the game sessions: frame rates, game layer logs, kernel log, SUMMARY.md, re-tar
#   ./run_stage3.sh [--single-gpu | --rehearse]
#     --single-gpu  treat the machine as one-card even when two are present (every two-card step is SKIPPED)
#     --chaos-pair  REHEARSAL ON A MISMATCHED PAIR (never automatic): A = the discrete card, B = the integrated GPU (or the cards named
#                   by WDB_GPU_A / WDB_GPU_B), WDB_TEST_CHAOS=1 on every launch line. Needs a layer that knows chaos exec (docs/CHAOS_EXEC.md);
#                   else the whole mode is SKIPPED with one reason. Small windows first, one full-size handover; the gates that need two
#                   identical cards are SKIPPED with reasons; the verdict is never PASS. TWOCARD_RUNBOOK.md, "Rehearsal on a mismatched pair".
#     --rehearse    ONE card only: run the two-card steps with A and B on the same card (WDB_TEST_SAME_DEVICE=1), to exercise the
#                   kit's own commands and parsing before the second card is installed. The verdicts then prove nothing about
#                   two cards and the decision table says so.
# GPU choice: A is the discrete card that drives the display, B the other discrete card (iGPUs never count); override with
# WDB_GPU_A=<bdf> and / or WDB_GPU_B=<bdf> in the environment (or --gpu-a / --gpu-b). The reasoning is in summary.txt and
# <rundir>/ab-decision.txt. On ONE card every two-card step is SKIPPED with its reason.
# Never needs root (sudo -n is tried for dmesg only). Env: WDB_STAGE3_LOGROOT (default $HOME/wdb-logs); WDB_STAGE3_BIG_ARGS (extra
# wdb_smoke arguments for the full-size handover scenario); WDB_SYSFS_ROOT (testing only: replaces /sys for the GPU facts).
set -u

# MangoHud is switched off for the kit's own programs. MangoHud 0.8.4 crashes in its own "mangohud-amdgpu" thread while a
# short-lived program exits (glibc "free(): invalid size" / SIGSEGV from libMangoHud.so; 4 of 5 vkcheck runs without any
# WDB layer on the first RX 9070 XT machine, 2026-11-17, none with MangoHud off), which turned passing steps into exit 134.
# The game launch lines printed below still enable MangoHud: a game does not exit every few milliseconds.
export DISABLE_MANGOHUD=1

self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
here=$(dirname "$self")
bin=$here/bin
logroot=${WDB_STAGE3_LOGROOT:-$HOME/wdb-logs}
sys=${WDB_SYSFS_ROOT:-/sys}
APPID=1361210   # Warhammer 40,000: Darktide
# The Stage 2b steps and their summary blocks (shared with run_stage2.sh); sourced, so it must sit next to this script. On two cards a
# dmabuf request that the self-test demotes to hostptr is a finding to report, not a failure.
# shellcheck disable=SC2034  # read by kit_afr_steps.sh
kit_tp_dmabuf_strict=0
# shellcheck source=kit_afr_steps.sh
. "$here/kit_afr_steps.sh" || { echo "run_stage3: $here/kit_afr_steps.sh is missing or broken: the kit is incomplete" >&2; exit 2; }

usage() {
  cat <<'EOT'
usage: run_stage3.sh [--single-gpu | --rehearse | --chaos-pair] [--gpu-a BDF] [--gpu-b BDF] [--finish RUNDIR | --resume RUNDIR |
                     --rerun STEP[,STEP] RUNDIR] [--help]
  (no arguments)      run all Stage 3 steps: inventory of both cards, the choice of A and B, the Stage 0 two-card probes
                      (bda_probe, hostshare, p2p_bench, uffd_probe), mirror on two cards (wdb_smoke incl. bda, vkcube, the shadow
                      matrix), AFR on two cards (exec=both with verification, exec=owner with patterns ab, b, a, vkcube, the
                      full-size handover scenario when this wdb_smoke has one), present_probe on card A (ruling 22; one card is
                      enough), the kernel log; then print the Darktide steps
  --single-gpu        treat the machine as one-card: every two-card step is SKIPPED with its reason
  --chaos-pair        rehearsal on a MISMATCHED pair (discrete card + the integrated GPU, or WDB_GPU_A / WDB_GPU_B): chaos exec, small windows,
                      tolerant verification; skipped as a whole when this layer does not know chaos exec; never a PASS
  --rehearse          one card only: A and B are the same card (WDB_TEST_SAME_DEVICE=1); exercises the kit, proves nothing about two cards
  --gpu-a BDF         GPU A (default: the discrete card with a connected display; WDB_GPU_A in the environment does the same)
  --gpu-b BDF         GPU B (default: the other discrete card; WDB_GPU_B)
  --finish RUNDIR     after the game sessions: frame rates and AFR outcome of each game run, kernel log, SUMMARY.md, re-tar;
                      prints the file to send back
  --resume RUNDIR     after a hang or reboot: the step that was running is marked CRASHED (FAIL), the kernel log of the
                      crashed boot is collected, and only the steps without a row in summary.txt run (into the same RUNDIR);
                      a row "skipped by WDB_STAGE3_SKIP" does not count as a row (the step runs unless it is skipped again)
  --rerun STEP[,STEP] RUNDIR
                      run only these steps again, into the same RUNDIR: their old rows are dropped (a FAIL or TIMEOUT
                      row too), their old step logs are kept as step-<name>.log.prev, every other step is left as it is
  WDB_STAGE3_SKIP=a,b steps to leave out (each gets a SKIPPED row "skipped by WDB_STAGE3_SKIP"), e.g. WDB_STAGE3_SKIP=probe_p2p
EOT
}

# ---- shared with run_stage0.sh / run_stage1.sh / run_stage2.sh (GPU detection; scripts/test-kit-gpus.sh tests it) -------------
# GPU detection (display_devices, count_gpus, gpu_a_bdf, ...) and the driver fact: kit_gpus.sh, shared by all four kits and tested by
# scripts/test-kit-gpus.sh; sourced, so it must sit next to this script.
# shellcheck source=kit_gpus.sh
. "$here/kit_gpus.sh" || { echo "run_stage3: $here/kit_gpus.sh is missing or broken: the kit is incomplete" >&2; exit 2; }
# ---- end of the shared block ----------------------------------------------------------------------------------------------

# field <record line> <key>: the value of key=<value> in a log record ("" when absent); fv: the same, "-" when absent.
field() { printf '%s\n' "$1" | grep -oE "(^| )$2=(\"[^\"]*\"|[^ ]*)" | head -1 | cut -d= -f2-; }
fv() { local v; v=$(field "$1" "$2"); printf '%s' "${v:--}"; }

skip() { echo "SKIP: $*"; exit 77; }
note() { echo "$*" >> "$rundir/.notes/$step_name"; }
# fact <key> <value>: one fact of this run (the decision table reads them back; facts.txt stays in the run directory).
fact() { printf '%s=%s\n' "$1" "$2" >> "$rundir/facts.txt"; }
getfact() { sed -n "s/^$1=//p" "$rundir/facts.txt" 2>/dev/null | tail -1; }
rd() { cat "$1" 2>/dev/null | head -1; }
have_display() { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }

gpu_required() { [ "${WDB_STAGE3_GPUS:-1}" -gt 0 ] || skip "no discrete GPU detected"; }
# The two-card steps. In rehearsal A and B are the same card.
kit_require() { two_required; }   # what kit_afr_steps.sh asks before a step
two_required() {
  gpu_required
  case $mode in
    dual | rehearse | chaos) ;;
    *) skip "needs two matching discrete GPUs (detected: ${WDB_STAGE3_GPUS:-?}; mode $mode)" ;;
  esac
}
# ---- Chaos pair (--chaos-pair): a rehearsal on two different GPUs, the discrete card and the integrated one ----------------------
# Pure helpers, tested by scripts/test-kit-twocard.sh.
# chaos_known_degrade <reason>: true when a B degrade is one of the pair's known limits (B is slow and small: its memory budget, a
# memory type / queue family / format it cannot map or do). Those are a WARN in the chaos mode. Anything else (chaos_b_error,
# chaos_create, chaos_action, chaos_app_external, chaos_b_lag_timeout, device lost) is a layer problem and stays a FAIL.
chaos_known_degrade() {
  case $1 in
    chaos_b_budget | chaos_linear_layout | chaos_memtype_unmapped | chaos_reqs_unmapped | chaos_queue_unmapped | chaos_shared_queue_wait) return 0 ;;
    *format*) return 0 ;;
  esac
  return 1
}
# chaos_driver_of <bdf>: the kernel driver bound to the card (sysfs), "-" when unreadable.
chaos_driver_of() {
  local l
  l=$(readlink "$sys/bus/pci/devices/$1/driver" 2>/dev/null) || { echo -; return 0; }
  echo "${l##*/}"
}
# chaos_pair_driver <a bdf> <b bdf>: same | cross. Same kernel driver (amdgpu + amdgpu) = same; else the vendor ids decide when a
# driver is not readable; different vendors = cross (the owner's pair: nvidia + amdgpu; the tester's: amdgpu + amdgpu).
chaos_pair_driver() {
  local da db va vb
  da=$(chaos_driver_of "$1"); db=$(chaos_driver_of "$2")
  if [ "$da" != - ] && [ "$db" != - ]; then
    if [ "$da" = "$db" ]; then echo same; else echo cross; fi
    return 0
  fi
  va=$(rd "$sys/bus/pci/devices/$1/vendor"); vb=$(rd "$sys/bus/pci/devices/$2/vendor")
  if [ -n "$va" ] && [ "$va" = "$vb" ]; then echo same; else echo cross; fi
}
# chaos_degrade_judge <logs...>: the MIRROR_B_DEGRADED / MIRROR_B_LOST lines. Outside the chaos mode: FAIL as always. In it: a known
# limit of the pair is a WARN (recorded as a note and as a fact, chaos_degraded=1), any other reason a FAIL. 0 = no failure.
chaos_degraded=0
chaos_degrade_judge() {
  local line reason rc=0 all
  all=$(grep -hoE 'MIRROR_B_(DEGRADED|LOST) reason=[^ ]+( what=[^ ]+)?' "$@" 2>/dev/null | sort -u)
  [ -n "$all" ] || return 0
  while IFS= read -r line; do
    reason=$(field "$line" reason)
    if [ "$mode" = chaos ] && case $line in *MIRROR_B_DEGRADED*) true ;; *) false ;; esac && chaos_known_degrade "$reason"; then
      echo "WARN: B degraded, a known limit of this pair: $line"
      note "WARN B degraded reason=$reason"
      fact "chaos_degrade_$step_name" "$reason"
      chaos_degraded=1
    else
      echo "FAIL: $line"; note "$line"; rc=1
    fi
  done <<EOT
$all
EOT
  return "$rc"
}
# The ladder of a mismatched pair is run_chaos.sh's (docs/TWOCARD_RUNBOOK.md section 7): --chaos-pair runs it as its step chaos_ladder
# and does not repeat it. chaos_ladder_of <step>: the run_chaos.sh step that owns a two-card step on a chaos pair ("" = none).
chaos_ladder_of() {
  case $1 in
    vkcheck_mirror) echo c1_bringup ;;
    smoke_mirror) echo c2_mirror ;;
    smoke_mirror_win | vkcube_mirror) echo c4_present ;;
    smoke_afr_both | smoke_afr_both_aaab) echo c5_afr_both ;;
    smoke_afr_owner_ab | smoke_afr_owner_aaab | smoke_afr_big_owner) echo c6_afr_owner ;;
  esac
}
# chaos_ladder_verdict <c-step>: yes | no | n/a from the ladder's summary (fact chaos_ladder_<c-step>), "-" when it did not run.
chaos_ladder_verdict() { local v; v=$(getfact "chaos_ladder_$1"); echo "${v:--}"; }
# chaos_ladder_gate <c-step>...: the gate result of ladder steps: FAIL when one said no, NOT RUN when none ran, UNAVAILABLE when every one
# said n/a, WARN when some did not run, else PASS.
chaos_ladder_gate() {
  local c v yes=0 na=0 nr=0
  for c; do
    v=$(chaos_ladder_verdict "$c")
    case $v in yes) yes=$((yes + 1)) ;; n/a) na=$((na + 1)) ;; no) echo FAIL; return 0 ;; *) nr=$((nr + 1)) ;; esac
  done
  if [ "$yes" -eq 0 ] && [ "$na" -eq 0 ]; then echo "NOT RUN"
  elif [ "$yes" -eq 0 ] && [ "$nr" -eq 0 ]; then echo UNAVAILABLE
  elif [ "$nr" -gt 0 ]; then echo WARN
  else echo PASS; fi
}
# chaos_nobda <wdb_smoke>: --no-bda on a chaos pair when the tool has it. wdb_smoke enables bufferDeviceAddress, and on a pair that
# cannot replay A's addresses the layer then keeps B record-only and AFR off (CHAOS_EXEC.md H11, S7): the chaos kit runs the same way.
chaos_nobda() { [ "$mode" = chaos ] && "$1" --help 2>&1 | grep -q -- '--no-bda' && echo --no-bda; return 0; }
# chaos_skip_reason <step>: why a step of the two-card stage is not run on a mismatched pair ("" = it runs).
chaos_skip_reason() {
  local c
  c=$(chaos_ladder_of "$1")
  if [ -n "$c" ]; then echo "owned by run_chaos.sh (step chaos_ladder: $c $(chaos_ladder_verdict "$c"))"; return 0; fi
  case $1 in
    smoke_afr_big_both) echo "exec=both with verification at full size: the B budget of a chaos pair is small and the tolerant comparison is judged at window size" ;;
    smoke_afr_owner_b | smoke_afr_owner_a) echo "pattern $(echo "$1" | sed 's/.*owner_//') alone: the first check (afr_alive) and the ab / aaab steps already show where each frame is rendered" ;;
    smoke_afr_extra | smoke_afr_deferred_d2 | smoke_afr_deferred_d0 | smoke_afr_xfer | smoke_afr_pq_app | smoke_afr_pq_own)
      echo "timing and depth tuning (speed-up claims) need two identical cards: an integrated B says nothing about them" ;;
    probe_p2p) echo "link-speed and peer-DMA gates for B need two cards in x8 slots: an integrated GPU is not behind a slot" ;;
    probe_hostshare | probe_uffd) echo "Stage 0 probe of two identical cards; not part of the chaos ladder" ;;
    probe_bda) echo "address replay needs the same driver on both cards and is judged on identical cards (rung 7 is exercised by smoke_mirror's bda scenario only on a same-driver pair)" ;;
    shadow) echo "the shadow matrix with B executing is judged on identical cards (budget of B and slow B would only produce degrades)" ;;
    present_probe | layer_knobs | window_check) echo "not needed for the chaos pair (chaos_knobs reads the knob list; the surface size is checked by the full-size step)" ;;
  esac
}
# chaos_no_replay: true on a chaos pair of two drivers (A's addresses are never replayed on B: rung 7 does not exist there).
chaos_no_replay() { [ "$mode" = chaos ] && [ "$(getfact chaos_pair_driver)" != same ]; }
# chaos_choose: A as choose_ab decides (WDB_GPU_A, else the discrete card that drives the display); B = WDB_GPU_B, else the lowest
# integrated GPU. sel_a / sel_b / sel_why_* / sel_warn as choose_ab.
chaos_choose() {
  local saveb=${WDB_GPU_B:-} had=${WDB_GPU_B+x} ig
  unset WDB_GPU_B
  choose_ab
  [ -z "$had" ] || export WDB_GPU_B=$saveb
  sel_b="" sel_why_b=""
  sel_warn=$(printf '%s' "$sel_warn" | grep -v 'discrete GPUs found: only A and B are used' || true)
  [ -z "$sel_warn" ] || sel_warn="$sel_warn
"
  if [ -n "${WDB_GPU_B:-}" ]; then
    sel_b=$(norm_bdf "$WDB_GPU_B"); sel_why_b="WDB_GPU_B (set by the user)"
  else
    ig=$(display_devices | awk '$2 == "integrated" {print $1}' | sort | head -1)
    if [ -n "$ig" ]; then sel_b=$ig; sel_why_b="the integrated GPU"; fi
  fi
  [ -n "$sel_b" ] || sel_warn="${sel_warn}no integrated GPU found and WDB_GPU_B is not set: there is no B for the chaos pair
"
  [ -z "$sel_a" ] || [ "$sel_a" != "$sel_b" ] || sel_warn="${sel_warn}A and B are the same device ($sel_a)
"
  return 0
}

# Steps that mean something only with two address spaces (a rehearsal shares one: B's replay of A's addresses would write into A).
real_two_required() {
  two_required
  [ "$mode" = dual ] || skip "rehearsal: A and B share one GPU address space, the result would be meaningless"
}

# ---- Facts about the cards, from sysfs only (no root) ---------------------------------------------------------------------
# norm_bdf <bdf>: lower case, with the PCI domain.
norm_bdf() {
  local b
  b=$(printf '%s' "$1" | tr 'A-F' 'a-f')
  case $b in ????:??:??.?) ;; ??:??.?) b=0000:$b ;; esac
  printf '%s' "$b"
}

# link_of <sysfs device dir>: "<cur GT/s> <cur width> <max GT/s> <max width>" ("?" when unreadable).
link_of() {
  local cs cw ms mw
  cs=$(rd "$1/current_link_speed")
  cw=$(rd "$1/current_link_width")
  ms=$(rd "$1/max_link_speed")
  mw=$(rd "$1/max_link_width")
  cs=${cs%% *}
  ms=${ms%% *}
  printf '%s %s %s %s\n' "${cs:-?}" "${cw:-?}" "${ms:-?}" "${mw:-?}"
}

# pci_chain_scan <bdf>: the bridges above a device, nearest first, in chain_text; chain_n counts the bridges that are not AMD
# (vendor 0x1002) switch ports (every RDNA board carries its own switch pair); chain_lanes is
#   cpu      at most one such bridge: the card hangs off a root port of the CPU
#   chipset  two or more: the path goes through the chipset (a root port, the chipset's upstream port, one of its downstream ports)
#   root     no bridge at all (the device is on the root complex)
# chain_slot is the first of those bridges: the port the card's own switch plugs into, whose link is the SLOT's link. The card's
# endpoint link sits behind its own switch and can read x16 in any slot, so no gate reads it.
chain_text="" chain_n=0 chain_lanes=unknown chain_slot=""
pci_chain_scan() {
  local real p b v c dev n=0 cs cw ms mw
  chain_text="" chain_n=0 chain_lanes=unknown chain_slot=""
  real=$(readlink -f "$sys/bus/pci/devices/$1" 2>/dev/null) || return 0
  [ -n "$real" ] || return 0
  p=${real%/*}
  while :; do
    b=${p##*/}
    case $b in ????:??:??.?) ;; *) break ;; esac
    v=$(rd "$p/vendor")
    c=$(rd "$p/class")
    dev=$(rd "$p/device")
    read -r cs cw ms mw <<EOT
$(link_of "$p")
EOT
    chain_text="${chain_text}    bridge $b ${v#0x}:${dev#0x} class $c link ${cs} GT/s x${cw} (max ${ms} GT/s x${mw})
"
    [ "$v" = 0x1002 ] || { n=$((n + 1)); [ -n "$chain_slot" ] || chain_slot=$b; }
    p=${p%/*}
  done
  chain_n=$n
  if [ -z "$chain_text" ]; then chain_lanes=root
  elif [ "$n" -le 1 ]; then chain_lanes=cpu
  else chain_lanes=chipset
  fi
}

# BAR 0 of an amdgpu device is the VRAM aperture: its size is the ReBAR size (256 MiB without Resizable BAR, the whole VRAM with it).
bar0_mib() {
  local line s e
  line=$(head -1 "$sys/bus/pci/devices/$1/resource" 2>/dev/null) || return 0
  read -r s e _ <<EOT
$line
EOT
  case $s:$e in 0x*:0x*) ;; *) return 0 ;; esac
  [ $((e)) -gt 0 ] || return 0
  echo $((((e) - (s) + 1) / 1048576))
}

# connected_by_card: "<bdf> <n>" for every PCI display device with n >= 1 connected connectors (which card drives the displays):
# <bdf>/drm/cardN/cardN-*/status reading "connected", as kit_connected_by_card, the layer and meat3 count them.
connected_by_card() {
  local d st
  for d in "$sys"/bus/pci/devices/*; do
    for st in "$d"/drm/card[0-9]*/card[0-9]*-*/status; do
      [ -r "$st" ] || continue
      [ "$(rd "$st")" = connected ] && printf '%s\n' "${d##*/}"
    done
  done | sort | uniq -c | awk '{print $2, $1}'
}

# choose_ab: A is the discrete card that drives the display, B the other discrete card. Sets sel_a, sel_b, sel_why_a, sel_why_b and
# sel_warn (newline separated). Order for A: WDB_GPU_A; else among the discrete cards the one with the most connected connectors,
# then boot_vga, then the lowest address (ruling 53: no VRAM in the order; the same as the layer, meat3 and kit_gpus.sh gpu_a_bdf). B: WDB_GPU_B; else the other discrete card with the lowest address.
# Integrated GPUs never count.
sel_a="" sel_b="" sel_why_a="" sel_why_b="" sel_warn=""
choose_ab() {
  local list conn rows="" bdf kind vram boot why cn v n disc pick pcn pboot nconn igconn
  sel_a="" sel_b="" sel_why_a="" sel_why_b="" sel_warn=""
  list=$(display_devices)
  conn=$(connected_by_card)
  while read -r bdf kind vram boot why _; do
    [ "$kind" = discrete ] || continue
    cn=$(printf '%s\n' "$conn" | awk -v b="$bdf" '$1 == b {print $2}')
    v=$vram
    [ "$v" = - ] && v=0
    rows="${rows}$bdf ${cn:-0} ${boot:-0} $v
"
  done <<EOT
$list
EOT
  disc=$(printf '%s' "$rows" | awk 'NF {print $1}' | sort)
  n=$(printf '%s\n' "$disc" | grep -c .)
  if [ -n "${WDB_GPU_A:-}" ]; then
    sel_a=$(norm_bdf "$WDB_GPU_A")
    sel_why_a="WDB_GPU_A (set by the user)"
  elif [ "$n" -gt 0 ]; then
    pick=$(printf '%s' "$rows" | sort -k2,2nr -k3,3nr -k1,1 | head -1)
    read -r sel_a pcn pboot _ <<EOT
$pick
EOT
    if [ "$pcn" -gt 0 ]; then sel_why_a="drives the display ($pcn connected connector(s))"
    elif [ "$pboot" = 1 ]; then sel_why_a="boot_vga (no discrete card has a connected connector)"
    else
      sel_why_a="no discrete card has a connected connector and none is boot_vga: the lowest address"
      [ "$n" -le 1 ] || sel_warn="${sel_warn}several discrete cards, no display connected and no boot_vga among them: A is the lowest address; name it with WDB_GPU_A if the other is meant
"
    fi
    nconn=$(printf '%s' "$rows" | awk '$2 > 0' | wc -l | tr -d ' ')
    [ "$nconn" -le 1 ] || sel_warn="${sel_warn}both discrete cards have connected displays; A is the one with the most connectors, then boot_vga: name it with WDB_GPU_A if the other is meant
"
  fi
  if [ -n "${WDB_GPU_B:-}" ]; then
    sel_b=$(norm_bdf "$WDB_GPU_B")
    sel_why_b="WDB_GPU_B (set by the user)"
  elif [ -n "$sel_a" ]; then
    sel_b=$(printf '%s\n' "$disc" | awk -v a="$sel_a" 'NF && $1 != a {print $1; exit}')
    if [ -n "$sel_b" ]; then
      if [ "$n" -gt 2 ]; then sel_why_b="the lowest address of the $((n - 1)) other discrete cards"
      else sel_why_b="the other discrete card"
      fi
    fi
  fi
  [ "$n" -le 2 ] || sel_warn="${sel_warn}$n discrete GPUs found: only A and B are used
"
  if [ -n "$sel_a" ] && ! printf '%s\n' "$disc" | grep -qx "$sel_a"; then
    sel_warn="${sel_warn}A ($sel_a) is not a discrete GPU found in sysfs
"
  fi
  if [ -n "$sel_b" ] && ! printf '%s\n' "$disc" | grep -qx "$sel_b"; then
    sel_warn="${sel_warn}B ($sel_b) is not a discrete GPU found in sysfs
"
  fi
  [ -z "$sel_a" ] || [ "$sel_a" != "$sel_b" ] || sel_warn="${sel_warn}A and B are the same device ($sel_a)
"
  # displays that sit on an iGPU
  igconn=""
  while read -r bdf cn; do
    [ -n "$bdf" ] || continue
    printf '%s\n' "$list" | awk -v b="$bdf" '$1 == b && $2 == "integrated" {f = 1} END {exit !f}' && igconn="$igconn $bdf"
  done <<EOT
$conn
EOT
  [ -z "$igconn" ] || sel_warn="${sel_warn}a display is connected to the iGPU ($igconn ): A is still a discrete card, so the compositor copies A's frames to the iGPU's display
"
  # The compositor's GPU: KWin renders on the boot_vga device unless KWIN_DRM_DEVICES names another first. When that is not A, every
  # windowed frame from A (wdb_smoke, vkcube, the game) is copied through that GPU and back: timings and B's "idle" are wrong.
  sel_boot_vga=$(printf '%s\n' "$list" | awk '$4 == 1 {print $1; exit}')
  sel_kwin_ok=unknown
  local kd=${KWIN_DRM_DEVICES:-}
  if [ -n "$sel_a" ]; then
    case ${kd%%:/*} in
      *"$sel_a"*) sel_kwin_ok=yes ;;
      *)
        if [ -n "${KWIN_DRM_DEVICES:-}" ]; then sel_kwin_ok=no
        elif [ -n "$sel_boot_vga" ] && [ "$sel_boot_vga" = "$sel_a" ]; then sel_kwin_ok=yes
        elif [ -n "$sel_boot_vga" ]; then sel_kwin_ok=no
        fi ;;
    esac
  fi
  if [ "$sel_kwin_ok" = no ]; then
    sel_warn="${sel_warn}THE COMPOSITOR IS PROBABLY NOT ON CARD A: boot_vga is ${sel_boot_vga:--}${KWIN_DRM_DEVICES:+, KWIN_DRM_DEVICES=$KWIN_DRM_DEVICES}, A is $sel_a. KWin renders on that GPU, so every windowed frame from A is copied through it and back: the timing gates are WARN. Fix: BIOS primary video adapter = the slot of the card with the monitor, or put KWIN_DRM_DEVICES=/dev/dri/by-path/pci-$sel_a-card first in ~/.config/plasma-workspace/env/kwin.sh (export KWIN_DRM_DEVICES=...), log out and in, run the kit again
"
  fi
  return 0
}

# ---- Environment of the layer steps ---------------------------------------------------------------------------------------
# two_env <mirror|afr>: the layer in <mode> on the two cards. Anything the user exported for the Stage 2b knobs (WDB_AFR_PACE,
# WDB_AFR_DEPTH, ...) is left alone; every testing knob this kit controls is cleared first.
two_env() {
  unset WDB_TEST_SAME_DEVICE WDB_TEST_B_EXEC WDB_VERIFY WDB_HUD WDB_TEST_AFR_MARK WDB_B_FAIL WDB_TEST_B_STALL WDB_TEST_B_CORRUPT \
    WDB_TEST_ISOLATE WDB_TEST_CHAOS WDB_TEST_MEM WDB_DIRTY WDB_BUDGET_PCT WDB_RECON WDB_GPU_B WDB_MIRROR_STRICT \
    WDB_AFR_EXEC WDB_AFR_PATTERN WDB_AFR_VERIFY
  kit_unset_wave2_knobs
  export WDB_ENABLE=1 WDB_MODE=$1 VK_LOADER_DEBUG=layer AMD_VULKAN_ICD=RADV
  [ -z "$gpu_a" ] || export WDB_GPU_A=$gpu_a
  if [ "$mode" = rehearse ]; then
    export WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
  elif [ -n "$gpu_b" ]; then
    export WDB_GPU_B=$gpu_b
    # the chaos pair: B is another kind of GPU (docs/CHAOS_EXEC.md); every launch line carries WDB_TEST_CHAOS=1. The tolerance of the
    # verification stays at its default (auto = 2 under a chaos pair); WDB_TEST_CHAOS_B_MAX_MB is left to the user's environment.
    [ "$mode" != chaos ] || export WDB_TEST_CHAOS=1
  fi
}
# afr_env <exec> <pattern> <verify 0|1>
afr_env() {
  two_env afr
  export WDB_AFR_EXEC=$1 WDB_AFR_PATTERN=$2 WDB_AFR_VERIFY=$3
}

# What MIRROR_TOPOLOGY must say: two cards = TwoCard, b_exec=full, bda_replay_b=yes; a rehearsal = SameShared, b_exec=full.
want_topology() { if [ "$mode" = rehearse ]; then echo "SameShared"; else echo "TwoCard"; fi; }

# ---- Judging a run from the layer log (AFR.md sections 4, 6.3 and 7; MIRROR_LOG_FORMAT.md) -------------------------------------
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

# judge_topology <logs...>: every MIRROR_TOPOLOGY line must say the expected topology with b_exec=full (and bda_replay_b=yes on
# two cards). Records the host rung. 0 = pass.
judge_topology() {
  local want rc=0 tl line n bad=0
  want=$(want_topology)
  tl=$(grep -h ' MIRROR_TOPOLOGY ' "$@" 2>/dev/null)
  if [ -z "$tl" ]; then
    echo "FAIL: no MIRROR_TOPOLOGY line ($(grep -h ' MIRROR_FALLBACK ' "$@" 2>/dev/null | head -1 | grep -oE 'reason=[^ ]+'))"
    note "no MIRROR_TOPOLOGY"
    return 1
  fi
  n=$(printf '%s\n' "$tl" | wc -l | tr -d ' ')
  while IFS= read -r line; do
    [ "$(fv "$line" topology)" = "$want" ] || { echo "FAIL: topology=$(fv "$line" topology) (want $want)"; bad=1; }
    if [ "$(fv "$line" b_exec)" != full ]; then
      if [ "$mode" = chaos ] && [ "$(fv "$line" b_exec)" = record_only ] && [ "$(fv "$line" b_exec_reason)" = chaos_bda_unreplayed ]; then
        echo "NOTE: b_exec=record_only b_exec_reason=chaos_bda_unreplayed: this pair cannot replay A's addresses on B (rung 7 unavailable on this pair)"
        fact "chaos_bda_unreplayed_$step_name" yes
      else
        echo "FAIL: b_exec=$(fv "$line" b_exec) (want full); b_exec_reason=$(fv "$line" b_exec_reason)"; bad=1
      fi
    fi
    if [ "$mode" = chaos ] && [ "$(fv "$line" hetero)" != 1 ]; then
      echo "FAIL: hetero=$(fv "$line" hetero) (want 1): the layer did not treat this pair as a chaos pair (is WDB_TEST_CHAOS=1 set, and does this layer know chaos exec?)"; bad=1
    fi
    # bda_replay_b on two cards: a FAIL only where the step exercises buffer device address (bda_strict=1: vkcheck_mirror,
    # smoke_mirror, smoke_mirror_win) AND the layer's probe actually ran. A Vulkan 1.0 app (vkcube) never enables capture/replay, so
    # the probe says replay=skipped and bda_replay_b=unknown: that is not a two-card result. AFR steps never replay addresses: a
    # replay problem there is a NOTE and a fact, so it cannot hide whether AFR works (gate 4 reports replay on its own).
    if [ "$mode" = dual ] && [ "$(fv "$line" bda_replay_b)" != yes ]; then
      case $(fv "$line" replay) in
        skipped*) echo "INFO: bda replay not probed in this process (replay=$(fv "$line" replay) app_bda=$(fv "$line" app_bda): app API < 1.2 or no BDA); bda_replay_b=$(fv "$line" bda_replay_b) is not a two-card result" ;;
        *)
          if [ "${bda_strict:-0}" = 1 ]; then
            echo "FAIL: bda_replay_b=$(fv "$line" bda_replay_b) (want yes); replay=$(fv "$line" replay) vm_isolated=$(fv "$line" vm_isolated)"; bad=1
          else
            echo "NOTE: bda_replay_b=$(fv "$line" bda_replay_b) replay=$(fv "$line" replay) (not judged in this step; see the gate 'address replay across cards')"
          fi ;;
      esac
    fi
  done <<EOT
$tl
EOT
  line=$(printf '%s\n' "$tl" | head -1)
  note "topology=$(fv "$line" topology) b_exec=$(fv "$line" b_exec) bda_replay_b=$(fv "$line" bda_replay_b) host_rung=$(fv "$line" host_rung) ($n line(s))"
  fact "topology_$step_name" "topology=$(fv "$line" topology) b_exec=$(fv "$line" b_exec) bda_replay_b=$(fv "$line" bda_replay_b) replay=$(fv "$line" replay) host_rung=$(fv "$line" host_rung)"
  [ "$bad" -eq 0 ] || rc=1
  return "$rc"
}

# judge_mirror <dir>: the layer logs of one mirror step. 0 = pass.
judge_mirror() {
  local d=$1 rc=0 logs f line n vm ba bb bs=0 lost=0 healthy=0
  # shellcheck disable=SC2207  # file names without spaces
  logs=($(find "$d" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort))
  if [ ${#logs[@]} -eq 0 ]; then echo "FAIL: no layer log in $d (did the layer load? see the step log)"; note "NO layer log"; return 1; fi
  judge_topology "${logs[@]}" || rc=1
  chaos_degrade_judge "${logs[@]}" || rc=1
  line=$(grep -h ' MIRROR_FALLBACK ' "${logs[@]}" 2>/dev/null | head -1)
  if [ -n "$line" ]; then echo "FAIL: ${line#* MIRROR_FALLBACK }" | cut -c1-260; rc=1; fi
  vm=$(grep -h 'VERIFY_MISMATCH ' "${logs[@]}" 2>/dev/null | wc -l | tr -d ' ')
  if [ "$vm" -gt 0 ]; then echo "FAIL: VERIFY_MISMATCH x$vm"; grep -h 'VERIFY_MISMATCH ' "${logs[@]}" | head -3 | cut -c1-260; note "VERIFY_MISMATCH=$vm"; rc=1; fi
  for f in "${logs[@]}"; do
    line=$(grep -h 'MIRROR_STATS ' "$f" 2>/dev/null | tail -1)
    [ -n "$line" ] || continue
    n=$(field "$line" b_submits)
    case $n in '' | *[!0-9]*) ;; *) bs=$((bs + n)) ;; esac
    ba=$(field "$line" device_lost_a)
    bb=$(field "$line" device_lost_b)
    case $ba$bb in '' | *[!0-9]*) ;; *) lost=$((lost + ba + bb)) ;; esac
    [ "$(field "$line" b_state)" != healthy ] || healthy=$((healthy + 1))
  done
  note "b_submits=$bs device_lost=$lost b_healthy_processes=$healthy"
  if [ "$lost" -gt 0 ]; then echo "FAIL: device_lost A+B = $lost"; rc=1; fi
  return "$rc"
}

# judge_afr <dir> <pattern> <exec> <verify>: the verdict of one AFR step from the layer logs in <dir>; 0 = pass.
# Expectations: AFR on in every process (an AFR_INIT state=off, or any AFR_OFF, is a FAIL), TwoCard with b_exec=full, no handover
# failure, no MIRROR_B_DEGRADED / MIRROR_B_LOST; a pattern with b hands frames over (handovers > 0, frames_b > 0); the pattern "a"
# hands none over; with verify, verify_ok > 0 and verify_mismatch = 0 (AFR_VERIFY lines).
judge_afr() {
  local d=$1 pat=$2 ex=$3 ver=$4 rc=0 logs i line on off
  # shellcheck disable=SC2207  # file names without spaces
  logs=($(find "$d" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort))
  if [ ${#logs[@]} -eq 0 ]; then echo "FAIL: no layer log in $d (did the layer load? see the step log)"; note "NO layer log"; return 1; fi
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
    # B degraded for a known limit of the pair: AFR switching itself off after it is the consequence, not a second failure
    if [ "$mode" = chaos ] && grep -qh 'MIRROR_B_DEGRADED reason=' "${logs[@]}" 2>/dev/null && [ "$chaos_degraded" = 1 ]; then
      echo "WARN: ${line#* AFR_OFF } (after the B degrade above)"; note "WARN AFR_OFF reason=$(fv "$line" reason) after B degraded"
    else
      echo "FAIL: ${line#* AFR_OFF }"; note "AFR_OFF reason=$(fv "$line" reason) frame=$(fv "$line" frame)"; rc=1
    fi
  fi
  chaos_degraded=0
  chaos_degrade_judge "${logs[@]}" || rc=1
  judge_topology "${logs[@]}" || rc=1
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
  for line in "${logs[@]}"; do afr_stats_line "$line"; done > "$d/afr-stats-last.txt"
  if [ "$frames" -eq 0 ]; then echo "FAIL: AFR_STATS frames=0: no frame was presented through AFR"; rc=1; fi
  if [ "$hfail" -gt 0 ]; then echo "FAIL: handover_fail=$hfail"; rc=1; fi
  if [ "$vmm" -gt 0 ]; then
    echo "FAIL: verify_mismatch=$vmm"; grep -h ' AFR_VERIFY .*result=mismatch' "${logs[@]}" | head -3 | cut -c1-260; rc=1
  fi
  case $pat in
    *b*)
      if [ "$fb" -eq 0 ] || [ "$hand" -eq 0 ]; then
        if [ "$chaos_degraded" = 1 ]; then echo "WARN: pattern $pat but frames_b=$fb handovers=$hand: B degraded (a known limit of this pair) before it owned a frame"
        else echo "FAIL: pattern $pat but frames_b=$fb handovers=$hand: B never owned a presented frame"; rc=1; fi
      fi ;;
    *)
      if [ "$hand" -gt 0 ]; then echo "FAIL: pattern $pat (A only) but handovers=$hand"; rc=1; fi ;;
  esac
  if [ "$ver" = 1 ]; then
    if [ "$ex" != both ]; then echo "NOTE: WDB_AFR_VERIFY is only used with exec=both"
    elif [ "$vok" -eq 0 ]; then
      if [ "$chaos_degraded" = 1 ]; then echo "WARN: verify requested but verify_ok=0: B degraded (a known limit of this pair) before a frame was compared"
      else echo "FAIL: verify requested but verify_ok=0 (no frame was compared)"; rc=1; fi
    fi
  fi
  local fo fu
  fo=$(grep -h ' AFR_FRAME .* owner=b ' "${logs[@]}" 2>/dev/null | wc -l | tr -d ' ')
  fu=$(grep -h ' AFR_FRAME .* owner=b .*uniform=1' "${logs[@]}" 2>/dev/null | wc -l | tr -d ' ')
  [ "$fo" -eq 0 ] || note "AFR_FRAME owner=b lines=$fo uniform=$fu"
  grep -q 'LOG_TRUNCATED' "${logs[@]}" 2>/dev/null && note "log truncated (WDB_LOG_MAX_MB)"
  return "$rc"
}

# link_dist <links.csv> <role>: "speeds 32GT/s=71% 2.5GT/s=29% median=32 n=<samples> suspended=<n> (runtime_status)" for one role.
link_dist() {
  awk -F, -v r="$2" '$2 == r && $4 ~ /^[0-9.]+$/ { n++; c[$4 + 0]++; v[n] = $4 + 0; if ($6 == "suspended" || $6 == "suspending") s++ }
    END { if (!n) exit
          m = 0; for (k in c) { ks[++m] = k + 0 }
          for (i = 1; i <= m; i++) for (j = i + 1; j <= m; j++) if (ks[j] > ks[i]) { t = ks[i]; ks[i] = ks[j]; ks[j] = t }
          o = ""; for (i = 1; i <= m; i++) o = o sprintf("%sGT/s=%.0f%% ", ks[i], 100 * c[ks[i]] / n)
          for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (v[j] < v[i]) { t = v[i]; v[i] = v[j]; v[j] = t }
          printf "speeds %smedian=%s n=%d suspended=%d", o, v[int((n + 1) / 2)], n, s + 0 }' "$1"
}

# ---- Utilisation, power and link samplers (per card, from sysfs and DRM fdinfo, no root) -------------------------------------
# link_loop <outfile> <parent pid>: once a second the current link speed and width of the SLOT of A and of B ("t,role,bdf,GT/s,width";
# bdf is the port the card's switch plugs into, from the inventory facts; the card's own endpoint link is not the slot's).
# Columns 6 and 7: the CARD's power/runtime_status and power_state (D0 / D3hot...), read without waking it, so a runtime-suspended B
# (no display: BACO) is told apart from an idle one.
link_loop() {
  local out=$1 parent=$2 t cs cw sa sb ep
  sa=$(getfact card_A_slot_bdf); sb=$(getfact card_B_slot_bdf)
  [ -n "$sa" ] || sa=$gpu_a
  [ -n "$sb" ] || sb=$gpu_b
  while kill -0 "$parent" 2>/dev/null; do
    t=$(date +%s.%N 2>/dev/null || date +%s)
    for r in A:$sa B:$sb; do
      [ -n "${r#*:}" ] || continue
      read -r cs cw _ _ <<EOT
$(link_of "$sys/bus/pci/devices/${r#*:}")
EOT
      ep=$gpu_a; [ "${r%%:*}" = A ] || ep=$gpu_b
      echo "$t,${r%%:*},${r#*:},$cs,$cw,$(rd "$sys/bus/pci/devices/$ep/power/runtime_status"),$(rd "$sys/bus/pci/devices/$ep/power_state")" >> "$out"
    done
    sleep 1
  done
}

# fdinfo_loop <outfile> <parent pid>: once a second, for each running test process (wdb_smoke, vkcube, vkcheck, Darktide), every
# distinct amdgpu DRM client in its fdinfo: "t,pid,comm,pdev,client,gfx_ns,vram_kib". The layer's device B is its own client on card B.
fdinfo_loop() {
  local out=$1 parent=$2 t p comm
  echo "t,pid,comm,pdev,client,gfx_ns,vram_kib" > "$out"
  while kill -0 "$parent" 2>/dev/null; do
    t=$(date +%s.%N 2>/dev/null || date +%s)
    for p in $(pgrep -f 'wdb_smoke|vkcube|vkcheck|Darktide' 2>/dev/null); do
      [ -d "/proc/$p/fdinfo" ] || continue
      comm=$(cat "/proc/$p/comm" 2>/dev/null)
      # shellcheck disable=SC2016  # awk program
      awk -v t="$t" -v pid="$p" -v comm="$comm" '
        function flush() { if (drv == "amdgpu" && pdev != "" && !(client in seen)) { seen[client] = 1; printf "%s,%s,%s,%s,%s,%s,%s\n", t, pid, comm, pdev, client, gfx + 0, vram + 0 }
                           drv = ""; pdev = ""; client = ""; gfx = 0; vram = 0 }
        FNR == 1 { flush() }
        /^drm-driver:/ { drv = $2 }
        /^drm-pdev:/ { pdev = $2 }
        /^drm-client-id:/ { client = $2 }
        /^drm-engine-gfx:/ { gfx = $2 }
        /^drm-memory-vram:/ { vram = $2 }
        END { flush() }' "/proc/$p/fdinfo/"* 2>/dev/null >> "$out"
    done
    sleep 1
  done
}

mon_pids=()
# mon_start <dir>: gpu_log.sh (sysfs and amdgpu_top) plus the link and fdinfo samplers, in the background until mon_stop.
mon_start() {
  local d=$1
  mon_pids=()
  mkdir -p "$d"
  if [ -x "$bin/gpu_log.sh" ]; then
    "$bin/gpu_log.sh" "$d" 500 > "$d/gpu_log.out" 2>&1 &
    mon_pids+=("$!")
  fi
  link_loop "$d/links.csv" $$ &
  mon_pids+=("$!")
  fdinfo_loop "$d/fdinfo.csv" $$ &
  mon_pids+=("$!")
}
# Bounded: a sampler that ignores TERM is killed after 3 s (one dry run on a loaded machine left gpu_log.sh running and the step
# waiting on it for minutes; it did not reproduce in 180 further runs, so this is a guard, not a diagnosis).
mon_stop() {
  local p i alive
  for p in "${mon_pids[@]+"${mon_pids[@]}"}"; do kill -TERM "$p" 2>/dev/null; done
  for i in $(seq 1 30); do
    alive=0
    for p in "${mon_pids[@]+"${mon_pids[@]}"}"; do kill -0 "$p" 2>/dev/null && alive=1; done
    [ "$alive" -eq 1 ] || break
    sleep 0.1
  done
  # gpu_log.sh's own TERM trap stops its amdgpu_top child: KILLing it alone would orphan that, so kill the children first.
  for p in "${mon_pids[@]+"${mon_pids[@]}"}"; do
    kill -0 "$p" 2>/dev/null || continue
    pkill -KILL -P "$p" 2>/dev/null
    kill -KILL "$p" 2>/dev/null
  done
  for p in "${mon_pids[@]+"${mon_pids[@]}"}"; do wait "$p" 2>/dev/null; done
  mon_pids=()
}

# role_of <bdf>: A, B or -
role_of() { if [ "$1" = "$gpu_a" ]; then echo A; elif [ "$1" = "$gpu_b" ] && [ "$mode" != rehearse ]; then echo B; else echo -; fi; }

# util_summary <dir> <label>: what the samplers saw, per card; writes <dir>/util-summary.txt, prints it, adds facts.
util_summary() {
  local d=$1 label=$2 out=$1/util-summary.txt line bdf role
  {
    echo "per card, sysfs samples every 0.5 s (gpu_busy_percent, power1_average, VRAM, sclk, temperature):"
    if [ -s "$d/gpu_sysfs.csv" ]; then
      # A power reading that does not move while the card's busy figure goes from idle to busy is a sensor that does not report
      # (2026-11-23: card B's power1_average read 4 W in every sample, busy 0-100 %, sclk 3141 MHz): power_*_w=- and power=sensor_not_reporting.
      awk -F, 'NR > 1 && $3 != "" && $4 ~ /^[0-9.]+$/ {
          if (!($3 in n)) { bl[$3] = $4 + 0; pl[$3] = $8 + 0 }
          n[$3]++; b[$3] += $4; if ($4 + 0 > bm[$3]) bm[$3] = $4 + 0; if ($4 + 0 >= 50) hi[$3]++; if ($4 + 0 < bl[$3]) bl[$3] = $4 + 0
          p[$3] += $8; if ($8 + 0 > pm[$3]) pm[$3] = $8 + 0; if ($8 + 0 < pl[$3]) pl[$3] = $8 + 0
          if ($5 + 0 > vm[$3]) vm[$3] = $5 + 0; if ($7 + 0 > sm[$3]) sm[$3] = $7 + 0; if ($9 + 0 > tm[$3]) tm[$3] = $9 + 0 }
        END { for (k in n) {
            pw = sprintf("power_avg_w=%.0f power_max_w=%.0f", p[k] / n[k] / 1e6, pm[k] / 1e6)
            if (n[k] >= 3 && hi[k] > 0 && bm[k] - bl[k] >= 30 && pm[k] == pl[k])
              pw = sprintf("power_avg_w=- power_max_w=- power=sensor_not_reporting(constant_%.0f_W_while_busy_%.0f-%.0f%%)", pm[k] / 1e6, bl[k], bm[k])
            printf "%s n=%d busy_avg=%.0f busy_max=%.0f busy_ge50_samples=%d %s vram_max_mib=%.0f sclk_max_mhz=%.0f temp_max_c=%.0f\n",
              k, n[k], b[k] / n[k], bm[k], hi[k], pw, vm[k] / 1048576, sm[k] / 1e6, tm[k] / 1000 } }' "$d/gpu_sysfs.csv" | sort |
      while IFS= read -r line; do
        bdf=${line%% *}
        role=$(role_of "$bdf")
        echo "  $role ${line}"
        [ "$role" = - ] || fact "util_${label}_${role}" "${line#* }"
      done
    else
      echo "  (no samples)"
    fi
    echo "DRM fdinfo per client (share of one second of the gfx engine; a client is one process's device on one card):"
    if [ -s "$d/fdinfo.csv" ] && [ "$(wc -l < "$d/fdinfo.csv")" -gt 1 ]; then
      awk -F, 'NR > 1 { k = $2 "," $4 "," $5; if (!(k in t0)) { t0[k] = $1; g0[k] = $6; c[k] = $3 } t1[k] = $1; g1[k] = $6; if ($7 + 0 > vm[k]) vm[k] = $7 + 0 }
        END { for (k in t0) { dt = t1[k] - t0[k]; split(k, f, ","); printf "%s pid=%s %s client=%s samples_s=%.0f gfx_busy_pct=%.1f vram_max_mib=%.0f\n", f[2], f[1], c[k], f[3], dt, (dt > 0 ? (g1[k] - g0[k]) / dt / 1e7 : 0), vm[k] / 1024 } }' "$d/fdinfo.csv" | sort |
      while IFS= read -r line; do
        bdf=${line%% *}
        echo "  $(role_of "$bdf") $line"
      done
    else
      echo "  (no amdgpu DRM client seen: fdinfo unreadable or the process was too short)"
    fi
    if [ -s "$d/links.csv" ]; then
      echo "PCIe link while the step ran (highest speed seen, and its width):"
      for role in A B; do
        line=$(awk -F, -v r="$role" '$2 == r && $4 ~ /^[0-9.]+$/ { if ($4 + 0 > m || (($4 + 0) == m && $5 + 0 > w)) { m = $4 + 0; w = $5 + 0; bdf = $3 } } END { if (m > 0) printf "%s %s %s", bdf, m, w }' "$d/links.csv")
        [ -n "$line" ] || continue
        read -r bdf lspeed lwidth <<EOT
$line
EOT
        echo "  $role $bdf: $lspeed GT/s width x$lwidth"
        fact "link_loaded_$role" "${line#* }"
        echo "$role ${line#* }" >> "$rundir/links-loaded.txt"
      done
      echo "PCIe link over the whole step (share of samples at each speed, the median speed) and the card's runtime PM state; one peak sample proves the slot can, not that it did:"
      for role in A B; do
        line=$(link_dist "$d/links.csv" "$role")
        [ -n "$line" ] || continue
        echo "  $role $line"
        fact "link_dist_${label}_$role" "$line"
      done
    fi
    if [ -s "$d/gpu_sysfs.csv" ]; then
      awk -F, 'NR > 1 && $3 != "" && $4 !~ /^[0-9.]+$/ { na[$3]++ } END { for (k in na) printf "%s %d\n", k, na[k] }' "$d/gpu_sysfs.csv" | while read -r bdf n; do
        echo "  $(role_of "$bdf") $bdf: $n sample(s) with no gpu_busy_percent (sysfs refused: runtime-suspended card?), not counted as busy=0 above"
      done
    fi
  } > "$out"
  cat "$out"
}

# ---- Steps (each runs in its own process: ./run_stage3.sh --step NAME RUNDIR) -----------------------------------------------
step_inventory() {
  local out=$rundir/inventory.txt list bdf kind vram boot why role n rb vis cs cw ms mw scs scw sms smw drv dg numa
  {
    echo "kernel: $(uname -r 2>/dev/null)   cmdline: $(cat /proc/cmdline 2>/dev/null)"
    echo "session: ${XDG_SESSION_TYPE:-unknown} display=${WAYLAND_DISPLAY:+wayland:$WAYLAND_DISPLAY }${DISPLAY:+x11:$DISPLAY}"
    if command -v vulkaninfo >/dev/null 2>&1; then
      echo "vulkaninfo --summary (driver and device lines):"
      DISABLE_MANGOHUD=1 timeout 60 vulkaninfo --summary 2>/dev/null | grep -E 'GPU[0-9]|deviceName|driverName|driverInfo|deviceType|apiVersion' | sed 's/^/  /'
    else
      echo "vulkaninfo: not installed (package vulkan-tools)"
    fi
    for p in "pacman -Q mesa" "dpkg -s libgl1-mesa-dri" "rpm -q mesa-vulkan-drivers"; do
      # shellcheck disable=SC2086
      command -v "${p%% *}" >/dev/null 2>&1 && { timeout 20 $p 2>/dev/null | head -3 | sed 's/^/  package: /'; break; }
    done
    echo
    echo "kernel configuration relevant to peer-to-peer DMA between the cards:"
    local cfg="" k
    if [ -r /proc/config.gz ]; then cfg=$(zcat /proc/config.gz 2>/dev/null)
    elif [ -r "/boot/config-$(uname -r 2>/dev/null)" ]; then cfg=$(cat "/boot/config-$(uname -r)")
    fi
    if [ -z "$cfg" ]; then
      echo "  not readable (/proc/config.gz absent, no /boot/config-<release>)"
      fact kcfg_p2pdma unreadable
    else
      for k in CONFIG_PCI_P2PDMA CONFIG_DMABUF_MOVE_NOTIFY CONFIG_HSA_AMD_P2P CONFIG_ZONE_DEVICE CONFIG_DRM_AMDGPU CONFIG_IOMMU_DEFAULT_PASSTHROUGH CONFIG_AMD_IOMMU; do
        echo "  $(printf '%s\n' "$cfg" | grep -E "^($k=|# $k is not set)" | head -1 | sed 's/^# //; s/ is not set/ is not set/' || true)"
      done
      fact kcfg_p2pdma "$(printf '%s\n' "$cfg" | grep -q '^CONFIG_PCI_P2PDMA=y' && echo y || echo n)"
    fi
    echo "  IOMMU: $(ls "$sys/class/iommu" 2>/dev/null | tr '\n' ' ')(empty = none); cmdline has iommu=$(grep -oE '(amd_)?iommu=[a-z]+' /proc/cmdline 2>/dev/null | tr '\n' ' ')"
    echo
    echo "GPU display devices (sysfs, AMD / NVIDIA / Intel; the iGPU is listed for completeness and never used):"
    list=$(display_devices)
    local connected
    connected=$(connected_by_card)
    while read -r bdf kind vram boot why _; do
      [ -n "$bdf" ] || continue
      role=$(role_of "$bdf")
      [ "$kind" = discrete ] || { [ "$mode" = chaos ] && [ "$role" = B ]; } || role=iGPU
      local d=$sys/bus/pci/devices/$bdf
      drv="" dg=""
      [ -L "$d/driver" ] && drv=$(basename "$(readlink "$d/driver")")
      [ -L "$d/iommu_group" ] && dg=$(basename "$(readlink "$d/iommu_group")")
      numa=$(rd "$d/numa_node")
      rb=$(bar0_mib "$bdf")
      vis=$(rd "$d/mem_info_vis_vram_total")
      read -r cs cw ms mw <<EOT
$(link_of "$d")
EOT
      n=$(printf '%s\n' "$connected" | awk -v b="$bdf" '$1 == b {print $2}')
      echo "$role  $bdf  $kind (by $why)  id $(rd "$d/vendor" | sed 's/0x//'):$(rd "$d/device" | sed 's/0x//')  driver=${drv:--}  boot_vga=$boot  numa=${numa:--}  iommu_group=${dg:--}"
      echo "    VRAM $([ "$vram" = - ] && echo '?' || echo $((vram / 1048576))) MiB, CPU-visible $([ -n "$vis" ] && echo $((vis / 1048576)) || echo '?') MiB, BAR0 ${rb:-?} MiB (ReBAR: $([ -n "$rb" ] && [ "$rb" -ge 4096 ] && echo on || echo 'off or unknown'))"
      echo "    link now $cs GT/s x$cw (max $ms GT/s x$mw); connected connectors: ${n:-0}"
      pci_chain_scan "$bdf"
      printf '%s' "$chain_text"
      echo "    lanes: $chain_lanes ($chain_n bridge(s) other than the card's own switch above it)"
      if [ -n "$chain_slot" ]; then
        read -r scs scw sms smw <<EOT
$(link_of "$sys/bus/pci/devices/$chain_slot")
EOT
        echo "    SLOT link (port $chain_slot, the card's own endpoint link is internal to its switch): $scs GT/s x$scw (max $sms GT/s x$smw)"
      else
        chain_slot=$bdf scs=$cs scw=$cw sms=$ms smw=$mw
        echo "    SLOT link: no bridge above the card, its own link: $scs GT/s x$scw"
      fi
      if [ "$role" = A ] || [ "$role" = B ]; then
        fact "card_${role}_bdf" "$bdf"
        fact "card_${role}_lanes" "$chain_lanes"
        fact "card_${role}_rebar_mib" "${rb:-?}"
        fact "card_${role}_link_idle" "$scs GT/s x$scw (max $sms GT/s x$smw)"
        fact "card_${role}_slot_bdf" "$chain_slot"
        fact "card_${role}_endpoint_link_idle" "$cs GT/s x$cw (max $ms GT/s x$mw)"
        fact "card_${role}_connectors" "${n:-0}"
        fact "card_${role}_iommu_group" "${dg:--}"
        # runtime PM: a card without a display (B) may runtime-suspend (BACO on amdgpu) and idle its link; all readable without root
        fact "card_${role}_runpm_control" "$(rd "$d/power/control")"
        fact "card_${role}_runtime_status" "$(rd "$d/power/runtime_status")"
        fact "card_${role}_power_state" "$(rd "$d/power_state")"
        echo "        power: control=$(rd "$d/power/control") runtime_status=$(rd "$d/power/runtime_status") autosuspend_delay_ms=$(rd "$d/power/autosuspend_delay_ms") power_state=$(rd "$d/power_state") pp_dpm_pcie=$(tr '\n' ' ' < "$d/pp_dpm_pcie" 2>/dev/null)"
        echo "$role $scs $scw $sms $smw" >> "$rundir/links-idle.txt"
      fi
    done <<EOT
$list
EOT
    echo
    echo "idle links read low (2.5 or 8 GT/s) on a card that is not busy; the kit re-reads them while p2p_bench and the AFR steps run."
    echo "which card drives the displays: $(printf '%s\n' "$connected" | awk 'NF {printf "%s (%s connector(s)) ", $1, $2}')"
  } > "$out" 2>&1
  cat "$out"
  note "A=$gpu_a B=${gpu_b:--} lanes A=$(getfact card_A_lanes) B=$(getfact card_B_lanes)"
  [ -n "$(display_devices | awk '$2 == "discrete"')" ] || { echo "FAIL: no discrete GPU in sysfs"; return 1; }
  return 0
}

step_choose_ab() {
  gpu_required
  cat "$rundir/ab-decision.txt"
  local rc=0
  if [ "$mode" = dual ]; then
    [ -n "$gpu_a" ] && [ -n "$gpu_b" ] && [ "$gpu_a" != "$gpu_b" ] || { echo "FAIL: A and B are not two different cards"; rc=1; }
    if command -v vulkaninfo >/dev/null 2>&1; then
      local nv
      nv=$(DISABLE_MANGOHUD=1 timeout 60 vulkaninfo --summary 2>/dev/null | grep -c 'PHYSICAL_DEVICE_TYPE_DISCRETE_GPU')
      echo "vulkaninfo --summary: $nv discrete GPU(s)"
      [ "$nv" -ge 2 ] || { echo "FAIL: Vulkan sees $nv discrete GPU(s), the kernel $WDB_STAGE3_GPUS: the second card has no usable Vulkan driver"; rc=1; }
      note "vulkan discrete GPUs: $nv"
    fi
    echo "render nodes: $(printf '%s ' /dev/dri/renderD* 2>/dev/null)"
  elif [ "$mode" = chaos ]; then
    [ -n "$gpu_a" ] && [ -n "$gpu_b" ] && [ "$gpu_a" != "$gpu_b" ] || { echo "FAIL: A and B are not two different GPUs"; rc=1; }
    echo "chaos pair: A $gpu_a ($(chaos_driver_of "$gpu_a")), B $gpu_b ($(chaos_driver_of "$gpu_b")); pair_driver=$(getfact chaos_pair_driver)"
    if command -v vulkaninfo >/dev/null 2>&1; then
      local nv
      nv=$(DISABLE_MANGOHUD=1 timeout 60 vulkaninfo --summary 2>/dev/null | grep -cE 'PHYSICAL_DEVICE_TYPE_(DISCRETE|INTEGRATED)_GPU')
      echo "vulkaninfo --summary: $nv GPU(s) (discrete or integrated)"
      [ "$nv" -ge 2 ] || { echo "FAIL: Vulkan sees $nv GPU(s): the integrated GPU (or the second device) has no usable Vulkan driver"; rc=1; }
      note "vulkan GPUs: $nv"
    fi
    note "pair_driver=$(getfact chaos_pair_driver)"
  else
    echo "(mode $mode: no B)"
  fi
  return "$rc"
}

# chaos_knobs: the layer in this kit must list the chaos-exec knobs (the kit's layer_knobs mechanism: the "config:" lines of the layer's own
# log). WDB_TEST_CHAOS alone does not say it: an older layer knew it as a report-only mode; WDB_TEST_CHAOS_B_MAX_MB arrived with
# execution (docs/CHAOS_EXEC.md, section 5.6). One reason, and the whole mode is SKIPPED by the loop.
step_chaos_knobs() {
  step_layer_knobs || return 1
  local k miss=""
  for k in WDB_TEST_CHAOS WDB_TEST_CHAOS_B_MAX_MB; do grep -qx "$k" "$rundir/knobs.txt" || miss="$miss $k"; done
  if [ -n "$miss" ]; then
    skip "this kit's layer does not know chaos exec (its knob list lacks:$miss; the layer needs the chaos-exec branch, docs/CHAOS_EXEC.md): the whole --chaos-pair mode is skipped"
  fi
  echo "the layer lists WDB_TEST_CHAOS and WDB_TEST_CHAOS_B_MAX_MB: chaos exec is known"
  note "chaos exec known to this layer"
}

# chaos_ladder: the pair's ladder is run_chaos.sh's; this kit calls it once with the pair it chose, its own tools and the layer the
# install step put in place (run_chaos.sh's c_install and c_inventory are left out), its logs under the run directory. Each of its
# verdicts becomes a fact chaos_ladder_<step> (yes | no | n/a) that the two-card rows it owns and the decision table read. c1_no_b runs
# only on a pair of two drivers (on one driver the C0 rule finds B without WDB_GPU_B). FAIL when a step said no.
step_chaos_ladder() {
  [ -x "$here/run_chaos.sh" ] || [ -f "$here/run_chaos.sh" ] || skip "run_chaos.sh missing from the kit"
  [ -n "$gpu_a" ] && [ -n "$gpu_b" ] || skip "no pair chosen"
  local d=$rundir/chaos-ladder list sum line c v n bad=""
  list=c1_bringup,c2_mirror,c3_memory,c4_present,c5_afr_both,c6_afr_owner,c7_bda
  [ "$(getfact chaos_pair_driver)" = same ] || list=c1_bringup,c1_no_b${list#c1_bringup}
  mkdir -p "$d"
  echo "run_chaos.sh --gpu-a $gpu_a --gpu-b $gpu_b --bin $bin --steps $list (WDB_CHAOS_LOGROOT=$d)"
  WDB_CHAOS_LOGROOT=$d bash "$here/run_chaos.sh" --gpu-a "$gpu_a" --gpu-b "$gpu_b" --bin "$bin" --steps "$list" < /dev/null
  sum=$(find "$d" -maxdepth 2 -name summary.txt 2>/dev/null | sort | tail -1)
  [ -n "$sum" ] || { echo "FAIL: run_chaos.sh wrote no summary.txt"; return 1; }
  for c in $(echo "$list" | tr , ' '); do
    line=$(awk -v n="$c" '$1 == n' "$sum" | head -1)
    v=$(printf '%s' "$line" | awk '{print $2}')
    [ -n "$v" ] || v=-
    fact "chaos_ladder_$c" "$v"
    # The ladder's c2 says how many times B degraded with the one documented reason ("shared_queue_wait degrades=N"): a fact, so
    # the "B degrade recorded" gate can say so (it is expected, not a chaos_degrade_ WARN).
    case $line in *"shared_queue_wait degrades="*) n=${line##*shared_queue_wait degrades=}; n=${n%%[!0-9]*}
      [ "${n:-0}" -eq 0 ] || fact "chaos_ladder_expected_degrades_$c" "$n" ;; esac
    note "$c $v"
    [ "$v" != no ] || bad="$bad $c"
  done
  [ -z "$bad" ] || { echo "FAIL: the ladder said no for:$bad (run_chaos.sh summary: $sum)"; return 1; }
  echo "ladder: $(tr '\n' ' ' < "$rundir/.notes/$step_name" 2>/dev/null)"
}

step_recon() { "$here/collect_recon.sh" "$rundir/recon"; }

step_install() {
  [ -x "$here/install.sh" ] || skip "install.sh missing from the kit"
  "$here/install.sh" || return 1
  local mf=${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d/VkLayer_wdb_afr.json lib
  [ -f "$mf" ] || { echo "manifest missing: $mf"; return 1; }
  lib=$(sed -n 's/.*"library_path"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$mf")
  echo "manifest library_path: $lib"
  [ -f "$lib" ] || { echo "library_path does not exist"; return 1; }
  cmp -s "$lib" "$here/lib/libVkLayer_wdb_afr.so" || { echo "installed library differs from the kit's"; return 1; }
  echo "manifest verified: $mf"
}

# ---- The Stage 0 two-card probes ----
# probe_args: the device selection of the probe tools (they read --gpu-a / --gpu-b, else WDB_GPU_A / WDB_GPU_B).
probe_args() {
  if [ "$mode" = rehearse ]; then echo "--gpu-a $gpu_a --same-device"; else echo "--gpu-a $gpu_a --gpu-b $gpu_b"; fi
}
# verdict_of <stdout file> <KEY>
verdict_of() { sed -n "s/^$2=//p" "$1" | tail -1; }

# run_probe <name> <watchdog s> <extra args...>: the tool with the device selection, output in $rundir/<name>/stdout.txt.
run_probe() {
  local name=$1 wd=$2
  shift 2
  [ -x "$bin/$name" ] || skip "bin/$name missing"
  mkdir -p "$rundir/$name"
  # shellcheck disable=SC2046  # probe_args is a word list
  AMD_VULKAN_ICD=RADV "$bin/$name" $(probe_args) --out "$rundir/$name" --timeout "$wd" "$@" 2>&1 | tee "$rundir/$name/stdout.txt" | cut -c1-300
  return "${PIPESTATUS[0]}"
}

step_probe_bda() {
  real_two_required
  local rc v
  run_probe bda_probe 900 --count 2000
  rc=$?
  v=$(verdict_of "$rundir/bda_probe/stdout.txt" BDA_PROBE_VERDICT)
  note "BDA_PROBE_VERDICT=${v:-none} invalid_opaque=$(verdict_of "$rundir/bda_probe/stdout.txt" bda_total_invalid_opaque) mismatches=$(verdict_of "$rundir/bda_probe/stdout.txt" bda_total_mismatches) of $(verdict_of "$rundir/bda_probe/stdout.txt" bda_total_attempts)"
  fact bda_probe_verdict "${v:-none}"
  [ "$v" = pass ] || { echo "FAIL: BDA_PROBE_VERDICT=${v:-none} $(verdict_of "$rundir/bda_probe/stdout.txt" BDA_PROBE_VERDICT_REASON)"; return 1; }
  return "$rc"
}

step_probe_hostshare() {
  two_required
  local rc v hb
  [ "$mode" != rehearse ] || note "same-device: the dma-buf mechanics only, not cross-card sharing"
  run_probe hostshare 300
  rc=$?
  local f=$rundir/hostshare/stdout.txt
  v=$(verdict_of "$f" HOSTSHARE_VERDICT)
  hb=$(sed -n 's/^hs_.*_bw_copy_imported_to_blocal_gbps=//p' "$f" | sort -n | tail -1)
  note "HOSTSHARE_VERDICT=${v:-none} B_reads_A_host_memory_gbps=${hb:--} replay_ok=$(grep -c '_import_replay=ok' "$f") same_address=$(grep -c '_same_address=1' "$f")"
  fact hostshare_verdict "${v:-none}"
  fact hostshare_gbps "${hb:--}"
  fact hostshare_replay "$(grep -c '_import_replay=ok' "$f")/$(grep -c '_import_replay=' "$f") same_address $(grep -c '_same_address=1' "$f")/$(grep -c '_same_address=' "$f")"
  case $v in pass) ;; skip) skip "hostshare says skip: $(verdict_of "$f" HOSTSHARE_VERDICT_REASON)" ;; *) echo "FAIL: HOSTSHARE_VERDICT=${v:-none} $(verdict_of "$f" HOSTSHARE_VERDICT_REASON)"; return 1 ;; esac
  return "$rc"
}

# p2p_routes <stdout file>: "<tag> <mode> <placement> <GB/s> <MB/s> <ms/frame> <bytes>" per measured route.
p2p_routes() {
  awk -F= '
    /^p2p_[a-z0-9_]+_bytes=/ { k = $1; sub(/^p2p_/, "", k); sub(/_bytes$/, "", k); bytes[k] = $2 }
    /^p2p_[a-z0-9_]+_[abc]_gbps=/ { k = $1; sub(/^p2p_/, "", k); sub(/_gbps$/, "", k); m = substr(k, length(k)); t = substr(k, 1, length(k) - 2); gb[t SUBSEP m] = $2; if (!((t SUBSEP m) in seen)) { seen[t SUBSEP m] = 1; order[++n] = t SUBSEP m } }
    /^p2p_[a-z0-9_]+_[abc]_placement=/ { k = $1; sub(/^p2p_/, "", k); sub(/_placement$/, "", k); m = substr(k, length(k)); t = substr(k, 1, length(k) - 2); pl[t SUBSEP m] = $2 }
    END { for (i = 1; i <= n; i++) { key = order[i]; split(key, f, SUBSEP); t = f[1]; m = f[2]; g = gb[key] + 0
            printf "%s %s %s %.2f %.0f %.2f %d\n", t, m, (key in pl ? pl[key] : "-"), g, g * 1000, (g > 0 ? bytes[t] / (g * 1e6) : 0), bytes[t] } }' "$1"
}

step_probe_p2p() {
  two_required
  local rc v f=$rundir/p2p_bench/stdout.txt d=$rundir/p2p_bench-mon line
  mon_start "$d"
  run_probe p2p_bench 720 --modes abc
  rc=$?
  mon_stop
  util_summary "$d" "$step_name" > /dev/null
  v=$(verdict_of "$f" P2P_VERDICT)
  echo
  echo "transfer routes B -> A, 2560x1440 frames (rgba8 = 14.7 MB, rgba16f = 29.5 MB; *ref* rows are 5120x1440, reported only):"
  printf '  %-12s %-5s %-10s %8s %9s %10s\n' frame route placement GB/s MB/s ms/frame
  p2p_routes "$f" | while read -r t m pl g mb ms _; do printf '  %-12s %-5s %-10s %8s %9s %10s\n' "$t" "$m" "$pl" "$g" "$mb" "$ms"; done
  echo "  routes: a = B writes into A's VRAM (peer-to-peer write), b = A reads B's VRAM (peer-to-peer read), c = system-memory bounce (B writes host memory, A reads it)"
  echo "  links (p2p_link_A/B: the narrowest / slowest link on the path up to the root port first, then the card's own endpoint link):"
  for line in "$(grep -m1 '^p2p_link_A=' "$f")" "$(grep -m1 '^p2p_link_B=' "$f")"; do [ -z "$line" ] || echo "  $line"; done
  note "P2P_VERDICT=${v:-none} rgba8=$(sed -n 's/^p2p_rgba8_verdict=//p' "$f" | head -1)/$(sed -n 's/^p2p_rgba8_best_path=//p' "$f" | head -1) rgba16f=$(sed -n 's/^p2p_rgba16f_verdict=//p' "$f" | head -1)/$(sed -n 's/^p2p_rgba16f_best_path=//p' "$f" | head -1)"
  fact p2p_verdict "${v:-none}"
  fact p2p_reason "$(verdict_of "$f" P2P_VERDICT_REASON)"
  p2p_routes "$f" > "$rundir/p2p-routes.txt"
  for t in rgba8 rgba16f; do
    fact "p2p_${t}_verdict" "$(sed -n "s/^p2p_${t}_verdict=//p" "$f" | head -1)"
    fact "p2p_${t}_best_path" "$(sed -n "s/^p2p_${t}_best_path=//p" "$f" | head -1)"
    fact "p2p_${t}_fps_ceiling" "$(sed -n "s/^p2p_${t}_fps_ceiling=//p" "$f" | head -1)"
  done
  case $v in
    p2p | sysmem_bounce) ;;
    unknown_placement) echo "NOTE: placement could not be told (P2P_VERDICT_GBPS=$(verdict_of "$f" P2P_VERDICT_GBPS)); the throughput numbers above still stand" ;;
    skip) skip "p2p_bench says skip: $(verdict_of "$f" P2P_VERDICT_REASON)" ;;
    *) echo "FAIL: P2P_VERDICT=${v:-none} $(verdict_of "$f" P2P_VERDICT_REASON)"; return 1 ;;
  esac
  return "$rc"
}

step_probe_uffd() {
  [ -x "$bin/uffd_probe" ] || skip "bin/uffd_probe missing"
  mkdir -p "$rundir/uffd_probe"
  "$bin/uffd_probe" --out "$rundir/uffd_probe" --total-timeout 240 2>&1 | tee "$rundir/uffd_probe/stdout.txt" | cut -c1-300
  local rc=${PIPESTATUS[0]} r
  r=$(sed -n 's/^RECOMMENDED_PATH=//p' "$rundir/uffd_probe/stdout.txt" | tail -1)
  note "RECOMMENDED_PATH=${r:-none}"
  fact uffd_path "${r:-none}"
  return "$rc"
}

# ---- Mirror on two cards ----
step_vkcheck_mirror() {
  two_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  two_env mirror
  bda_strict=1
  export WDB_LOG_DIR=$rundir/vkcheck-mirror WDB_LOG_LEVEL=debug
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcheck.out" | head -40
  grep -qE 'Insert instance layer.*VK_LAYER_WDB_afr' "$WDB_LOG_DIR/vkcheck.out" || { echo "loader debug: no 'Insert instance layer VK_LAYER_WDB_afr' line"; note "NO loader line for the layer"; rc=1; }
  # shellcheck disable=SC2046
  grep -hE ' (MIRROR_ICD|MIRROR_ICD_DIAG|MIRROR_TOPOLOGY|MIRROR_FALLBACK|MIRROR_DEVICE) ' $(find "$WDB_LOG_DIR" -maxdepth 1 -name 'layer-*.log') > "$WDB_LOG_DIR/mirror-lines.txt" 2>/dev/null
  cut -c1-300 "$WDB_LOG_DIR/mirror-lines.txt"
  judge_mirror "$WDB_LOG_DIR" || rc=1
  return "$rc"
}

# run_smoke <label> <scenarios> [wdb_smoke args...] with the environment the caller exported. Judged on SMOKE_RESULT, then on the
# layer logs (judge: mirror, or afr with the pattern, exec and verify of the environment).
run_smoke() {
  local label=$1 scen=$2 judge=$3 mon=$4
  shift 4
  two_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  local s missing="" d=$rundir/smoke-$label
  for s in $(echo "$scen" | tr , ' '); do
    [ "$s" = all ] || "$bin/wdb_smoke" --list 2>/dev/null | awk '{print $1}' | grep -qx "$s" || missing="$missing $s"
  done
  [ -z "$missing" ] || skip "this wdb_smoke has no scenario:$missing"
  mkdir -p "$d"
  # Timed steps set smoke_log_level=info: at debug the layer's pixel scan (and with verify the compare) runs inside the handover
  # and is measured with it. The untimed verify steps keep debug.
  export WDB_LOG_DIR=$d WDB_LOG_LEVEL=${smoke_log_level:-debug} WDB_LOG_MAX_MB=256
  local nb
  nb=$(chaos_nobda "$bin/wdb_smoke")
  echo "wdb_smoke --scenario $scen $*${nb:+ $nb} (WDB_LOG_LEVEL=$WDB_LOG_LEVEL WDB_MODE=$WDB_MODE WDB_TEST_CHAOS=${WDB_TEST_CHAOS:--} WDB_AFR_EXEC=${WDB_AFR_EXEC:--} WDB_AFR_PATTERN=${WDB_AFR_PATTERN:--} WDB_AFR_VERIFY=${WDB_AFR_VERIFY:--} WDB_GPU_A=${WDB_GPU_A:--} WDB_GPU_B=${WDB_GPU_B:--})"
  [ "$mon" = 1 ] && mon_start "$d/util"
  "$bin/wdb_smoke" --scenario "$scen" --out "$d" --timeout 240 --global-timeout "${smoke_global:-1000}" "$@" ${nb:+"$nb"} > "$d/stdout.txt" 2> "$d/stderr.txt"
  local rc=$?
  [ "$mon" = 1 ] && { mon_stop; util_summary "$d/util" "$label"; }
  grep -E '^(SMOKE|DIAG|FAIL|  mismatch|  device)' "$d/stdout.txt" | cut -c1-300
  kit_extent_loud "$label" "$d/stdout.txt" || true   # loud, not a failure here: only the full-size steps depend on the size
  local res
  res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" | tail -1)
  [ -n "$res" ] || { echo "FAIL: no SMOKE_RESULT line (exit $rc)"; tail -5 "$d/stderr.txt"; return 1; }
  note "$res"
  local fails
  fails=$(grep -oE '^SMOKE scenario=[a-z_0-9]+ result=fail' "$d/stdout.txt" | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
  if [ -n "$fails" ]; then note "failed: $fails"; echo "FAIL: scenario(s) failed: $fails"; rc=1; fi
  case $judge in
    mirror) judge_mirror "$d" || rc=1 ;;
    afr) judge_afr "$d" "$WDB_AFR_PATTERN" "$WDB_AFR_EXEC" "$WDB_AFR_VERIFY" || rc=1 ;;
  esac
  return "$rc"
}

windowed_or_skip() { have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"; smoke_global=500; }

# The whole list including bda: on two cards A and B have separate address spaces, so B's replay of A's capture addresses is real.
step_smoke_mirror() {
  two_env mirror
  bda_strict=1
  export WDB_VERIFY=1
  [ "$mode" != dual ] || note "bda included (two address spaces)"
  [ "$mode" != chaos ] || chaos_no_replay || note "bda included (same driver on both: address replay is possible)"
  local list=all
  # a rehearsal shares one address space: everything except bda, as run_stage1.sh does
  if [ "$mode" = rehearse ] || chaos_no_replay; then
    list=$("$bin/wdb_smoke" --list 2>/dev/null | awk '$1 != "bda" && $1 != "" && $0 !~ /\[(not in all|windowed only)\]/ {print $1}' | paste -sd, -)
    if [ "$mode" = chaos ]; then note "chaos pair of two drivers: bda excluded (rung 7 unavailable on this pair)"; else note "rehearsal: bda excluded"; fi
  fi
  smoke_global=1400
  run_smoke mirror "$list" mirror 0
}
step_smoke_mirror_win() {
  windowed_or_skip
  two_env mirror
  bda_strict=1
  export WDB_VERIFY=1
  local list=bda,present,present_static
  [ "$mode" != rehearse ] || { list=present,present_static; note "rehearsal: bda excluded"; }
  if chaos_no_replay; then list=present,present_static; note "chaos pair of two drivers: bda excluded (rung 7 unavailable on this pair)"; fi
  # shellcheck disable=SC2046  # two words or none
  run_smoke mirror-win "$list" mirror 0 --windowed --frames 120 $(chaos_dims)
}

# mem_shadow: every dirty-tracking backend x mode with B executing (the shadow write-back must be byte-exact on A and B).
shadow_backends=(uffd_async uffd_sync fullcopy)
shadow_modes=(default gpu_half dirty_init gpu_first never_mapped)
step_shadow() {
  two_required
  [ -x "$bin/mem_shadow" ] || skip "bin/mem_shadow missing"
  local d=$rundir/shadow b m arg rc res fails=0 total=0 benv
  mkdir -p "$d"
  : > "$d/results.txt"
  two_env mirror
  # rehearsal: one card, B only records (as run_stage1.sh does): the A side is what is proved
  [ "$mode" != rehearse ] || export WDB_TEST_B_EXEC=record_only
  for b in "${shadow_backends[@]}"; do
    for m in "${shadow_modes[@]}"; do
      arg=$m
      [ "$m" = default ] && arg=""
      total=$((total + 1))
      WDB_DIRTY=$b MEM_SHADOW_BIG_MIB=256 timeout -k 10 90 "$bin/mem_shadow" "$d/$b-$m.log" shadow ${arg:+"$arg"} > "$d/$b-$m.txt" 2>&1
      rc=$?
      if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "TIMEOUT: WDB_DIRTY=$b mode=$m killed after 90 s"
        res="MEM_SHADOW_RESULT mode=$m backend=- result=TIMEOUT(90s)"
      else
        res=$(grep -m1 '^MEM_SHADOW_RESULT ' "$d/$b-$m.txt")
        [ -n "$res" ] || res="MEM_SHADOW_RESULT mode=$m backend=- result=FAIL(exit_$rc,no_result_line)"
      fi
      case $res in *result=PASS* | *result=SKIP*) ;; *) [ "$rc" -ne 0 ] || rc=1 ;; esac  # a result line that is not a pass counts even when the exit code says 0
      [ "$rc" -eq 0 ] || fails=$((fails + 1))
      echo "requested=$b exit=$rc ${res#MEM_SHADOW_RESULT }" | tee -a "$d/results.txt"
      [ "$rc" -eq 0 ] || grep -E '^FAIL' "$d/$b-$m.txt" | head -3
    done
  done
  benv=$(grep -hE ' MIRROR_TOPOLOGY ' "$d"/*.log 2>/dev/null | head -1)
  [ -z "$benv" ] || note "topology=$(fv "$benv" topology) b_exec=$(fv "$benv" b_exec) host_rung=$(fv "$benv" host_rung)"
  [ -z "$benv" ] || fact topology_shadow "topology=$(fv "$benv" topology) b_exec=$(fv "$benv" b_exec) bda_replay_b=$(fv "$benv" bda_replay_b) host_rung=$(fv "$benv" host_rung)"
  note "$fails failed of $total"
  fact shadow_failed "$fails/$total"
  fact shadow_zero_allocs "$(grep -c 'shadow_allocs=0\( \|$\)' "$d/results.txt")"
  [ "$fails" -eq 0 ] || return 1
  return 0
}

step_vkcube_mirror() {
  two_required
  command -v vkcube >/dev/null 2>&1 || skip "vkcube not installed (package vulkan-tools)"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  two_env mirror
  export WDB_VERIFY=1 WDB_LOG_DIR=$rundir/vkcube-mirror
  mkdir -p "$WDB_LOG_DIR"
  vkcube --c 600 > "$WDB_LOG_DIR/vkcube.out" 2>&1
  local rc=$?
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcube.out" | tail -20
  judge_mirror "$WDB_LOG_DIR" || rc=1
  return "$rc"
}

# ---- AFR on two cards ----
step_vkcheck_afr() {
  two_required
  [ -x "$bin/vkcheck" ] || skip "bin/vkcheck missing"
  afr_env owner ab 0
  export WDB_LOG_DIR=$rundir/vkcheck-afr WDB_LOG_LEVEL=debug
  mkdir -p "$WDB_LOG_DIR"
  "$bin/vkcheck" > "$WDB_LOG_DIR/vkcheck.out" 2>&1
  local rc=$? logs line
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcheck.out" | head -40
  logs=$(find "$WDB_LOG_DIR" -maxdepth 1 -name 'layer-vkcheck-*.log' 2>/dev/null | sort)
  [ -n "$logs" ] || { echo "no layer-vkcheck-*.log in $WDB_LOG_DIR"; note "NO layer log"; return 1; }
  # shellcheck disable=SC2086
  grep -hE ' (AFR_INIT|AFR_OFF|MIRROR_ICD|MIRROR_TOPOLOGY|MIRROR_FALLBACK) ' $logs > "$WDB_LOG_DIR/afr-lines.txt" 2>/dev/null
  cut -c1-300 "$WDB_LOG_DIR/afr-lines.txt"
  line=$(grep -h ' AFR_INIT ' "$WDB_LOG_DIR/afr-lines.txt" | head -1)
  if [ -z "$line" ]; then
    echo "FAIL: no AFR_INIT ($(grep -m1 -oE 'MIRROR_FALLBACK action=[^ ]+ reason=[^ ]+' "$WDB_LOG_DIR/afr-lines.txt"))"; note "no AFR_INIT"; return 1
  fi
  note "AFR_INIT state=$(fv "$line" state) reason=$(fv "$line" reason)"
  [ "$(fv "$line" state)" = on ] || { echo "FAIL: AFR_INIT state=$(fv "$line" state) reason=$(fv "$line" reason)"; rc=1; }
  # shellcheck disable=SC2086
  judge_topology $logs || rc=1
  return "$rc"
}

afr_scenarios=afr_clear,afr_draw,afr_inflight
# "Is AFR alive on two cards": one short pattern-b smoke (every presented frame rendered on B and handed over), about 5 s of frames.
# Runs right after vkcheck_afr, before every long probe; its own gate and a console line (afr_alive_line).
step_afr_alive() { afr_env owner b 0; run_afr_smoke afr-alive afr_draw --windowed --frames 300; }
# On a chaos pair B is a slow integrated GPU with little memory: every window is 640x360 unless the step says chaos_full=1 (the one
# full-size handover).
chaos_dims() { if [ "$mode" = chaos ] && [ "${chaos_full:-0}" != 1 ]; then echo "--width 640 --height 360"; fi; }
run_afr_smoke() {
  local label=$1 scen=$2
  shift 2
  windowed_or_skip
  # shellcheck disable=SC2046  # two words or none
  run_smoke "$label" "$scen" afr 1 "$@" $(chaos_dims)
}

step_smoke_afr_both() { afr_env both ab 1; run_afr_smoke afr-both $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_ab() { afr_env owner ab 0; run_afr_smoke afr-owner-ab $afr_scenarios --windowed --frames 120; }
# the chaos pair's second pattern: three frames of A for one of B (the iGPU is the slow one)
step_smoke_afr_both_aaab() { afr_env both aaab 1; run_afr_smoke afr-both-aaab $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_aaab() { afr_env owner aaab 0; run_afr_smoke afr-owner-aaab $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_b() { afr_env owner b 0; run_afr_smoke afr-owner-b $afr_scenarios --windowed --frames 120; }
step_smoke_afr_owner_a() { afr_env owner a 0; run_afr_smoke afr-owner-a $afr_scenarios --windowed --frames 120; }
step_smoke_afr_present_both() { afr_env both ab 1; run_afr_smoke afr-present-both present,present_static --windowed --frames 120; }
step_smoke_afr_present_owner() { afr_env owner ab 0; run_afr_smoke afr-present-owner present,present_static --windowed --frames 120; }

# The full-size handover scenario. It is NOT inferred from a name prefix (Stage 2b adds several other afr_* scenarios that run at
# window size, one of them a negative control). It is the scenario named in WDB_STAGE3_BIG_SCENARIO, else every scenario that
# `wdb_smoke --list` tags "[full-size]". WDB_STAGE3_BIG_ARGS adds wdb_smoke arguments (a size, say).
big_scenarios() {
  [ -x "$bin/wdb_smoke" ] || return 0
  if [ -n "${WDB_STAGE3_BIG_SCENARIO:-}" ]; then echo "$WDB_STAGE3_BIG_SCENARIO"; return 0; fi
  "$bin/wdb_smoke" --list 2>/dev/null | awk '/\[full-size\]/ {print $1}' | paste -sd, -
}
big_skip_reason="this wdb_smoke tags no scenario [full-size] in --list and WDB_STAGE3_BIG_SCENARIO is not set; the handover gate is not measured"
step_smoke_afr_big_owner() {
  two_required
  local list
  list=$(big_scenarios)
  [ -n "$list" ] || skip "$big_skip_reason"
  note "scenarios: $list ${WDB_STAGE3_BIG_ARGS:-}"
  afr_env owner ab 0
  chaos_full=1   # the one full-size handover of the chaos pair
  local rc=0 smoke_log_level=info   # timed: default log level, no verify; smoke_afr_big_both is the untimed verify step
  # shellcheck disable=SC2086
  run_afr_smoke afr-big-owner "$list" --windowed --frames 120 ${WDB_STAGE3_BIG_ARGS:-} || rc=$?
  [ "$rc" = 77 ] && return 77
  kit_fullsize_after afr-big-owner || rc=1   # a surface that is not full size voids the handover figures
  return "$rc"
}
step_smoke_afr_big_both() {
  two_required
  local list
  list=$(big_scenarios)
  [ -n "$list" ] || skip "$big_skip_reason"
  note "scenarios: $list ${WDB_STAGE3_BIG_ARGS:-}"
  afr_env both ab 1
  local rc=0
  # shellcheck disable=SC2086
  run_afr_smoke afr-big-both "$list" --windowed --frames 120 ${WDB_STAGE3_BIG_ARGS:-} || rc=$?
  [ "$rc" = 77 ] && return 77
  kit_fullsize_after afr-big-both || rc=1
  return "$rc"
}
# The other afr_* scenarios of this wdb_smoke (Stage 2b's dependency scenarios), at window size, exec=both with verification. Not
# in any gate of the decision table: some are negative controls that fail by design without their knob.
step_smoke_afr_extra() {
  two_required
  [ -x "$bin/wdb_smoke" ] || skip "bin/wdb_smoke missing"
  local list
  list=$("$bin/wdb_smoke" --list 2>/dev/null | awk '$1 ~ /^afr_/ && !/\[full-size\]/ {print $1}' | grep -vxE 'afr_clear|afr_draw|afr_inflight' | paste -sd, -)
  [ -n "$list" ] || skip "this wdb_smoke lists no further afr_* scenario"
  note "scenarios: $list (informational, in no gate)"
  afr_env both ab 1
  run_afr_smoke afr-extra "$list" --windowed --frames 120
}

# ---- Stage 2b wave 2 (kit_afr_steps.sh), the steps that apply to two cards. Isolation of B (WDB_TEST_ISOLATE) does not: with two cards A
# and B already have separate address spaces. A surface that is not 2560x1440 voids the full-size steps: window_check says so first.
step_smoke_afr_deferred_d2() { kit_step_deferred 2; }
step_smoke_afr_deferred_d0() { kit_step_deferred 0; }
step_smoke_afr_xfer() { kit_step_xfer; }
step_smoke_afr_gpuload() { kit_step_gpuload; }
step_smoke_afr_tp_dmabuf() { kit_step_transport dmabuf; }
step_smoke_afr_tp_hostptr() { kit_step_transport hostptr; }
step_smoke_afr_tp_memcpy() { kit_step_transport memcpy; }
step_smoke_afr_pq_app() { kit_step_pq app; }
step_smoke_afr_pq_own() { kit_step_pq own; }

# present_probe (ruling 22, as in run_stage2.sh): can the layer present from a queue family of its own on card A, and does that
# queue run while A's graphics queue is busy? Runs WITHOUT the layer (the probe disables implicit layers); one card is enough.
# Needs an X display (an xcb window through XWayland). docs/stage2b/background/present-probe.md explains the verdicts.
step_present_probe() {
  gpu_required
  [ -x "$bin/present_probe" ] || skip "bin/present_probe missing"
  [ -n "${DISPLAY:-}" ] || skip "no X display (\$DISPLAY unset): present_probe needs XWayland"
  [ -z "$gpu_a" ] || export WDB_GPU_A=$gpu_a
  local d=$rundir/present-probe rc=0 v
  mkdir -p "$d"
  AMD_VULKAN_ICD=RADV "$bin/present_probe" --out "$d" --timeout 420 > "$d/stdout.txt" 2>&1 || rc=$?
  grep -E '^(pp_qf[0-9]+_(flags|count|present)|pp_surface(_usage|_usage_transfer_(src|dst)|_present_modes|_current_extent)?|pp_swapchain_usage|pp_tested_(format|present_mode)|pp_window_(extent_matches_request|visible)|pp_device_features_enabled|pp_present_wait|pp_t2_.*_(result|first_error|throttled|fps|sharing_modes_ok|x_only_ok|g_render_x_present_ok)|pp_t3_.*_(n|p50_ms|p95_ms|p99_ms|ratio_x_behind_over_x_alone|x_behind_over_backlog|g_behind_over_backlog|x_behind_late|backlog_slowdown_by_x_pct|batch_calibrated|batch_ms|note)|pp_validation_.*|PRESENT_PROBE_[A-Z_]*)=' "$d/stdout.txt" | cut -c1-300
  v=$(verdict_of "$d/stdout.txt" PRESENT_PROBE_VERDICT)
  fact present_probe_verdict "${v:-none}"
  [ -n "$v" ] || { note "present_probe: no verdict line (exit $rc)"; return 1; }
  note "PRESENT_PROBE_VERDICT=$v"
  [ "$rc" -eq 3 ] && skip "$(grep -E '^PRESENT_PROBE_VERDICT_REASON=' "$d/stdout.txt" | tail -1)"
  return "$rc"
}

step_vkcube_afr() {
  two_required
  command -v vkcube >/dev/null 2>&1 || skip "vkcube not installed (package vulkan-tools)"
  have_display || skip "no display (\$DISPLAY and \$WAYLAND_DISPLAY unset)"
  afr_env owner ab 0
  export WDB_LOG_DIR=$rundir/vkcube-afr
  mkdir -p "$WDB_LOG_DIR"
  mon_start "$WDB_LOG_DIR/util"
  vkcube --c 600 > "$WDB_LOG_DIR/vkcube.out" 2>&1
  local rc=$?
  mon_stop
  util_summary "$WDB_LOG_DIR/util" vkcube-afr
  grep -v 'LAYER:' "$WDB_LOG_DIR/vkcube.out" | tail -20
  judge_afr "$WDB_LOG_DIR" ab owner 0 || rc=1
  return "$rc"
}

# Kernel messages for the session window: dmesg (sudo -n, else unprivileged when dmesg_restrict allows) and journalctl -k. Besides
# the amdgpu lines, the PCIe and IOMMU lines: a new x8/x8 pair is where AER errors and IO page faults would show.
collect_kernel() {  # collect_kernel <rundir> <tag>
  local r=$1 tag=$2 d since how="" tfmt="" cut="" nvl=""
  d=$r/kernel
  mkdir -p "$d"
  since=$(cat "$r/.started_epoch" 2>/dev/null || echo "")
  # The redirect is meant to run as the user: only dmesg itself is privileged.
  # Only the session window counts: the boot-time ring buffer holds routine lines ("AER: enabled with IRQ", old *ERROR* lines).
  # ISO timestamps (util-linux dmesg) are compared with the session start as text; an old dmesg falls back to the whole buffer.
  if [ -n "$since" ] && dmesg --time-format iso >/dev/null 2>&1; then tfmt="--time-format iso"; fi
  if [ -n "$tfmt" ] && [ -n "$since" ]; then cut=$(date -d "@$since" +%Y-%m-%dT%H:%M:%S 2>/dev/null || date -r "$since" +%Y-%m-%dT%H:%M:%S 2>/dev/null); fi
  # shellcheck disable=SC2086,SC2024
  if command -v sudo >/dev/null 2>&1 && timeout 20 sudo -n dmesg $tfmt > "$d/dmesg-$tag.raw" 2>/dev/null; then
    how="sudo -n"
  elif timeout 20 dmesg $tfmt > "$d/dmesg-$tag.raw" 2>/dev/null; then
    how="unprivileged"
  else
    how="not permitted (dmesg_restrict and no passwordless sudo)"
    : > "$d/dmesg-$tag.raw"
  fi
  if [ -n "$cut" ]; then
    awk -v c="$cut" 'substr($0, 1, 19) >= c' "$d/dmesg-$tag.raw" > "$d/dmesg-$tag.win" && mv "$d/dmesg-$tag.win" "$d/dmesg-$tag.raw"
    how="$how, session window from $cut"
  else
    how="$how, whole boot buffer"
  fi
  kit_kernel_amdgpu "$d/dmesg-$tag.raw" "$d" "$tag" "$since"
  grep -iE 'pcieport|AER|PCIe Bus Error|IO_PAGE_FAULT|AMD-Vi|iommu' "$d/dmesg-$tag.raw" > "$d/dmesg-pci-$tag.txt" 2>/dev/null || true
  nvl=$(kit_kernel_nvidia "$d/dmesg-$tag.raw" "$d" "$tag" "$since")
  rm -f "$d/dmesg-$tag.raw"
  # The journal first (its lines are written after the dmesg line): can this user read the kernel part of it at all (a readable
  # journal always has boot lines; journalctl exits 0 either way), and the session window.
  local jr="" jw="" jwin=0
  if command -v journalctl >/dev/null 2>&1; then
    if [ "$(timeout 20 journalctl -k -b --no-pager -n 5 2>&1 | grep -c -v -e '^-- No entries' -e '^Hint:')" -gt 0 ]; then
      jr="[$tag] journal: readable"
    else
      jr="[$tag] journal: UNREADABLE (no kernel line of this boot visible to $(id -un 2>/dev/null); add the user to systemd-journal or adm)"
    fi
    if [ -n "$since" ] && timeout 60 journalctl -k --no-pager -o short-iso-precise --since "@$since" > "$d/journal-kernel-$tag.txt" 2>"$d/journal-kernel-$tag.err"; then
      jw="[$tag] journalctl -k since $(date -d "@$since" 2>/dev/null || echo "@$since"): $(wc -l < "$d/journal-kernel-$tag.txt" | tr -d ' ') lines"
      case $jr in *": readable") jwin=1 ;; esac
    else
      jw="[$tag] journalctl -k: failed ($(head -1 "$d/journal-kernel-$tag.err" 2>/dev/null))"
    fi
  fi
  case $how in
    "not permitted"*)
      # Nothing was read: "0 lines" would read as clean. Say unreadable, and count in the journal's window when that is readable.
      local jx=""
      [ "$jwin" = 0 ] || jx=$(printf '; from journalctl -k instead (session window): amdgpu lines: %s; pcie/iommu lines: %s' \
        "$(grep -ci 'amdgpu' "$d/journal-kernel-$tag.txt" | tr -d ' ')" \
        "$(grep -ciE 'pcieport|AER|PCIe Bus Error|IO_PAGE_FAULT|AMD-Vi|iommu' "$d/journal-kernel-$tag.txt" | tr -d ' ')")
      echo "[$tag] dmesg: $how; amdgpu lines: unreadable; pcie/iommu lines: unreadable$nvl$jx" | tee -a "$d/README.txt"
      ;;
    *) echo "[$tag] dmesg: $how; amdgpu lines: $(wc -l < "$d/dmesg-amdgpu-$tag.txt" | tr -d ' '); pcie/iommu lines: $(wc -l < "$d/dmesg-pci-$tag.txt" | tr -d ' ')$nvl" | tee -a "$d/README.txt" ;;
  esac
  if [ -n "$jr" ]; then
    case $jr in *": readable") echo "$jr" >> "$d/README.txt" ;; *) echo "$jr" | tee -a "$d/README.txt" ;; esac
    echo "$jw" | tee -a "$d/README.txt"
  else
    echo "[$tag] journalctl: not available" | tee -a "$d/README.txt"
  fi
}

# kernel_sources <rundir>: which kernel log the "kernel log clean" gate rests on, from kernel/README.txt's [auto] lines: "dmesg",
# "dmesg + journalctl -k", "journalctl -k (dmesg not permitted)", or "none" when nothing was readable.
kernel_sources() {
  local f=$1/kernel/README.txt dm=0 jo=0
  grep -q '^\[auto\] dmesg: ' "$f" 2>/dev/null && ! grep -q '^\[auto\] dmesg: not permitted' "$f" && dm=1
  grep -q '^\[auto\] journal: readable' "$f" 2>/dev/null && grep -q '^\[auto\] journalctl -k since ' "$f" && jo=1
  case $dm$jo in
    11) echo "dmesg + journalctl -k" ;; 10) echo "dmesg" ;; 01) echo "journalctl -k (dmesg not permitted)" ;; *) echo "none" ;;
  esac
}

# aer_snapshot <outfile>: the PCIe AER counters (world-readable sysfs, no root) of A, B and every bridge above each, up to the root
# port: "bdf correctable nonfatal fatal" (TOTAL_ERR_* of aer_dev_*; "-" where the file is absent). Taken at the start, before every
# cross-card step and at the end; the kernel gate compares the first and the last.
aer_snapshot() {
  local out=$1 bdf p seen=" " c nf f
  mkdir -p "$(dirname "$out")"
  : > "$out"
  for bdf in $gpu_a $gpu_b; do
    p=$(readlink -f "$sys/bus/pci/devices/$bdf" 2>/dev/null) || continue
    while [ -n "$p" ] && [ "$p" != / ]; do
      bdf=${p##*/}
      case $bdf in [0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f].[0-7]) ;; *) break ;; esac
      case $seen in *" $bdf "*) ;; *)
        seen="$seen$bdf "
        c=$(awk '$1 == "TOTAL_ERR_COR" {print $2}' "$p/aer_dev_correctable" 2>/dev/null)
        nf=$(awk '$1 == "TOTAL_ERR_NONFATAL" {print $2}' "$p/aer_dev_nonfatal" 2>/dev/null)
        f=$(awk '$1 == "TOTAL_ERR_FATAL" {print $2}' "$p/aer_dev_fatal" 2>/dev/null)
        echo "$bdf ${c:--} ${nf:--} ${f:--}" >> "$out" ;;
      esac
      p=${p%/*}
    done
  done
}
# aer_delta <first> <last>: "correctable=<n> nonfatal=<n> fatal=<n> devices=<n readable> [bdf:+n ...]" increase between two snapshots.
aer_delta() {
  awk 'NR == FNR { c[$1] = $2; n[$1] = $3; f[$1] = $4; next }
    { if ($2 ~ /^[0-9]+$/ && c[$1] ~ /^[0-9]+$/) { d = $2 - c[$1]; dc += d; r++; if (d) w = w " " $1 ":cor+" d }
      if ($3 ~ /^[0-9]+$/ && n[$1] ~ /^[0-9]+$/) { d = $3 - n[$1]; dn += d; if (d) w = w " " $1 ":nonfatal+" d }
      if ($4 ~ /^[0-9]+$/ && f[$1] ~ /^[0-9]+$/) { d = $4 - f[$1]; df += d; if (d) w = w " " $1 ":fatal+" d } }
    END { printf "correctable=%d nonfatal=%d fatal=%d devices=%d%s", dc, dn, df, r, w }' "$1" "$2" 2>/dev/null
}

# kernel_trouble <rundir>: the lines that mean a reset, a fault or a PCIe error (from every kernel file collected).
kernel_trouble() {
  cat "$1"/kernel/dmesg-amdgpu-*.txt "$1"/kernel/dmesg-nvidia-*.txt "$1"/kernel/dmesg-pci-*.txt "$1"/kernel/journal-kernel-*.txt 2>/dev/null |
    grep -iE 'GPU reset|ring [a-z0-9_.]+ timeout|page fault|VM fault|\*ERROR\*|hung|device lost|AER: (Corrected|Uncorrected|Multiple|Non-?Fatal|Fatal)|PCIe Bus Error|severity=|IO_PAGE_FAULT|Unrecovered|Uncorrected|NVRM: Xid' | sort -u
}

step_kernel() {
  collect_kernel "$rundir" auto
  aer_snapshot "$rundir/kernel/aer-end.txt"
  [ ! -s "$rundir/kernel/aer-start.txt" ] || note "AER increase since the start: $(aer_delta "$rundir/kernel/aer-start.txt" "$rundir/kernel/aer-end.txt")"
  local n
  n=$(kernel_trouble "$rundir" | wc -l | tr -d ' ')
  note "$(grep -m1 '^\[auto\] dmesg:' "$rundir/kernel/README.txt")"
  note "kernel log read from: $(kernel_sources "$rundir")"
  note "trouble lines: $n$([ "$(kernel_sources "$rundir")" != none ] || echo ' (NOTHING READABLE: not a clean log)')"
  [ "$n" -eq 0 ] || { echo "kernel lines that look like trouble ($n):"; kernel_trouble "$rundir" | head -20 | cut -c1-240; }
  return 0
}

# ---- summary: the facts, the outcomes, the decision table ----------------------------------------------------------------------
# afr_outcome <label> <files...>: one block of key=value facts from the AFR lines of a run (see TWOCARD_RUNBOOK.md "summary.txt").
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
  : "$st"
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
  [ -n "$topo" ] && printf '  %-20s topology=%s b_exec=%s bda_replay_b=%s host_rung=%s icd_path=%s build_id=%s\n' "" "$(fv "$topo" topology)" "$(fv "$topo" b_exec)" \
    "$(fv "$topo" bda_replay_b)" "$(fv "$topo" host_rung)" "$(fv "$icd" icd_path)" "$(fv "$icd" build_id)"
  return 0
}

afr_steps="afr-both afr-owner-ab afr-owner-b afr-owner-a afr-present-both afr-present-owner afr-big-owner afr-big-both afr-extra afr-deferred-d2 afr-deferred-d0 afr-xfer afr-tp-dmabuf afr-tp-dmabuf-full afr-tp-hostptr afr-tp-hostptr-full afr-tp-memcpy afr-tp-memcpy-full afr-pq-app afr-pq-own"

write_outcomes() {  # write_outcomes <rundir>
  local r=$1 v d res
  echo
  echo "Mirror on the two cards (every MIRROR_TOPOLOGY must read the expected topology, b_exec=full and, on two cards, bda_replay_b=yes):"
  for v in vkcheck-mirror smoke-mirror smoke-mirror-win vkcube-mirror; do
    d=$r/$v
    [ -d "$d" ] || continue
    res=$(grep -hE ' MIRROR_TOPOLOGY ' "$d"/layer-*.log 2>/dev/null | head -1)
    printf '  %-20s %s\n' "$v" "${res:+topology=$(fv "$res" topology) b_exec=$(fv "$res" b_exec) bda_replay_b=$(fv "$res" bda_replay_b) host_rung=$(fv "$res" host_rung) vm_isolated=$(fv "$res" vm_isolated)}${res:-no MIRROR_TOPOLOGY}"
    # shellcheck disable=SC2046
    kit_premortem_lines "" $(kit_logs "$d")
    res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" 2>/dev/null | tail -1)
    [ -z "$res" ] || printf '  %-20s %s\n' "" "$res"
    res=$(grep -oE '^SMOKE scenario=[a-z_0-9]+ result=fail' "$d/stdout.txt" 2>/dev/null | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
    [ -z "$res" ] || printf '  %-20s failed: %s\n' "" "$res"
    grep -E '^SMOKE scenario=bda ' "$d/stdout.txt" 2>/dev/null | head -1 | cut -c1-200 | sed "s/^/  $(printf '%-20s' '') /"
  done
  if [ -s "$r/shadow/results.txt" ]; then
    echo
    echo "shadow write-back with B executing (mem_shadow, 3 backends x 5 modes; shadow_allocs must be > 0):"
    awk '{ r = ""; a = ""; for (i = 1; i <= NF; i++) { if ($i ~ /^result=/) r = $i; if ($i ~ /^shadow_allocs=/) a = $i } c[r]++; if (a == "shadow_allocs=0" || a == "shadow_allocs=-1") z++ }
      END { for (k in c) printf "  %s x%d\n", k, c[k]; printf "  shadow_allocs=0 or missing: %d\n", z + 0 }' "$r/shadow/results.txt"
    grep -v 'result=PASS' "$r/shadow/results.txt" | head -6 | cut -c1-200 | sed 's/^/  /'
  fi
  echo
  echo "AFR outcomes (counts are summed over the processes of a step, percentiles are the worst process; 'afr=off' with its reason is the first thing to read):"
  afr_outcome vkcheck-afr "$r"/vkcheck-afr/layer-vkcheck-*.log
  for v in $afr_steps; do afr_outcome "smoke-$v" "$r/smoke-$v"/layer-*.log; done
  afr_outcome vkcube-afr "$r"/vkcube-afr/layer-*.log
  echo
  echo "wdb_smoke results of the AFR steps (failed and skipped scenarios, then each distinct failure reason with its count):"
  for v in $afr_steps; do
    d=$r/smoke-$v
    [ -d "$d" ] || continue
    res=$(grep -E '^SMOKE_RESULT ' "$d/stdout.txt" 2>/dev/null | tail -1)
    printf '  %-20s %s\n' "$v" "${res:-no result}"
    res=$(grep -oE '^SMOKE scenario=[a-z_0-9]+ result=fail' "$d/stdout.txt" 2>/dev/null | sed 's/^SMOKE scenario=//; s/ result=fail//' | paste -sd, -)
    [ -n "$res" ] && printf '  %-20s failed: %s\n' "" "$res"
    grep -E '^SMOKE scenario=[a-z_0-9]+ result=skip' "$d/stdout.txt" 2>/dev/null | sed -E 's/^SMOKE scenario=([a-z_0-9]+) result=skip reason=("[^"]*"|[^ ]*).*/\1 \2/' \
      | sed "s/^/  $(printf '%-20s' '') skipped: /" | cut -c1-200
    grep -E '^SMOKE scenario=[a-z_0-9]+ result=fail' "$d/stdout.txt" 2>/dev/null | grep -oE 'reason=("[^"]*"|[^ ]*)' | cut -c1-160 | sort | uniq -c | sort -rn | head -3 \
      | sed "s/^ */  $(printf '%-20s' '') x/"
  done
  echo
  echo "Per-card utilisation and power during the probes and the AFR steps (busy = gpu_busy_percent; A drives the display, B only renders):"
  for v in "$r"/p2p_bench-mon "$r"/smoke-afr-*/util "$r"/vkcube-afr/util; do
    [ -s "$v/util-summary.txt" ] || continue
    echo "  ${v#"$r"/}"
    sed 's/^/    /' "$v/util-summary.txt"
  done
  echo
  echo "present_probe on card A (ruling 22: the layer's own present queue; no WDB layer; compositor latency not measured):"
  if [ -s "$r/present-probe/stdout.txt" ]; then
    grep -E '^PRESENT_PROBE_(VERDICT|VERDICT_REASON|SUMMARY)=' "$r/present-probe/stdout.txt" | cut -c1-2000 | sed 's/^/  /'
    v=$(sed -n 's/^PRESENT_PROBE_VERDICT=//p' "$r/present-probe/stdout.txt" | tail -1)
    echo "  => $(kit_probe_meaning "$v")"
  else
    echo "  [not run]"
  fi
  kit_wave2_outcomes "$r" 0
  echo
  echo "Transfer routes B -> A at 2560x1440 (p2p_bench; MB/s and milliseconds per frame):"
  if [ -s "$r/p2p-routes.txt" ]; then
    printf '  %-12s %-5s %-10s %8s %9s %10s\n' frame route placement GB/s MB/s ms/frame
    while read -r t m pl g mb ms _; do printf '  %-12s %-5s %-10s %8s %9s %10s\n' "$t" "$m" "$pl" "$g" "$mb" "$ms"; done < "$r/p2p-routes.txt"
  else
    echo "  (p2p_bench did not run or measured nothing)"
  fi
  return 0
}

# step_status <name>: the status of a step from the table of summary.txt ("-" when absent).
step_status() { awk -v n="$1" '$1 == n {print $2; found = 1} END {if (!found) print "-"}' "$summary" | head -1; }

# gate <label> <PASS|FAIL|WARN|INFO|NOT RUN> <detail>
gate() {
  local st=$2
  { [ "$mode" != rehearse ] && [ "$mode" != chaos ]; } || case $st in PASS | FAIL | WARN) st="r:$st" ;; esac
  printf '%-34s %-8s %s\n' "$1" "$st" "$3"
}

# Highest link seen under load for a role: "<GT/s> <width>" from links-loaded.txt, else "".
loaded_link() { awk -v r="$1" '$1 == r { if ($2 + 0 > m || (($2 + 0) == m && $3 + 0 > w)) { m = $2 + 0; w = $3 + 0 } } END { if (m > 0) print m, w }' "$rundir/links-loaded.txt" 2>/dev/null; }

# afr_gate <step label> <summary step name>: verified exact / routing result of an AFR step from its layer logs.
afr_fact() {  # afr_fact <smoke dir name> <key>  -> sum over the logs
  local f=()
  # shellcheck disable=SC2207
  f=($(find "$rundir/smoke-$1" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort))
  [ ${#f[@]} -gt 0 ] || { echo 0; return; }
  afr_sum "$2" "${f[@]}"
}
# fullsize_handover_text <smoke dir name>: the afr_fullsize process's handover p50/p99 first, then every other process of the step
# under its scenario's name ("afr_gpuload p50=... p99=..."); when the processes cannot be told apart, the worst process, said so.
fullsize_handover_text() {
  local d=$rundir/smoke-$1 map fs s f others=""
  map=$(kit_scen_logs "$d")
  fs=$(printf '%s\n' "$map" | awk '$1 == "afr_fullsize" {print $2; exit}')
  if [ -z "$fs" ]; then
    printf 'afr_fullsize process not identified (the logs do not match the scenarios one to one): worst process p50=%s us p99=%s us;' \
      "$(afr_fact_max "$1" handover_us_p50)" "$(afr_fact_max "$1" handover_us_p99)"
    return 0
  fi
  while read -r s f; do
    [ -n "$f" ] && [ "$f" != "$fs" ] || continue
    others="$others${others:+, }$s p50=$(afr_max handover_us_p50 "$f") p99=$(afr_max handover_us_p99 "$f")"
  done <<EOT
$map
EOT
  printf 'afr_fullsize (%s): p50=%s us p99=%s us;%s' "$(basename "$fs" .log | sed 's/^layer-//')" "$(afr_max handover_us_p50 "$fs")" \
    "$(afr_max handover_us_p99 "$fs")" "${others:+ other processes of the step, not judged (B renders its own frame first): $others us;}"
}
afr_fact_max() {
  local f=()
  # shellcheck disable=SC2207
  f=($(find "$rundir/smoke-$1" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort))
  [ ${#f[@]} -gt 0 ] || { echo 0; return; }
  afr_max "$2" "${f[@]}"
}

# worst <step>...: FAIL when any of the steps failed or timed out, NOT RUN when none of them ran (skipped, interrupted, absent),
# WARN when some ran and some did not, else PASS.
worst() {
  local bad=0 nr=0 ok=0 st
  for st; do
    case $(step_status "$st") in
      ok) ok=$((ok + 1)) ;;
      SKIPPED | - | INTERRUPTED) nr=$((nr + 1)) ;;
      *) bad=1 ;;
    esac
  done
  if [ "$bad" -eq 1 ]; then echo FAIL; elif [ "$ok" -eq 0 ]; then echo "NOT RUN"; elif [ "$nr" -gt 0 ]; then echo WARN; else echo PASS; fi
}

# died <step>: true when the step timed out, failed, or was running when the machine hung or rebooted (CRASHED, see mark_crashed), so
# a missing fact means "it broke", not "it was not attempted".
died() { case $(step_status "$1") in TIMEOUT | FAIL | FAILED | CRASHED) return 0 ;; esac; return 1; }

# afr_alive_verdict: "<PASS|FAIL|NOT RUN>|<detail>" of the first check: vkcheck_afr and afr_alive ok (TwoCard, b_exec=full, AFR on),
# and B really owned presented frames (frames_b > 0, handovers > 0). Nothing about replay, links or speed.
afr_alive_verdict() {
  local a b fb hd s
  a=$(step_status vkcheck_afr); b=$(step_status afr_alive)
  fb=$(afr_fact afr-alive frames_b); hd=$(afr_fact afr-alive handovers)
  if ! has_two; then s="NOT RUN"
  elif [ "$a" = ok ] && [ "$b" = ok ] && [ "$fb" -gt 0 ] && [ "$hd" -gt 0 ]; then s=PASS
  elif died vkcheck_afr || died afr_alive; then s=FAIL
  elif [ "$b" = ok ] && [ "$mode" = chaos ] && [ -n "$(getfact chaos_degrade_afr_alive)" ]; then s=WARN
  elif [ "$b" = ok ]; then s=FAIL
  else s="NOT RUN"
  fi
  echo "$s|vkcheck_afr=$a afr_alive=$b frames_b=$fb handovers=$hd; $(getfact topology_afr_alive)"
}
afr_alive_line() {
  local v w
  v=$(afr_alive_verdict)
  case ${v%%|*} in PASS) w=ALIVE ;; WARN) w="B DEGRADED before it owned a frame (known limit of this pair: $(getfact chaos_degrade_afr_alive))" ;; FAIL) w="NOT ALIVE" ;; *) w="NOT RUN" ;; esac
  [ "$mode" != rehearse ] || w="$w (REHEARSAL on one card: proves nothing about two cards)"
  [ "$mode" != chaos ] || w="$w (REHEARSAL ON A MISMATCHED PAIR: proves nothing about two identical cards)"
  echo "AFR ON TWO CARDS (first check): $w -- ${v#*|}"
}

# Steps whose work crosses the cards (the probes that move data between them, every layer step with A and B): the kit copies the
# kernel log before each and follows it to disk during it. is_peer_dma: the one step that does real VRAM-to-VRAM peer DMA.
is_cross_card() {
  case $mode in dual | rehearse | chaos) ;; *) return 1 ;; esac
  case $1 in probe_bda | probe_hostshare | probe_p2p | vkcheck_* | afr_alive | smoke_* | shadow | vkcube_*) return 0 ;; esac
  return 1
}
is_peer_dma() { [ "$1" = probe_p2p ]; }
# power_link <role>: "runtime_status=<s> power_state=<D> slot_link=<GT/s>x<w>" of card A or B now (sysfs, no root, does not wake it).
power_link() {
  local ep=$gpu_a sl cs cw
  [ "$1" = A ] || ep=$gpu_b
  sl=$(getfact "card_$1_slot_bdf"); [ -n "$sl" ] || sl=$ep
  read -r cs cw _ _ <<EOT
$(link_of "$sys/bus/pci/devices/$sl")
EOT
  echo "runtime_status=$(rd "$sys/bus/pci/devices/$ep/power/runtime_status") power_state=$(rd "$sys/bus/pci/devices/$ep/power_state") slot_link=${cs:-?}x${cw:-?}"
}

# kernel_follow_start <rundir> <step>: the kernel log written to kernel/live-<step>.txt while the step runs (journalctl -k -f, else
# dmesg -w when readable), synced every 2 s so a hard hang leaves most of it on disk. Prints the pids for kernel_follow_stop.
kernel_follow_start() {
  local kf=$1/kernel/live-$2.txt p1="" p2=""
  mkdir -p "$1/kernel"
  if command -v journalctl >/dev/null 2>&1; then
    journalctl -k -f -n 0 --no-pager -o short-iso-precise > "$kf" 2>/dev/null < /dev/null &
    p1=$!
  else
    dmesg --time-format iso -w > "$kf" 2>/dev/null < /dev/null &
    p1=$!
  fi
  ( while kill -0 "$p1" 2>/dev/null; do sleep 2; sync "$kf" 2>/dev/null; done ) > /dev/null 2>&1 < /dev/null &
  p2=$!
  echo "$p1 $p2"
}
kernel_follow_stop() { kill "$@" 2>/dev/null; wait "$@" 2>/dev/null; return 0; }

# mark_crashed <rundir>: a step that was still running when the kit stopped (.running is written before each step and removed after
# it). The machine rebooted when the boot id changed: the step gets a CRASHED row (a FAIL in every gate) and the kernel log of the
# crashed boot is collected (journalctl -b -1, only when the journal is persistent). Used by --finish and --resume.
mark_crashed() {
  local r=$1 rf=$1/.running nm st bid now why d
  [ -f "$rf" ] || return 0
  nm=$(sed -n 's/^step=//p' "$rf"); st=$(sed -n 's/^start=//p' "$rf"); bid=$(sed -n 's/^boot_id=//p' "$rf")
  now=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
  d=$r/kernel; mkdir -p "$d"
  if [ -n "$bid" ] && [ -n "$now" ] && [ "$bid" != "$now" ]; then
    why="the machine hung or rebooted during this step (boot id changed)"
    if command -v journalctl >/dev/null 2>&1; then
      timeout 60 journalctl -k -b -1 --no-pager -o short-iso-precise ${st:+--since "@$st"} > "$d/journal-kernel-prevboot.txt" 2> "$d/journal-kernel-prevboot.err"
      echo "[prevboot] journalctl -k -b -1 since the start of $nm: $(wc -l < "$d/journal-kernel-prevboot.txt" | tr -d ' ') lines; persistent journal: $([ -d /var/log/journal ] && echo yes || echo 'NO (/var/log/journal missing: the crashed boot is lost; sudo mkdir -p /var/log/journal before the next run)')" >> "$d/README.txt"
    fi
  else
    why="the kit stopped during this step (killed, or the step hung; same boot)"
  fi
  if [ "$(step_status "$nm")" = - ]; then
    printf '%-24s %-8s %-5s %-6s %s\n' "$nm" CRASHED 255 "$(($(date +%s) - ${st:-$(date +%s)}))" "$why; kernel/live-$nm.txt and kernel/*pre-$nm* hold the kernel log up to it" >> "$r/summary.txt"
  fi
  echo "CRASHED: step $nm: $why"
  rm -f "$rf"
}

has_two() { [ "$mode" = dual ] || [ "$mode" = rehearse ] || [ "$mode" = chaos ]; }

# ---- The decision table of a rehearsal on a mismatched pair (mode chaos): its own gates, a second column set -----------------------
# One row per two-card gate. Result: r:PASS / r:WARN / r:FAIL (exercised on this pair; "r:" says it is a rehearsal), NOT RUN, SKIPPED
# (does not make sense on this pair: the reason is in the row), UNAVAILABLE (this pair cannot do it). kit_report.py counts the rows that
# are r:* as "exercised"; the verdict is never PASS. Then the second column set: what the same gate needs on two identical cards.
chaos_rows=0 chaos_exercised=0
chaos_gate() {  # chaos_gate <gate> <result> <detail>
  chaos_rows=$((chaos_rows + 1))
  case $2 in PASS | WARN | FAIL) chaos_exercised=$((chaos_exercised + 1)) ;; esac
  gate "$1" "$2" "$3"
}
# chaos_steps_gate <worst-of result> ...: PASS only when every step ran; "UNAVAILABLE" when every step skipped with "unavailable on this pair".
chaos_unavailable() {  # chaos_unavailable <step>...: true when each step is SKIPPED because the pair cannot do it
  local st
  for st; do
    [ "$(step_status "$st")" = SKIPPED ] || return 1
    grep -q 'unavailable on this pair' "$rundir/step-$st.log" 2>/dev/null || return 1
  done
  return 0
}
decision_table_chaos() {
  local s v n d rung rs ok=0 un=0 bad=0 pd fb hd live ed
  echo "=== Decision table ($(date -u +%Y-%m-%dT%H:%M:%SZ), kit $version, mode $mode) ==="
  pd=$(getfact chaos_pair_driver)
  echo "REHEARSAL ON A MISMATCHED PAIR: A $gpu_a ($(getfact chaos_a_driver)), B $gpu_b ($(getfact chaos_b_driver)), pair_driver=${pd:--}, chaos exec on: nothing below says anything about two identical cards."
  if [ -n "${chaos_off:-}" ] || grep -q '^chaos_mode: SKIPPED' "$summary" 2>/dev/null; then
    echo "CHAOS MODE SKIPPED: $(sed -n 's/^chaos_mode: SKIPPED (\(.*\))$/\1/p' "$summary" | head -1)"
  fi
  chaos_rows=0 chaos_exercised=0
  printf '%-34s %-11s %s\n' gate result detail
  s=$(afr_alive_verdict)
  chaos_gate "AFR alive on the pair (first)" "${s%%|*}" "${s#*|}"
  # rungs 1-6: the ladder (run_chaos.sh, step chaos_ladder)
  s=$(chaos_ladder_gate c1_bringup)
  chaos_gate "pair brought up (rung 1)" "$s" "chaos_ladder c1_bringup=$(chaos_ladder_verdict c1_bringup) c1_no_b=$(chaos_ladder_verdict c1_no_b)"
  s=$(chaos_ladder_gate c2_mirror c3_memory c4_present)
  chaos_gate "mirror on the pair (rungs 2-4)" "$s" "chaos_ladder c2_mirror=$(chaos_ladder_verdict c2_mirror) c3_memory=$(chaos_ladder_verdict c3_memory) c4_present=$(chaos_ladder_verdict c4_present)"
  s=$(chaos_ladder_gate c5_afr_both)
  case $s in PASS) case $(worst smoke_afr_present_both) in FAIL) s=FAIL ;; esac ;; esac
  chaos_gate "AFR exec=both, tolerant verify" "$s" "chaos_ladder c5_afr_both=$(chaos_ladder_verdict c5_afr_both) (ab, aaab, verified; tolerance auto = 2; a flat frame must be exact); present=$(step_status smoke_afr_present_both)"
  s=$(chaos_ladder_gate c6_afr_owner)
  case $s in PASS) case $(worst smoke_afr_present_owner vkcube_afr) in FAIL) s=FAIL ;; esac ;; esac
  chaos_gate "AFR exec=owner ab, aaab" "$s" "chaos_ladder c6_afr_owner=$(chaos_ladder_verdict c6_afr_owner); present=$(step_status smoke_afr_present_owner) vkcube=$(step_status vkcube_afr)"
  s=$(chaos_ladder_gate c6_afr_owner)
  chaos_gate "one full-size handover" "$s" "chaos_ladder c6_afr_owner=$(chaos_ladder_verdict c6_afr_owner) (afr_fullsize 2560x1440 is part of it; no speed is claimed)"
  # transport: as the layer chooses it (the ab / aaab steps above), and each rung forced
  for rung in dmabuf hostptr memcpy; do
    rs=$(step_status smoke_afr_tp_$rung)
    case $rs in ok) ok=$((ok + 1)) ;; SKIPPED) if chaos_unavailable "smoke_afr_tp_$rung"; then un=$((un + 1)); fi ;; -) ;; *) bad=1 ;; esac
  done
  if [ "$bad" -eq 1 ]; then s=FAIL
  elif [ "$ok" -gt 0 ] && [ "$un" -gt 0 ]; then s=WARN
  elif [ "$ok" -gt 0 ]; then s=PASS
  elif [ "$un" -gt 0 ]; then s=UNAVAILABLE
  else s="NOT RUN"; fi
  d=""
  for rung in dmabuf hostptr memcpy; do
    rs=$(step_status smoke_afr_tp_$rung)
    if chaos_unavailable "smoke_afr_tp_$rung"; then rs="unavailable on this pair"; fi
    d="$d $rung=$rs"
  done
  # The live rung is read from the first step that ran and wrote an AFR_STATS line: afr-both (a --chaos-pair run skips it: the ladder
  # owns it), else vkcheck-afr, else smoke-afr-alive.
  live=""
  for rs in smoke-afr-both vkcheck-afr smoke-afr-alive; do
    v=$(kit_kstr transport $(kit_logs "$rundir/$rs") 2>/dev/null)
    case $v in "" | -) ;; *) live="$v in $rs"; break ;; esac
  done
  chaos_gate "transport, each rung forced" "$s" "$d; live rung (chosen): ${live:-not read (no step wrote an AFR_STATS line with it)}"
  # B degrading
  fb=$(grep -h '^chaos_degrade_' "$rundir/facts.txt" 2>/dev/null | sort -u | tr '\n' ' ')
  if [ -n "$fb" ]; then chaos_gate "B degrade recorded (known limits)" WARN "B degraded for a known limit of this pair: $fb(not a FAIL: B is slow, small, and another kind of GPU)"
  elif [ "$(step_status afr_alive)" = ok ] || [ "$(step_status chaos_ladder)" = ok ]; then
    ed=$(getfact chaos_ladder_expected_degrades_c2_mirror)
    if [ -n "$ed" ]; then
      chaos_gate "B degrade recorded (known limits)" PASS "B degraded $ed time(s) in the ladder's c2_mirror with the one documented reason (chaos_shared_queue_wait: the timeline scenario's cross-queue wait on a shared B queue, expected) and nowhere else in the steps that ran"
    else
      chaos_gate "B degrade recorded (known limits)" PASS "B never degraded in the steps that ran"
    fi
  else chaos_gate "B degrade recorded (known limits)" "NOT RUN" "no layer step ran"; fi
  # rung 7
  if [ "$pd" = same ]; then
    s=$(chaos_ladder_gate c7_bda)
    chaos_gate "address replay (rung 7)" "$s" "same-driver pair: chaos_ladder c7_bda=$(chaos_ladder_verdict c7_bda)"
  else
    chaos_gate "address replay (rung 7)" SKIPPED "cross-driver pair ($(getfact chaos_a_driver) / $(getfact chaos_b_driver)): A's addresses are never replayed on B (b_exec=record_only chaos_bda_unreplayed); judged on identical cards"
  fi
  chaos_gate "speed-up and handover timing" SKIPPED "an integrated B is far slower than A: no speed-up, fps or handover-time claim is made from this run"
  chaos_gate "cards on CPU lanes, B's slot link" SKIPPED "B is the CPU's integrated GPU, not a card in a slot: the link-speed and P2P gates are judged on identical cards"
  # kernel
  if [ ! -f "$rundir/kernel/README.txt" ]; then chaos_gate "kernel log clean" "NOT RUN" "kernel step $(step_status kernel)"
  else
    n=$(kernel_trouble "$rundir" | wc -l | tr -d ' ')
    s=PASS; [ "$n" -eq 0 ] || s=FAIL
    chaos_gate "kernel log clean" "$s" "$n trouble line(s) (reset, fault, AER, IO page fault, Xid)"
  fi
  echo
  echo "On two identical cards (the second column set: what each gate above needs at the weekend):"
  printf '%-34s %s\n' gate "on identical cards"
  printf '%-34s %s\n' "AFR alive on the pair (first)" "same check, no tolerance needed; ALIVE means PASS"
  printf '%-34s %s\n' "pair brought up (rung 1)" "topology=TwoCard, b_exec=full, bda_replay_b=yes, hetero=0"
  printf '%-34s %s\n' "mirror on the pair (rungs 2-4)" "run_stage3.sh (no flag): smoke_mirror incl. bda, windowed bda, vkcube; PASS"
  printf '%-34s %s\n' "AFR exec=both, tolerant verify" "verification is EXACT (tolerance 0): any mismatch is FAIL; also the full-size exec=both step"
  printf '%-34s %s\n' "AFR exec=owner ab, aaab" "patterns ab, b, a at window size; frames_b and handovers > 0"
  printf '%-34s %s\n' "one full-size handover" "handover time at full size: p99 under 8300 us; the surface must be 2560x1440"
  printf '%-34s %s\n' "transport, each rung forced" "each rung ok (dmabuf, hostptr, memcpy), with megabytes per second at full size"
  printf '%-34s %s\n' "B degrade recorded (known limits)" "any B degrade is a FAIL"
  printf '%-34s %s\n' "address replay (rung 7)" "bda_probe pass and bda_replay_b=yes on the layer's topology line"
  printf '%-34s %s\n' "speed-up and handover timing" "the speed-up gates of the decision table (transfer route and speed, handover time)"
  printf '%-34s %s\n' "cards on CPU lanes, B's slot link" "both slots Gen5 x8 and B's slot P2P or >= x8 (DESIGN gate)"
  printf '%-34s %s\n' "kernel log clean" "same"
  echo "chaos gates exercised: $chaos_exercised of $chaos_rows"
}

decision_table() {
  local s s2 v a b la lb bw ms8 ms16 line p50 p99 hf n tn c8 c16 ceil
  if [ "$mode" = chaos ]; then decision_table_chaos; return; fi
  echo "=== Decision table ($(date -u +%Y-%m-%dT%H:%M:%SZ), kit $version, mode $mode) ==="
  if [ "$mode" = rehearse ]; then
    echo "REHEARSAL on one card (A and B are the same card): nothing below says anything about two cards; PASS means the kit's commands and parsing worked."
  elif [ "$mode" != dual ]; then
    echo "Not a two-card run (mode $mode): every gate below is NOT RUN."
  fi
  printf '%-34s %-8s %s\n' gate result detail
  # 0 the first check: is AFR alive on two cards (vkcheck_afr, afr_alive). Its own gate: no probe, replay or link result enters it.
  s=$(afr_alive_verdict)
  gate "AFR alive on two cards (first)" "${s%%|*}" "${s#*|}"
  # 1 links
  a=$(getfact card_A_lanes); b=$(getfact card_B_lanes)
  la=$(loaded_link A); lb=$(loaded_link B)
  if [ "$mode" != dual ]; then gate "cards on CPU lanes, Gen5 x8" "NOT RUN" "needs two cards"
  else
    s=PASS
    { [ "$a" = cpu ] && [ "$b" = cpu ]; } || s=FAIL
    if [ -n "$la" ] && [ -n "$lb" ]; then
      awk -v la="$la" -v lb="$lb" 'BEGIN { split(la, x, " "); split(lb, y, " "); exit !(x[1] >= 32 && x[2] >= 8 && y[1] >= 32 && y[2] >= 8) }' || s=FAIL
    else
      [ "$s" = FAIL ] || s=WARN
    fi
    gate "cards on CPU lanes, Gen5 x8" "$s" "slot links (the port above the card): A: lanes=$a loaded=${la:-not sampled} (idle $(getfact card_A_link_idle)); B: lanes=$b loaded=${lb:-not sampled} (idle $(getfact card_B_link_idle)); ReBAR A=$(getfact card_A_rebar_mib) B=$(getfact card_B_rebar_mib) MiB"
  fi
  # 2 DESIGN gate: B's slot gives P2P or >= x8
  v=$(getfact p2p_verdict)
  if [ "$mode" = dual ] && [ -z "$v" ] && died probe_p2p; then gate "B's slot: P2P or >= x8 (DESIGN)" FAIL "p2p_bench $(step_status probe_p2p) before a verdict (a hang on a cross-card DMA is a result)"
  elif [ "$mode" != dual ] || [ "$(step_status probe_p2p)" = SKIPPED ] || [ -z "$v" ]; then gate "B's slot: P2P or >= x8 (DESIGN)" "NOT RUN" "p2p_bench $(step_status probe_p2p)"
  else
    s=FAIL
    bw=${lb##* }
    if [ "$v" = p2p ] || { [ -n "$bw" ] && [ "$bw" -ge 8 ]; }; then s=PASS; fi
    gate "B's slot: P2P or >= x8 (DESIGN)" "$s" "p2p verdict=$v; B slot link under load ${lb:-not sampled}"
  fi
  # 3 transfer route and speed
  if [ "$mode" = rehearse ]; then gate "transfer route and speed" INFO "same-device numbers (no PCIe hop): $(getfact p2p_verdict)"
  elif [ "$mode" = dual ] && [ -z "$v" ] && died probe_p2p; then gate "transfer route and speed" FAIL "p2p_bench $(step_status probe_p2p) before a verdict"
  elif [ "$mode" != dual ] || [ -z "$v" ]; then gate "transfer route and speed" "NOT RUN" "p2p_bench $(step_status probe_p2p)"
  else
    ms8=$(awk -v p="$(getfact p2p_rgba8_best_path)" '$1 == "rgba8" && $2 == p {printf "%s MB/s, %s ms/frame", $5, $6}' "$rundir/p2p-routes.txt" 2>/dev/null)
    ms16=$(awk -v p="$(getfact p2p_rgba16f_best_path)" '$1 == "rgba16f" && $2 == p {printf "%s MB/s, %s ms/frame", $5, $6}' "$rundir/p2p-routes.txt" 2>/dev/null)
    case $v in p2p | sysmem_bounce) s=PASS ;; unknown_placement) s=WARN ;; *) s=FAIL ;; esac
    # The route the LAYER uses, not the benchmark's best: the AFR transport exports host-visible, non-device-local memory (B's
    # cached GTT on RADV; xfer_logic.h pick_export_type), so every rung is B writing system memory and A reading it: p2p_bench's
    # route c. Its cost is route c's time; the best P2P route is only what the bus could do.
    line=$(grep -h ' AFR_XFER dev=' "$rundir"/vkcheck-afr/layer-*.log 2>/dev/null | head -1)
    c8=$(awk '$1 == "rgba8" && $2 == "c" {printf "%s MB/s, %s ms/frame", $5, $6}' "$rundir/p2p-routes.txt" 2>/dev/null)
    c16=$(awk '$1 == "rgba16f" && $2 == "c" {printf "%s MB/s, %s ms/frame", $5, $6}' "$rundir/p2p-routes.txt" 2>/dev/null)
    ceil=$(awk '$1 == "rgba8" && $2 == "c" && $6 > 0 {printf "%.0f", 1000 / $6}' "$rundir/p2p-routes.txt" 2>/dev/null)
    gate "transfer route and speed" "$s" "$v; LAYER route: c (system-memory bounce; AFR_XFER rung=$(fv "$line" rung) export_mem=$(fv "$line" export_mem)): rgba8 ${c8:-route c not measured}; rgba16f ${c16:-route c not measured}; fps ceiling from route c rgba8 ${ceil:--}; measured handover p50 (bucket edge) at full size $(afr_fact_max afr-big-owner handover_us_p50) us; available, NOT used by the layer: best route rgba8=$(getfact p2p_rgba8_best_path) ($ms8), rgba16f=$(getfact p2p_rgba16f_best_path) ($ms16); B reads A's host memory (not the handover direction) $(getfact hostshare_gbps) GB/s"
  fi
  # 4 address replay across cards
  s2=$(getfact bda_probe_verdict)
  if [ "$mode" = dual ] && [ -z "$s2" ] && died probe_bda; then gate "address replay across cards" FAIL "bda_probe $(step_status probe_bda) before a verdict"
  elif [ "$mode" != dual ] || [ -z "$s2" ]; then gate "address replay across cards" "NOT RUN" "bda_probe $(step_status probe_bda)"
  else
    s=FAIL; [ "$s2" = pass ] && s=PASS
    tn=$(getfact topology_vkcheck_mirror)
    case $tn in *bda_replay_b=yes*) ;; *) [ "$s" != PASS ] || s=WARN ;; esac
    gate "address replay across cards" "$s" "bda_probe=$s2; hostshare replay=$(getfact hostshare_replay); layer: ${tn:-no topology line}"
  fi
  # 5 mirror on two cards
  if ! has_two; then gate "mirror on two cards (incl. bda)" "NOT RUN" "needs two cards"
  else
    s=$(worst vkcheck_mirror smoke_mirror smoke_mirror_win vkcube_mirror)
    gate "mirror on two cards (incl. bda)" "$s" "vkcheck=$(step_status vkcheck_mirror) smoke(all, bda in it)=$(step_status smoke_mirror) windowed bda,present=$(step_status smoke_mirror_win) vkcube=$(step_status vkcube_mirror); $(getfact topology_smoke_mirror)"
  fi
  # 6 shadow path exact
  if ! has_two; then gate "shadow path exact (B executing)" "NOT RUN" "needs two cards"
  elif [ -z "$(getfact shadow_failed)" ] && died shadow; then gate "shadow path exact (B executing)" FAIL "shadow $(step_status shadow) before its result line"
  elif [ -z "$(getfact shadow_failed)" ]; then gate "shadow path exact (B executing)" "NOT RUN" "shadow $(step_status shadow)"
  else
    s=PASS
    case $(getfact shadow_failed) in 0/*) ;; *) s=FAIL ;; esac
    [ "$(getfact shadow_zero_allocs)" = 0 ] || s=FAIL
    gate "shadow path exact (B executing)" "$s" "failed $(getfact shadow_failed) runs; runs with shadow_allocs=0: $(getfact shadow_zero_allocs); host rung of the layer: $(getfact topology_shadow)"
  fi
  # 7 AFR verified exact
  if ! has_two; then gate "AFR verified exact (exec=both)" "NOT RUN" "needs two cards"
  else
    s=$(worst smoke_afr_both smoke_afr_present_both smoke_afr_big_both)
    if [ "$s" = PASS ] || [ "$s" = WARN ]; then
      { [ "$(afr_fact afr-both verify_ok)" -gt 0 ] && [ "$(afr_fact afr-both verify_mismatch)" -eq 0 ]; } || s=FAIL
    fi
    gate "AFR verified exact (exec=both)" "$s" "afr_*: verify_ok=$(afr_fact afr-both verify_ok) mismatch=$(afr_fact afr-both verify_mismatch); present: ok=$(afr_fact afr-present-both verify_ok) mismatch=$(afr_fact afr-present-both verify_mismatch); full-size: $(step_status smoke_afr_big_both)"
  fi
  # 8 AFR routing
  if ! has_two; then gate "AFR exec=owner ab, b, a" "NOT RUN" "needs two cards"
  else
    s=$(worst smoke_afr_owner_ab smoke_afr_owner_b smoke_afr_owner_a smoke_afr_present_owner vkcube_afr)
    gate "AFR exec=owner ab, b, a" "$s" "ab=$(step_status smoke_afr_owner_ab) b=$(step_status smoke_afr_owner_b) a=$(step_status smoke_afr_owner_a) present=$(step_status smoke_afr_present_owner) vkcube=$(step_status vkcube_afr); frames_b ab=$(afr_fact afr-owner-ab frames_b) b=$(afr_fact afr-owner-b frames_b); replay (not judged here): $(getfact topology_vkcheck_afr)"
  fi
  # 9 handover time at full size
  if ! has_two; then gate "handover time at full size" "NOT RUN" "needs two cards"
  else
    n=afr-big-owner
    line=$(grep -m1 '^SMOKE_EXTENT .* MISMATCH' "$rundir/smoke-$n/stdout.txt" 2>/dev/null)
    v=$(grep -m1 '^AFR_FULLSIZE ' "$rundir/smoke-$n/stdout.txt" 2>/dev/null)
    v="surface $(fv "$v" extent), $(awk -v b="$(field "$v" bytes_per_frame)" 'BEGIN { if (b > 0) printf "%.1f MB/frame", b / 1048576; else printf "no AFR_FULLSIZE line" }')"
    if [ -n "$line" ]; then
      gate "handover time at full size" FAIL "VOID: the surface was not full size (asked $(fv "$line" requested), got $(fv "$line" surface)): the figures are for a smaller frame; window_check=$(step_status window_check)"
    elif [ "$(step_status smoke_afr_big_owner)" = ok ] && [ "$(step_status window_check)" != ok ] && [ "$(step_status window_check)" != SKIPPED ]; then
      gate "handover time at full size" WARN "window_check $(step_status window_check): the size of the full-size surface is not confirmed; $v; $(fullsize_handover_text "$n")"
    elif [ "$(step_status smoke_afr_big_owner)" = ok ]; then
      # The afr_fullsize process alone (the step also runs afr_gpuload and afr_gamelike, whose handover waits for B's own long
      # frame): its p99 against the rule of thumb. The other processes are printed under their names, not judged here.
      fs=$(kit_scen_log "$rundir/smoke-$n" afr_fullsize)
      hf=$(afr_fact $n handover_fail)
      if [ -n "$fs" ]; then
        p50=$(afr_max handover_us_p50 "$fs"); p99=$(afr_max handover_us_p99 "$fs")
        s=PASS; [ "$p99" -lt 8300 ] || s=WARN
      else
        p50=$(afr_fact_max $n handover_us_p50); p99=$(afr_fact_max $n handover_us_p99)
        s=WARN
      fi
      [ "$hf" -eq 0 ] || s=FAIL
      if [ "${sel_kwin_ok:-unknown}" = no ] && [ "$s" = PASS ]; then s=WARN; v="COMPOSITOR NOT ON A (boot_vga ${sel_boot_vga:--}): frames cross an extra GPU; $v"; fi
      gate "handover time at full size" "$s" "$v; $(fullsize_handover_text "$n") handover_fail=$hf (a 60 fps frame is 16667 us; the kit's rule of thumb: afr_fullsize p99 under 8300 us)"
    else
      p50=$(afr_fact_max afr-owner-b handover_us_p50); p99=$(afr_fact_max afr-owner-b handover_us_p99)
      s="NOT RUN"; ! died smoke_afr_big_owner || s=FAIL
      gate "handover time at full size" "$s" "full-size scenario: $(step_status smoke_afr_big_owner); window-size pattern b only: p50=${p50} us p99=${p99} us"
    fi
  fi
  # 10 kernel log
  if [ ! -f "$rundir/kernel/README.txt" ]; then gate "kernel log clean" "NOT RUN" "kernel step $(step_status kernel)"
  else
    n=$(kernel_trouble "$rundir" | wc -l | tr -d ' ')
    s=PASS
    # PASS needs one readable source: a dmesg that is not permitted AND no readable journal window make "0 trouble lines" mean nothing
    src=$(kernel_sources "$rundir")
    [ "$src" != none ] || s=WARN
    [ "$n" -eq 0 ] || s=FAIL
    v=""
    if [ -s "$rundir/kernel/aer-start.txt" ] && [ -s "$rundir/kernel/aer-end.txt" ]; then
      v=$(aer_delta "$rundir/kernel/aer-start.txt" "$rundir/kernel/aer-end.txt")
      case $v in *" nonfatal=0 fatal=0 "*) ;; *) s=FAIL ;; esac
      case $v in "correctable=0 "*) ;; *) [ "$s" != PASS ] || s=WARN ;; esac
      case $v in *" devices=0"*) v="$v (no AER counters readable)" ;; esac
    fi
    if [ "$src" = none ]; then src="none readable (dmesg not permitted, no readable journal window): 0 trouble lines means NOT READ, not clean"; fi
    gate "kernel log clean" "$s" "$n trouble line(s) (reset, fault, AER, IO page fault) in the kernel log read from: $src; AER counter increase: ${v:-not sampled}"
  fi
  # 12 card B's runtime power management: reported, not judged (B without a display may runtime-suspend between and inside steps)
  if [ "$mode" = dual ]; then
    v=$(getfact card_B_runpm_control)
    s=INFO
    if [ "$v" = auto ] && ! grep -q 'amdgpu.runpm=0' /proc/cmdline 2>/dev/null; then s=WARN; fi
    gate "card B runtime PM (BACO)" "$s" "B power/control=${v:-unreadable} runtime_status at inventory=$(getfact card_B_runtime_status) power_state=$(getfact card_B_power_state); $([ "$s" = WARN ] && echo 'B may suspend when idle: step starts and the first handovers include its resume; ')B's link during the full-size step: $(getfact link_dist_afr-big-owner_B)"
  fi
  # 11 both cards worked
  if ! has_two; then gate "both cards busy during AFR" "NOT RUN" "needs two cards"
  else
    la=$(getfact util_afr-owner-b_A); lb=$(getfact util_afr-owner-b_B)
    gate "both cards busy during AFR" INFO "pattern b (every frame rendered on B): A: ${la:-no sample}; B: ${lb:-no sample}"
  fi
}

# ---- Manual steps -----------------------------------------------------------------------------------------------------------
manual_steps() {
  local prime="" r=$1 mh="MANGOHUD=1 MANGOHUD_CONFIGFILE=$bin/MangoHud-wdb.conf" ab_env x
  case $mode in dual) ab_env="WDB_GPU_A=$gpu_a WDB_GPU_B=$gpu_b " ;; chaos) ab_env="WDB_TEST_CHAOS=1 WDB_GPU_A=$gpu_a WDB_GPU_B=$gpu_b " ;; *) ab_env="${gpu_a:+WDB_GPU_A=$gpu_a }" ;; esac
  [ -z "$gpu_a" ] || prime="DRI_PRIME=pci-$(printf '%s' "$gpu_a" | tr ':.' '__') "
  bd() { echo "MANGOHUD_CONFIG=read_cfg,output_folder=$r/$1,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=$r/$1 VKD3D_DEBUG=warn"; }
  x="WDB_ENABLE=1 ${ab_env}WDB_PROCESS=Darktide.exe AMD_VULKAN_ICD=RADV"
  cat <<EOT
================================================================================
NEXT: Darktide on the two cards (Steam app id $APPID). Full text: TWOCARD_RUNBOOK.md section 3.
$([ "$mode" = dual ] || echo "(This run was not a two-card run, mode $mode: the lines below are printed for the day, do not play them now.)")
Close everything else, one session at a time, each with its own log directory under
  $r
For each run: 1) in a terminal, before the game:   $bin/gpu_log.sh $r/<run directory>   (Ctrl-C after quitting the game)
              2) Steam > Darktide > Properties > General > Launch Options (one line)
              3) the Mourningstar hub for 2 minutes, then ONE Psykhanium session of 3 minutes on the same route every time
              4) quit, Ctrl-C gpu_log.sh, write what you saw into $r/<run directory>/notes.txt
Do not change any other video setting between runs; write the settings you used into settings.txt in the run directory.

G0  baseline, no layer ($r/g0-baseline). DRI_PRIME pins the game to card A (Mesa's device selection; with two identical cards it would
    otherwise pick either). Check afterwards that gpu_sysfs.csv shows A busy and B idle:
${prime}$mh $(bd g0-baseline) %command%

G1  mirror on both cards ($r/g1-mirror):
$x WDB_MODE=mirror WDB_HUD=compact WDB_RECON=1 WDB_VERIFY=1 WDB_AFR_REPORT=1 WDB_LOG_DIR=$r/g1-mirror $mh $(bd g1-mirror) %command%

G2  AFR, both devices executing, with verification ($r/g2-afr-both):  expect about the speed of G0 or a little less (no speed-up)
$x WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_PATTERN=ab WDB_AFR_VERIFY=1 WDB_LOG_DIR=$r/g2-afr-both $mh $(bd g2-afr-both) %command%

G3  AFR, exec=owner, temporal anti-aliasing and upscaling OFF ($r/g3-afr-owner-aa-off):
    In the game's video options: anti-aliasing None (or FXAA, which keeps no history), upscaling / super resolution OFF.
$x WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_REPORT=1 WDB_LOG_DIR=$r/g3-afr-owner-aa-off $mh $(bd g3-afr-owner-aa-off) %command%

G4  AFR, exec=owner, temporal anti-aliasing and upscaling ON ($r/g4-afr-owner-aa-on):
    The same line as G3 apart from the log directory; in the video options: TAA on, upscaling on (whichever the game offers for this card).
    The layer's default WDB_AFR_DEPSYNC=auto (ruling 54) copies the history images to the card that renders the next frame: expect
    no ghosting, and a lower frame rate than G3 (the copies are made in the present call; AFR_DEP_SYNC_TOTAL in the layer log).
    To see the unsynchronised behaviour (each card renders only its own frames: ghosting / flicker of moving edges), add
    WDB_AFR_DEPSYNC=off to the line; write it into notes.txt if you do.
$x WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_REPORT=1 WDB_LOG_DIR=$r/g4-afr-owner-aa-on $mh $(bd g4-afr-owner-aa-on) %command%

G5-G7  a learned dependency profile (TWO_CARD_DAY.md row 22), after G4, with G4's video settings. G5 learns (both cards draw every
    frame, the screen shows A's; play the hub, then the Psykhanium route, a few minutes in two or three places); G6 plays the same
    route in owner mode with the profile and the audit every 61st frame; G7 the same without the profile. Read them with
    log2summary.py <run directory> (section "Learning, profile, own history").
$x WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_PATTERN=ab WDB_AFR_VERIFY=1 WDB_AFR_LEARN=1 WDB_AFR_LEARN_OUT=$r/g5-learn/Darktide.profile WDB_LOG_DIR=$r/g5-learn $mh $(bd g5-learn) %command%
$x WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PROFILE=$r/g5-learn/Darktide.profile WDB_AFR_AUDIT=61 WDB_LOG_DIR=$r/g6-play-profile $mh $(bd g6-play-profile) %command%
$x WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_AUDIT=61 WDB_LOG_DIR=$r/g7-play-noprofile $mh $(bd g7-play-noprofile) %command%

What to note in each notes.txt: the frame rate you saw (MangoHud's overlay, and the log it writes), flicker or ghosting or smearing of
moving edges (the temporal-history artefacts AFR causes without dependency synchronisation: with the default auto G4 should show none), stutter (even or uneven frame times, the same scene every
run), anything that crashed, hung or went black (with the time). G2 must look exactly like G0; if it does not, say where.
WDB_AFR_REPORT=1 is the observe-only dependency recon of Stage 2b (ignored with a warning by a kit built before it).

FINISH (frame rates, game layer logs, kernel log, SUMMARY.md, re-tar; prints the file to send back):
  $self --finish $r
Then remove the launch option (the layer stays inactive without WDB_ENABLE=1); ./uninstall.sh removes it completely.
================================================================================
EOT
}

# ---- Tar --------------------------------------------------------------------------------------------------------------------
make_tarball() {  # make_tarball <rundir>: prints the tarball path
  local r=${1%/} parent base tb
  parent=$(dirname "$r")
  base=$(basename "$r")
  tb=$parent/$base.tar.gz   # beside the run directory (--finish <rundir> may name one outside the log root)
  tar -C "$parent" -czf "$tb" "$base" || return 1
  printf '%s\n' "$tb"
}

# mh_stats <MangoHud csv>: "avg_fps=.. low1_fps=.. max_frametime_ms=.. samples=.." (the 1 % low is 1000 / the 99th percentile frametime).
mh_stats() {
  local fields
  fields=$(awk -F, '!h && $1 == "fps" { for (i = 1; i <= NF; i++) { if ($i == "fps") fc = i; if ($i == "frametime") tc = i } h = 1; next }
    h && fc && tc && $fc ~ /^[0-9.]+$/ && $tc ~ /^[0-9.]+$/ { n++; f += $fc; print $tc > "/dev/stderr" } END { printf "%d %.1f\n", n, (n ? f / n : 0) }' "$1" 2> "$1.ft.tmp")
  local n=${fields%% *} avg=${fields##* }
  if [ "$n" -eq 0 ]; then rm -f "$1.ft.tmp"; echo "no samples"; return; fi
  sort -n "$1.ft.tmp" | awk -v n="$n" -v avg="$avg" '{ a[NR] = $1 } END { i = int(n * 0.99); if (i < 1) i = 1; if (i > n) i = n; printf "avg_fps=%s low1_fps=%.1f max_frametime_ms=%.1f samples=%d\n", avg, (a[i] > 0 ? 1000 / a[i] : 0), a[n], n }'
  rm -f "$1.ft.tmp"
}

# gpu_csv_line <gpu_log csv> <label>: per card busy / power in a game run.
gpu_csv_line() {
  [ -s "$1" ] || return 0
  # power: a reading that does not move while busy goes from idle to busy is "sensor not reporting" (util_summary)
  awk -F, 'NR > 1 && $3 != "" { if (!($3 in n)) { bl[$3] = $4 + 0; bm[$3] = $4 + 0; pl[$3] = $8 + 0; pm[$3] = $8 + 0 }
      n[$3]++; b[$3] += $4; p[$3] += $8
      if ($4 + 0 < bl[$3]) bl[$3] = $4 + 0; if ($4 + 0 > bm[$3]) bm[$3] = $4 + 0; if ($8 + 0 < pl[$3]) pl[$3] = $8 + 0; if ($8 + 0 > pm[$3]) pm[$3] = $8 + 0 }
    END { for (k in n) { pw = sprintf("power_avg=%.0fW", p[k] / n[k] / 1e6)
        if (n[k] >= 3 && bm[k] >= 50 && bm[k] - bl[k] >= 30 && pm[k] == pl[k]) pw = sprintf("power=sensor_not_reporting(constant_%.0f_W)", pm[k] / 1e6)
        printf "%s busy_avg=%.0f%% %s\n", k, b[k] / n[k], pw } }' "$1" | sort | while read -r l; do
    printf '      %s %s\n' "$(role_of "${l%% *}")" "$l"
  done
}

game_outcomes() {  # game_outcomes <rundir>: one block per game run directory (g*)
  local r=$1 g f st name
  echo
  echo "Game runs (one block per run directory; frame rates from the MangoHud log, AFR outcome from the layer log with 'process filter: ACTIVE'):"
  for g in "$r"/g[0-9]-*; do
    [ -d "$g" ] || continue
    name=${g##*/}
    echo "  $name"
    local csvs=0
    while IFS= read -r f; do
      case $f in *summary*) continue ;; esac
      csvs=$((csvs + 1))
      echo "    frames $(basename "$f"): $(mh_stats "$f")"
    done < <(find "$g" -maxdepth 1 -name '*.csv' ! -name 'gpu_sysfs.csv' 2>/dev/null | sort)
    [ "$csvs" -gt 0 ] || echo "    no MangoHud log in $name"
    gpu_csv_line "$g/gpu_sysfs.csv"
    [ -f "$g/notes.txt" ] && echo "    notes.txt: $(head -c 300 "$g/notes.txt" | tr '\n' ' ')"
    while IFS= read -r f; do
      head -c 4194304 "$f" 2>/dev/null | grep -q 'process filter: ACTIVE' || continue
      echo "    layer log ${f##*/}"
      afr_outcome game "$f" | sed 's/^/    /'
      st=$(grep -h 'MIRROR_STATS ' "$f" | tail -1)
      [ -n "$st" ] && echo "      final MIRROR_STATS: b_state=$(field "$st" b_state) b_exec=$(field "$st" b_exec) a_submits=$(field "$st" a_submits) b_submits=$(field "$st" b_submits) device_lost_a=$(field "$st" device_lost_a) device_lost_b=$(field "$st" device_lost_b)"
      grep -q 'LOG_TRUNCATED' "$f" && echo "      log truncated (WDB_LOG_MAX_MB)"
    done < <(find "$g" -maxdepth 1 -name 'layer-*.log' 2>/dev/null | sort)
  done
  return 0
}

do_finish() {
  local r=${1%/}
  [ -d "$r" ] || { echo "run_stage3: $r is not a directory" >&2; exit 2; }
  rundir=$r
  summary=$r/summary.txt
  [ -f "$r/ab.env" ] && . "$r/ab.env"
  version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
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
  mark_crashed "$r"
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
  # the decision table must stay the last thing in summary.txt: cut the old one, add the game runs, write it again
  sed -i.bak '/^=== Decision table/,$d' "$summary" 2>/dev/null && rm -f "$summary.bak"
  {
    echo "finish: $(date -u +%Y-%m-%dT%H:%M:%SZ) (layer logs $total, game logs $n)"
    game_outcomes "$r"
    echo
    echo "kernel:"
    awk '!seen[$0]++ {print "  " $0}' "$r/kernel/README.txt" 2>/dev/null
    echo
    decision_table
  } >> "$summary"
  # the table on the console too: the REPORT.md verdict line below must never be read without it
  sed -n '/^=== Decision table/,$p' "$summary"
  # REPORT.md: one verdict per step and the numbers that matter (tools/kit_report.py ships in the kit; python 3 standard library only).
  # After the game outcomes are in summary.txt, so the report sees them.
  if command -v python3 >/dev/null 2>&1 && [ -f "$here/kit_report.py" ]; then
    if timeout -k 10 300 python3 "$here/kit_report.py" --out "$r/REPORT.md" "$r" > "$r/kit_report.out" 2>&1; then
      echo "REPORT.md written: $(grep -m1 '^\*\*Verdict' "$r/REPORT.md" 2>/dev/null)"
    else
      echo "kit_report.py failed (see $r/kit_report.out); the logs are in the tarball"
    fi
  else
    echo "python3 (or kit_report.py) not available: REPORT.md not written; the logs are in the tarball"
  fi
  du -sh "$r" | sed 's/^/run dir size: /'
  local tb
  tb=$(make_tarball "$r") || { echo "run_stage3: tar failed" >&2; exit 1; }
  echo
  echo "SEND THIS FILE BACK: $tb ($(du -h "$tb" | cut -f1))"
}

# ---- Dispatch ---------------------------------------------------------------------------------------------------------------
gpu_mode_flag=""
while :; do
  case ${1:-} in
    --single-gpu) gpu_mode_flag=single; shift ;;
    --rehearse) gpu_mode_flag=rehearse; shift ;;
    --chaos-pair) gpu_mode_flag=chaos; shift ;;
    --gpu-a) [ -n "${2:-}" ] || { usage >&2; exit 2; }; WDB_GPU_A=$2; export WDB_GPU_A; shift 2 ;;
    --gpu-b) [ -n "${2:-}" ] || { usage >&2; exit 2; }; WDB_GPU_B=$2; export WDB_GPU_B; shift 2 ;;
    *) break ;;
  esac
done
kit_init_min_vram
case ${1:-} in
  -h | --help) usage; exit 0 ;;
  --finish) [ -n "${2:-}" ] || { usage >&2; exit 2; }; do_finish "$2"; exit 0 ;;
  --resume) [ -d "${2:-}" ] && [ -f "${2%/}/ab.env" ] || { echo "run_stage3: --resume needs a run directory with ab.env" >&2; exit 2; }; resume_dir=${2%/} ;;
  --rerun)  # TWO_CARD_DAY section 4: one failed or timed-out step again, alone, into the same run directory
    [ -n "${2:-}" ] && [ -d "${3:-}" ] && [ -f "${3%/}/ab.env" ] || { echo "run_stage3: --rerun needs STEP[,STEP] and a run directory with ab.env" >&2; exit 2; }
    rerun_steps=$2; resume_dir=${3%/} ;;
  --step)  # internal: run one step in this process
    step_name=$2
    rundir=$3
    # shellcheck disable=SC1091
    . "$rundir/ab.env"
    summary=$rundir/summary.txt
    version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
    case $step_name in
      inventory) step_inventory ;;
      choose_ab) step_choose_ab ;;
      recon) step_recon ;;
      install) step_install ;;
      probe_bda) step_probe_bda ;;
      probe_hostshare) step_probe_hostshare ;;
      probe_p2p) step_probe_p2p ;;
      probe_uffd) step_probe_uffd ;;
      vkcheck_mirror) step_vkcheck_mirror ;;
      smoke_mirror) step_smoke_mirror ;;
      smoke_mirror_win) step_smoke_mirror_win ;;
      shadow) step_shadow ;;
      vkcube_mirror) step_vkcube_mirror ;;
      vkcheck_afr) step_vkcheck_afr ;;
      afr_alive) step_afr_alive ;;
      smoke_afr_both) step_smoke_afr_both ;;
      smoke_afr_owner_ab) step_smoke_afr_owner_ab ;;
      smoke_afr_owner_b) step_smoke_afr_owner_b ;;
      smoke_afr_owner_a) step_smoke_afr_owner_a ;;
      smoke_afr_present_both) step_smoke_afr_present_both ;;
      smoke_afr_present_owner) step_smoke_afr_present_owner ;;
      smoke_afr_big_owner) step_smoke_afr_big_owner ;;
      smoke_afr_big_both) step_smoke_afr_big_both ;;
      smoke_afr_extra) step_smoke_afr_extra ;;
      vkcube_afr) step_vkcube_afr ;;
      present_probe) step_present_probe ;;
      layer_knobs) step_layer_knobs ;;
      chaos_knobs) step_chaos_knobs ;;
      chaos_ladder) step_chaos_ladder ;;
      smoke_afr_both_aaab) step_smoke_afr_both_aaab ;;
      smoke_afr_owner_aaab) step_smoke_afr_owner_aaab ;;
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
      kernel) step_kernel ;;
      *) echo "unknown step $step_name" >&2; exit 2 ;;
    esac
    exit $?
    ;;
  '') ;;
  *) usage >&2; exit 2 ;;
esac

resume_dir=${resume_dir:-}
if [ -z "$resume_dir" ]; then
gpus=$(count_gpus)
case $gpu_mode_flag in
  single) mode=single; how=forced ;;
  rehearse)
    how=forced
    if [ "$gpus" -eq 1 ]; then mode=rehearse
    else echo "run_stage3: --rehearse needs exactly one discrete GPU (detected: $gpus)" >&2; exit 2
    fi ;;
  chaos)
    how=forced
    mode=chaos ;;
  *)
    how=auto
    if [ "$gpus" -eq 0 ]; then mode=zero; elif [ "$gpus" -eq 1 ]; then mode=single; else mode=dual; fi ;;
esac
# Two cards of different vendors or device IDs are reported and refused: the layer needs matching cards.
pair_why=$(kit_pair_check)
[ "$mode" != chaos ] || pair_why=""   # a chaos pair is different cards on purpose
if [ "$mode" = dual ] && [ -n "$pair_why" ]; then mode=single; how="$how, but REFUSED as a two-card run: $pair_why"; fi
if [ "$mode" = chaos ]; then chaos_choose; else choose_ab; fi
gpu_a=$sel_a
gpu_b=$sel_b
[ "$mode" = dual ] || [ "$mode" = rehearse ] || [ "$mode" = chaos ] || gpu_b=""
if [ "$mode" = rehearse ]; then gpu_b=$gpu_a; sel_why_b="the same card (rehearsal)"; fi
if [ "$mode" = dual ]; then
  { [ -n "$gpu_a" ] && [ -n "$gpu_b" ] && [ "$gpu_a" != "$gpu_b" ]; } || { mode=single; how="$how, but no valid A / B pair: see ab-decision.txt"; }
fi
if [ "$mode" = chaos ]; then
  # the chaos pair needs a discrete A (or an explicit WDB_GPU_A) and a B that is another device; else it is not run
  if [ "$gpus" -eq 0 ] && [ -z "${WDB_GPU_A:-}" ]; then mode=single; how="$how, but REFUSED: no discrete GPU for A (name one with WDB_GPU_A)"
  elif [ -z "$gpu_a" ] || [ -z "$gpu_b" ] || [ "$gpu_a" = "$gpu_b" ]; then mode=single; how="$how, but REFUSED: no valid A / B pair (A=${gpu_a:--} B=${gpu_b:--}); see ab-decision.txt"
  fi
  [ "$mode" = chaos ] || gpu_b=""
fi
export WDB_STAGE3_MODE=$mode WDB_STAGE3_GPUS=$gpus

host=$(uname -n 2>/dev/null | tr -c 'A-Za-z0-9.\n_-' '_')
stamp=$(date +%Y%m%d-%H%M%S)
rundir=$logroot/stage3-$host-$stamp
mkdir -p "$rundir/.notes" "$rundir"/g0-baseline "$rundir"/g1-mirror "$rundir"/g2-afr-both "$rundir"/g3-afr-owner-aa-off "$rundir"/g4-afr-owner-aa-on || { echo "run_stage3: cannot create $rundir" >&2; exit 1; }
date +%s > "$rundir/.started_epoch"
if [ "$mode" = chaos ]; then
  fact chaos_pair_driver "$(chaos_pair_driver "$gpu_a" "$gpu_b")"
  fact chaos_a_driver "$(chaos_driver_of "$gpu_a")"
  fact chaos_b_driver "$(chaos_driver_of "$gpu_b")"
fi
export WDB_LOG_DIR=$rundir
# the state every step process reads back
{
  printf 'mode=%q\n' "$mode"
  printf 'gpu_a=%q\n' "$gpu_a"
  printf 'gpu_b=%q\n' "$gpu_b"
  printf 'WDB_STAGE3_GPUS=%q\n' "$gpus"
  printf 'sel_boot_vga=%q\n' "${sel_boot_vga:-}"
  printf 'sel_kwin_ok=%q\n' "${sel_kwin_ok:-unknown}"
  printf 'export WDB_STAGE3_GPUS\n'
} > "$rundir/ab.env"
{
  echo "A: ${gpu_a:--} (${sel_why_a:-none})"
  echo "B: ${gpu_b:--} (${sel_why_b:-none})"
  printf '%s' "$sel_warn" | sed 's/^/warning: /'
  echo "boot_vga: ${sel_boot_vga:--}; KWIN_DRM_DEVICES: ${KWIN_DRM_DEVICES:-unset}; compositor GPU is A: ${sel_kwin_ok:-unknown}"
  echo "override with WDB_GPU_A=<bdf> / WDB_GPU_B=<bdf> in the environment, or --gpu-a / --gpu-b"
  echo "discrete GPUs and display devices found (bdf kind vram boot why vendor device):"
  display_devices | sed 's/^/  /'
  echo "connected connectors per card:"
  connected_by_card | sed 's/^/  /'
} > "$rundir/ab-decision.txt"
# tee ignores Ctrl-C (it reaches the whole foreground group) so the interrupt trap's last lines are still shown and logged
exec > >(trap '' INT; exec tee -a "$rundir/stage3-console.log") 2>&1

# The Vulkan driver of this run, decided once (kit_gpus.sh: vkcheck without the layer, else vulkaninfo, else the kernel driver in sysfs)
# and written to facts.txt; every step process inherits KIT_DRIVER and the RADV-specific steps skip themselves on any other driver.
kit_decide_driver "$rundir" "$bin"
version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
summary=$rundir/summary.txt
display="none"
case $here in *" "*) kitwarn="WARNING: kit path $here contains spaces; the printed launch option will break
" ;; *) kitwarn="" ;; esac
case $here/ in "$HOME"/*) ;; *) kitwarn="${kitwarn}WARNING: kit at $here is outside \$HOME; unpack under \$HOME
" ;; esac
have_display && display="${WAYLAND_DISPLAY:+wayland:$WAYLAND_DISPLAY }${DISPLAY:+x11:$DISPLAY}"
{
  echo "WDB Stage 3 summary"
  echo "run_dir: $rundir"
  echo "kit: $version"
  echo "started: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "gpu_mode: $mode ($how; discrete GPUs detected: $gpus)"
  display_devices | awk '$2 == "integrated" {print "igpu present: " $1 " (vram " $3 ", by " $5 ")"}'
  [ -z "$pair_why" ] || echo "refused: $pair_why"
  echo "gpu_a: ${gpu_a:--} (${sel_why_a:-none})"
  kit_driver_summary
  echo "gpu_b: ${gpu_b:--} (${sel_why_b:-none})"
  echo "compositor: boot_vga ${sel_boot_vga:--}, KWIN_DRM_DEVICES ${KWIN_DRM_DEVICES:-unset}; compositor GPU is A: ${sel_kwin_ok:-unknown}"
  printf '%s' "$sel_warn" | sed 's/^/warning: /'
  echo "display: $display"
  [ "$mode" = chaos ] && echo "note: REHEARSAL ON A MISMATCHED PAIR (--chaos-pair): A $gpu_a ($(chaos_driver_of "$gpu_a")) and B $gpu_b ($(chaos_driver_of "$gpu_b")), pair_driver=$(getfact chaos_pair_driver), WDB_TEST_CHAOS=1; the verdict is never PASS, the gates that need two identical cards are SKIPPED"
  [ "$mode" = rehearse ] && echo "note: REHEARSAL: A and B are the same card (WDB_TEST_SAME_DEVICE=1); the two-card verdicts below prove nothing"
  [ "$mode" = single ] && echo "note: one discrete card (or --single-gpu): every two-card step is SKIPPED"
  [ "$mode" = zero ] && echo "note: no discrete GPU detected: the Vulkan steps are SKIPPED"
  [ "$display" = none ] && echo "note: no display: the windowed steps and vkcube are SKIPPED (AFR needs a swapchain)"
  [ -n "$kitwarn" ] && printf '%s' "$kitwarn"
  printf '%-24s %-8s %-5s %-6s %s\n' step status exit secs note
} > "$summary"
echo "WDB Stage 3: run directory $rundir"
echo "GPU mode: $mode ($how; discrete GPUs detected: $gpus); display: $display"
cat "$rundir/ab-decision.txt"
case $rundir in *" "*) echo "WARNING: run dir contains spaces; Steam launch options will break" ;; esac
[ -n "$kitwarn" ] && printf '%s' "$kitwarn"
cat /proc/sys/kernel/random/boot_id > "$rundir/.boot_id" 2>/dev/null
aer_snapshot "$rundir/kernel/aer-start.txt"
else
  # --resume: the run directory, its A / B and mode as they were; a crashed step gets its CRASHED row first
  rundir=$resume_dir
  # shellcheck disable=SC1091
  . "$rundir/ab.env"
  export WDB_STAGE3_MODE=$mode WDB_LOG_DIR=$rundir
  summary=$rundir/summary.txt
  version=$(tr '\n' ' ' < "$here/VERSION" 2>/dev/null || echo unknown)
  mkdir -p "$rundir/.notes"
  exec > >(trap '' INT; exec tee -a "$rundir/stage3-console.log") 2>&1
  kit_decide_driver "$rundir" "$bin"
  echo "WDB Stage 3: RESUMING $rundir (mode $mode, A ${gpu_a:--}, B ${gpu_b:--})"
  sed -i.bak '/^=== Decision table/,$d' "$summary" 2>/dev/null && rm -f "$summary.bak"   # written again at the end
  mark_crashed "$rundir"
  # rows written by WDB_STAGE3_SKIP are not results: those steps run now unless this run skips them again
  sed -i.bak '/ skipped by WDB_STAGE3_SKIP$/d' "$summary" 2>/dev/null && rm -f "$summary.bak"
  if [ -z "${rerun_steps:-}" ]; then echo "resumed: $(date -u +%Y-%m-%dT%H:%M:%SZ); steps with a row above are not run again" >> "$summary"; fi
  cat /proc/sys/kernel/random/boot_id > "$rundir/.boot_id" 2>/dev/null
fi

# name:timeout-seconds. Order: the question the second card was bought for first. "Is AFR alive on two cards" (vkcheck under afr and
# one short pattern-b smoke, afr_alive) takes seconds and gets its own gate and console line; then the AFR steps and the full-size
# handover; then the probes, mirror and shadow; the riskiest step, probe_p2p (the only real VRAM-to-VRAM peer DMA), near the end;
# recon after it; kernel last so its window covers the whole session. A step that hung the machine: --resume RUNDIR, or a new run with
# WDB_STAGE3_SKIP=<that step>.
steps="inventory:120 choose_ab:90 install:60 vkcheck_afr:180 afr_alive:240"
steps="$steps smoke_afr_owner_b:900 smoke_afr_both:900 smoke_afr_owner_ab:900 smoke_afr_owner_a:900"
steps="$steps smoke_afr_present_both:600 smoke_afr_present_owner:600 layer_knobs:120 window_check:150 smoke_afr_big_owner:900 smoke_afr_big_both:900"
steps="$steps vkcube_afr:240 smoke_afr_extra:900 smoke_afr_deferred_d2:900 smoke_afr_deferred_d0:900 smoke_afr_xfer:600 smoke_afr_gpuload:600"
steps="$steps vkcheck_mirror:180 probe_hostshare:420 probe_uffd:300 probe_bda:1000 smoke_mirror:1500 smoke_mirror_win:700 shadow:2000 vkcube_mirror:240"
steps="$steps smoke_afr_tp_dmabuf:1200 smoke_afr_tp_hostptr:1200 smoke_afr_tp_memcpy:1200 smoke_afr_pq_app:600 smoke_afr_pq_own:600"
steps="$steps probe_p2p:780 recon:300 present_probe:480 kernel:120"
# The chaos pair runs its own list (docs/TWOCARD_RUNBOOK.md, "Rehearsal on a mismatched pair"): the layer's knob list, then the pair's
# ladder, which is run_chaos.sh's (chaos_ladder: bring-up, mirror, memory, present, exec=both with verification, exec=owner with the
# full-size handover, bda), then what only this kit adds on the pair: the quick AFR check, AFR present scenarios, each transport rung
# forced, vkcube in AFR mode, recon, kernel. The two-card steps the ladder owns and the steps that only make sense on identical cards
# stay in the list so that each gets a SKIPPED row with its reason (chaos_skip_reason).
if [ "$mode" = chaos ]; then
  steps="inventory:120 choose_ab:90 install:60 chaos_knobs:150 chaos_ladder:7000 vkcheck_afr:180 afr_alive:300"
  steps="$steps smoke_afr_present_both:600 smoke_afr_present_owner:600 smoke_afr_tp_dmabuf:900 smoke_afr_tp_hostptr:900 smoke_afr_tp_memcpy:900 vkcube_afr:240"
  steps="$steps vkcheck_mirror:1 smoke_mirror:1 smoke_mirror_win:1 vkcube_mirror:1 smoke_afr_both:1 smoke_afr_both_aaab:1 smoke_afr_owner_ab:1 smoke_afr_owner_aaab:1 smoke_afr_big_owner:1"
  steps="$steps smoke_afr_big_both:1 smoke_afr_owner_b:1 smoke_afr_owner_a:1 smoke_afr_extra:1 smoke_afr_deferred_d2:1 smoke_afr_deferred_d0:1 smoke_afr_xfer:1"
  steps="$steps smoke_afr_pq_app:1 smoke_afr_pq_own:1 probe_hostshare:1 probe_uffd:1 probe_bda:1 shadow:1 probe_p2p:1 present_probe:1 layer_knobs:1 window_check:1 recon:300 kernel:120"
fi
n=0
total=$(echo "$steps" | wc -w | tr -d ' ')
# --rerun: the named steps lose their rows (so they run), their old logs are kept; the loop below runs only them
if [ -n "${rerun_steps:-}" ]; then
  IFS=, read -r -a rerun_list <<< "$rerun_steps"
  for st in "${rerun_list[@]}"; do
    case " $steps " in *" $st:"*) ;; *) echo "run_stage3: --rerun: no step named '$st'"; exit 2 ;; esac
    awk -v n="$st" '$1 != n' "$summary" > "$summary.tmp" && mv "$summary.tmp" "$summary"
    if [ -f "$rundir/step-$st.log" ]; then mv -f "$rundir/step-$st.log" "$rundir/step-$st.log.prev"; fi
  done
  echo "rerun: $(date -u +%Y-%m-%dT%H:%M:%SZ); only $rerun_steps run again (old rows dropped, old logs in step-<name>.log.prev)" >> "$summary"
fi
chaos_off=""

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
# make groups of their own. Stop the whole tree of the step, record the interruption, still archive what was collected, exit 130.
tpid=""
# shellcheck disable=SC2329  # invoked by the traps below
on_interrupt() {
  trap '' INT TERM PIPE
  # shellcheck disable=SC2086  # two pids
  [ -z "${kfollow:-}" ] || kernel_follow_stop $kfollow
  rm -f "$rundir/.running"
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
  echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ) (interrupted)" >> "$summary"
  { echo; decision_table; } >> "$summary"
  local t
  t=$(make_tarball "$rundir") && echo "run_stage3: interrupted ($1); partial run archived: $t"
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
  if [ -n "${rerun_steps:-}" ]; then case ,$rerun_steps, in *",$name,"*) ;; *) continue ;; esac; fi
  if [ -n "$resume_dir" ] && [ "$(step_status "$name")" != - ]; then continue; fi
  case ,${WDB_STAGE3_SKIP:-}, in
    *",$name,"*)
      printf '%-24s %-8s %-5s %-6s %s\n' "$name" SKIPPED 77 0 "skipped by WDB_STAGE3_SKIP" >> "$summary"
      printf '[%d/%d] %-24s %-8s (skipped by WDB_STAGE3_SKIP)\n' "$n" "$total" "$name" SKIPPED
      continue ;;
  esac
  if [ "$mode" = chaos ]; then
    why=$(chaos_skip_reason "$name")
    if [ -n "$chaos_off" ]; then why="chaos mode skipped as a whole: ${chaos_off%% (*}"; fi
    if [ -n "$why" ]; then
      printf '%-24s %-8s %-5s %-6s %s\n' "$name" SKIPPED 77 0 "$why" >> "$summary"
      printf '[%d/%d] %-24s %-8s (%s)\n' "$n" "$total" "$name" SKIPPED "$why"
      continue
    fi
  fi
  # Before a step that crosses cards: a copy of the kernel log so far, and a follower that keeps the kernel log on disk during the
  # step, so a hang or a reboot does not take the evidence with it; the step name and boot id, so --finish / --resume can mark it.
  printf 'step=%s\nstart=%s\nboot_id=%s\n' "$name" "$start" "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" > "$rundir/.running"
  sync "$rundir/.running" 2>/dev/null || sync
  kfollow=""
  if is_cross_card "$name"; then
    collect_kernel "$rundir" "pre-$name" > /dev/null 2>&1
    aer_snapshot "$rundir/kernel/aer-pre-$name.txt"
    echo "$(date -u +%H:%M:%S) before $name: A $(power_link A); B $(power_link B)" >> "$rundir/power-before-steps.txt"
    kfollow=$(kernel_follow_start "$rundir" "$name")
    echo "[$n/$total] $name crosses cards$(is_peer_dma "$name" && echo ' (real peer DMA between the cards)'): kernel log copied first"
  fi
  # in the background so the INT/TERM trap runs at once (wait returns on a trapped signal)
  timeout -k 10 "$limit" "$self" --step "$name" "$rundir" > "$rundir/step-$name.log" 2>&1 < /dev/null &
  tpid=$!
  wait "$tpid"
  rc=$?
  tpid=""
  # shellcheck disable=SC2086  # two pids
  [ -z "$kfollow" ] || kernel_follow_stop $kfollow
  rm -f "$rundir/.running"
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
    reason=$(grep -m1 '^FAIL' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -m1 -E '[Ff]ail|cannot|rror' "$rundir/step-$name.log" | cut -c1-160)
    [ -n "$reason" ] || reason=$(grep -v '^[[:space:]]*$' "$rundir/step-$name.log" | tail -1 | cut -c1-160)
  fi
  [ "$status" = TIMEOUT ] && reason="hit the ${limit}s step limit"
  extra=""
  [ -f "$rundir/.notes/$name" ] && extra=$(tr '\n' ';' < "$rundir/.notes/$name")
  printf '%-24s %-8s %-5s %-6s %s\n' "$name" "$status" "$rc" "$secs" "$reason $extra" >> "$summary"
  printf '[%d/%d] %-24s %-8s (exit %s, %ss) %s\n' "$n" "$total" "$name" "$status" "$rc" "$secs" "$reason"
  if [ "$name" = afr_alive ]; then afr_alive_line | tee -a "$summary"; fi
  if [ "$name" = chaos_knobs ] && [ "$status" = SKIPPED ]; then
    chaos_off=$reason
    echo "chaos_mode: SKIPPED ($reason)" >> "$summary"
    echo "CHAOS MODE SKIPPED: $reason"
  fi
done
trap - INT TERM
rm -rf "$rundir/.notes"

{
  # the per-card facts first: they are what the rest is read against
  echo
  echo "Cards (inventory.txt has the full text, including every bridge above each card):"
  sed -n '/^GPU display devices/,/^idle links/p' "$rundir/inventory.txt" 2>/dev/null | grep -vE '^(GPU display|idle links)' | sed 's/^/  /'
  write_outcomes "$rundir"
  kit_xid_alert "$rundir"
  echo "finished: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo
  decision_table
} >> "$summary"
echo
cat "$summary"
echo
manual_steps "$rundir" | tee "$rundir/NEXT_STEPS.txt"

tb=$(make_tarball "$rundir") && echo && echo "Run directory archived: $tb (re-run with --finish after the game sessions)"
kit_exit_status run_stage3 "$summary" || exit 1
exit 0
