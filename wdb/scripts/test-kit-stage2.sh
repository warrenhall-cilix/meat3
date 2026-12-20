#!/usr/bin/env bash
# Dry run of the one-card kit (run_stage2.sh with kit_afr_steps.sh) and of run_stage3.sh --rehearse with stand-in tools, in a Linux
# container (the kits use /proc, timeout, GNU userland). No GPU, no layer, nothing real is measured: the stand-ins write the log lines the
# layer would write, steered by FAKE_* variables, so that the kit's own decisions can be checked: which steps run or skip, what fails and
# why, what the summary says, what the manual steps print, and that kit_report.py reads the result.
#   scripts/test-kit-stage2.sh            run it (Docker on the dev host; the container image is debian:bookworm-slim)
#   scripts/test-kit-stage2.sh --inner D  inside the container (D is the mounted work directory)
# The mismatched-pair rehearsal (run_stage3.sh --chaos-pair) is dry-run on fake sysfs trees of both pairs (the owner's RTX 5080 + iGPU on two
# drivers, the tester's RX 9070 XT + iGPU on one) with layers that know chaos exec and one that does not, a B degrade for a known limit and
# for an unknown one, and a transport rung the pair cannot do.
# Cases: all good (with --with-isolation); the default run without it (ruling 62: the isolation steps SKIPPED, an inherited WDB_TEST_ISOLATE
# removed, no isolation game line); a layer without WDB_AFR_REPORT and WDB_AFR_PRESENT_QUEUE; a surface of 2560x2; isolation falling back; the transport
# running on another rung than the forced one; the same on the rehearsal kit of two cards.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; fail=1; fi; }
has() { # has <label> <needle> <file>
  if grep -qF -- "$2" "$3" 2>/dev/null; then echo "ok   $1"; else echo "FAIL $1: '$2' not in $3"; fail=1; fi
}
hasre() { # hasre <label> <extended regex> <file>
  if grep -qE -- "$2" "$3" 2>/dev/null; then echo "ok   $1"; else echo "FAIL $1: /$2/ not in $3"; fail=1; fi
}
hasnt() { # hasnt <label> <needle> <file>
  if grep -qF -- "$2" "$3" 2>/dev/null; then echo "FAIL $1: '$2' is in $3"; fail=1; else echo "ok   $1"; fi
}
row() { awk -v n="$1" '$1 == n {print $2}' "$2/summary.txt" | head -1; }

if [ "${1:-}" != --inner ]; then
  command -v docker >/dev/null 2>&1 || { echo "test-kit-stage2: docker not found (the kits need Linux)"; exit 2; }
  tmp=$(mktemp -d) || exit 2
  trap 'rm -rf "$tmp"' EXIT
  docker run --rm -v "$root":/src:ro -v "$tmp":/work debian:bookworm-slim bash /src/scripts/test-kit-stage2.sh --inner /work || fail=1
  # kit_report.py on what the dry runs left behind (the container may have no python; the host has)
  for d in "$tmp"/good "$tmp"/noknobs "$tmp"/badext "$tmp"/noiso "$tmp"/nv "$tmp"/noisoflag; do
    r=$(ls -d "$d"/home/wdb-logs/stage2-*/ 2>/dev/null | head -1)
    [ -n "$r" ] || { echo "FAIL kit_report: no run directory in $d"; fail=1; continue; }
    python3 -B "$root/tools/kit_report.py" --out "$d/report.md" "$r" > "$d/kit_report.out" 2>&1 || { echo "FAIL kit_report on $(basename "$d"): $(tail -2 "$d/kit_report.out")"; fail=1; continue; }
    echo "ok   kit_report reads $(basename "$d"): $(grep -m1 '^\*\*Verdict' "$d/report.md" | cut -c1-120)"
  done
  has "kit_report good: present_probe step row" "present_probe" "$tmp/good/report.md"
  has "kit_report good: the deferred present section" "Deferred present" "$tmp/good/report.md"
  has "kit_report good: transport section" "Transport" "$tmp/good/report.md"
  has "kit_report good: isolation answer" "CAN run AFR on this one card" "$tmp/good/report.md"
  has "kit_report badext: window warning" "2560x2" "$tmp/badext/report.md"
  has "kit_report noiso: isolation answer" "can NOT" "$tmp/noiso/report.md"
  has "kit_report nv: the vendor and driver at the top" "NVIDIA, driver nvidia 580.95.05" "$tmp/nv/report.md"
  has "kit_report nv: the differences section" "## Differences from the RADV reference run" "$tmp/nv/report.md"
  has "kit_report nv: a skipped isolation step is listed as a difference" "smoke_afr_iso_both" "$tmp/nv/report.md"
  has "kit_report nv: the Xid shout is in the report" "NVIDIA Xid" "$tmp/nv/report.md"
  # ruling 62: the default run's skipped isolation steps are expected, never a failure or a REVIEW
  has "kit_report noisoflag: the isolation skips are expected" "| smoke_afr_iso_both | OK | SKIPPED | expected: isolation off (ruling 62) |" "$tmp/noisoflag/report.md"
  has "kit_report noisoflag: the isolation block says not run, as intended" "**Not run, as intended**" "$tmp/noisoflag/report.md"
  case $(grep -m1 '^\*\*Verdict' "$tmp/noisoflag/report.md") in "**Verdict: PASS"*) echo "ok   kit_report noisoflag: the verdict is a PASS" ;; *) echo "FAIL kit_report noisoflag: $(grep -m1 '^\*\*Verdict' "$tmp/noisoflag/report.md")"; fail=1 ;; esac
  r3=$(ls -d "$tmp"/dual/home/wdb-logs/stage3-*/ 2>/dev/null | head -1)
  if [ -n "$r3" ]; then
    python3 -B "$root/tools/kit_report.py" --out "$tmp/dual/report.md" "$r3" > "$tmp/dual/kit_report.out" 2>&1 || { echo "FAIL kit_report dual: $(tail -2 "$tmp/dual/kit_report.out")"; fail=1; }
    has "kit_report dual: the decision table is in the report" "Decision table (mode dual" "$tmp/dual/report.md"
    echo "ok   kit_report dual: $(grep -m1 '^\*\*Verdict' "$tmp/dual/report.md" | cut -c1-160)"
  else
    echo "FAIL kit_report dual: no run directory"; fail=1
  fi
  for c in chaos-cross chaos-same chaos-old chaos-budget chaos-error chaos-nodmabuf; do
    r4=$(ls -d "$tmp/$c"/home/wdb-logs/stage3-*/ 2>/dev/null | head -1)
    if [ -z "$r4" ]; then echo "FAIL kit_report $c: no run directory"; fail=1; continue; fi
    python3 -B "$root/tools/kit_report.py" --out "$tmp/$c/report.md" "$r4" > "$tmp/$c/kit_report.out" 2>&1 || { echo "FAIL kit_report $c: $(tail -2 "$tmp/$c/kit_report.out")"; fail=1; continue; }
    v=$(grep -m1 '^\*\*Verdict' "$tmp/$c/report.md")
    echo "ok   kit_report reads $c: $(printf '%s' "$v" | cut -c1-200)"
    case $v in "**Verdict: REHEARSAL ON A MISMATCHED PAIR: "*" of 12 two-card gates exercised"*) echo "ok   kit_report $c: the verdict is a rehearsal and says n of m" ;; *) echo "FAIL kit_report $c: verdict not 'REHEARSAL ON A MISMATCHED PAIR: <n> of 12 two-card gates exercised': $v"; fail=1 ;; esac
    case $v in "**Verdict: PASS"*) echo "FAIL kit_report $c: a rehearsal must never be a PASS"; fail=1 ;; *) echo "ok   kit_report $c: not a PASS" ;; esac
  done
  has "kit_report chaos-cross: the second column set is in the report" "on identical cards" "$tmp/chaos-cross/report.md"
  case $(grep -m1 '^\*\*Verdict' "$tmp/chaos-old/report.md") in *"0 of 12 two-card gates exercised"*"does not know chaos exec"*) echo "ok   kit_report chaos-old: 0 of 12, with the reason" ;; *) echo "FAIL kit_report chaos-old: $(grep -m1 '^\*\*Verdict' "$tmp/chaos-old/report.md")"; fail=1 ;; esac
  has "kit_report chaos-budget: the degrade is a warning, not a failure" "warnings:" "$tmp/chaos-budget/report.md"
  case $(grep -m1 '^\*\*Verdict' "$tmp/chaos-error/report.md") in *"r:FAIL"*) echo "ok   kit_report chaos-error: an unknown degrade reason is a r:FAIL" ;; *) echo "FAIL kit_report chaos-error: no r:FAIL in the verdict"; fail=1 ;; esac
  # no directory of a kit step is reported as a game / manual run directory
  for d in "$tmp"/*/; do
    [ -s "${d}report.md" ] || continue
    if grep -q 'manual:' "${d}report.md"; then echo "FAIL kit_report $(basename "$d"): a kit step directory is reported as manual: $(grep -m2 'manual:' "${d}report.md" | cut -c1-120 | tr '\n' ' ')"; fail=1; else echo "ok   kit_report $(basename "$d"): no kit step directory reported as manual"; fi
  done
  hasnt "kit_report good: a RADV run has no differences section content beyond the empty line" "smoke_afr_iso_both | SKIPPED" "$tmp/good/report.md"
  [ -z "${KEEP:-}" ] || { mkdir -p "$KEEP" && cp -R "$tmp/nv" "$tmp/nv0" "$KEEP/" 2>/dev/null; }
  [ "$fail" -eq 0 ] && echo "test-kit-stage2: PASS" || echo "test-kit-stage2: FAIL"
  exit "$fail"
fi

# ---------------------------------------------------------------------------------------------------------------------------------
# Inside the container.
W=$2
mkdir -p "$W"

make_kit() { # make_kit <dir>: a kit directory with the real scripts and the stand-in tools
  local k=$1
  mkdir -p "$k/bin" "$k/lib"
  cp "$root"/scripts/run_stage0.sh "$root"/scripts/run_stage1.sh "$root"/scripts/run_stage2.sh "$root"/scripts/run_stage3.sh "$root"/scripts/kit_afr_steps.sh "$root"/scripts/kit_gpus.sh "$root"/scripts/gpu_log.sh "$k/"
  cp "$root"/scripts/gpu_log.sh "$k/bin/"
  cp "$root"/tools/kit_report.py "$root"/tools/log2summary.py "$k/"
  echo "wdb test built 2026-11-18T00:00:00Z vulkan-headers v0" > "$k/VERSION"
  echo "not a real layer" > "$k/lib/libVkLayer_wdb_afr.so"
  printf '#!/usr/bin/env bash\nmkdir -p "$HOME/.local/share/vulkan/implicit_layer.d" "$HOME/.local/lib"\ncp "$(dirname "$0")/lib/libVkLayer_wdb_afr.so" "$HOME/.local/lib/"\nprintf "{\\"library_path\\": \\"%%s\\"}\\n" "$HOME/.local/lib/libVkLayer_wdb_afr.so" > "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json"\n' > "$k/install.sh"
  printf '#!/usr/bin/env bash\nmkdir -p "$1"; echo recon > "$1/recon.txt"\n' > "$k/collect_recon.sh"
  # stand-in for run_chaos.sh (its judges are tested by scripts/test-kit-chaos.sh): records its arguments, writes a summary with one
  # verdict per asked step: yes; c7_bda n/a on a pair of two drivers; FAKE_LADDER_NO=<step> says no for that step.
  cat > "$k/run_chaos.sh" <<'EOF'
#!/usr/bin/env bash
only="" ; args="$*"
while [ $# -gt 0 ]; do case $1 in --steps) only=$2; shift ;; esac; shift; done
d=${WDB_CHAOS_LOGROOT:?}/chaos-standin-1; mkdir -p "$d"
echo "$args" > "$WDB_CHAOS_LOGROOT/args.txt"
printf '%-14s %-7s %-6s %s\n' step verdict secs reason > "$d/summary.txt"
for c in $(echo "$only" | tr , ' '); do
  v=yes; [ "$c" != c7_bda ] || [ "${FAKE_PAIR:-cross}" = same ] || v=n/a
  [ "$c" != "${FAKE_LADDER_NO:-}" ] || v=no
  r=stand-in; [ "$c" != c2_mirror ] || r="stand-in: 2 processes with B executing; shared_queue_wait degrades=2"
  printf '%-14s %-7s %-6s %s\n' "$c" "$v" 1 "$r" >> "$d/summary.txt"
done
cat "$d/summary.txt"
EOF
  chmod +x "$k"/*.sh "$k"/bin/*
  cat > "$k/bin/vkcheck" <<'EOF'
#!/usr/bin/env bash
# stand-in: the layer's log with the knob list and AFR_INIT / AFR_XFER lines
d=${WDB_LOG_DIR:-.}; mkdir -p "$d"; f=$d/layer-vkcheck-$$.log
t() { printf '1 T%s/vkcheck INFO %s\n' "$$" "$1" >> "$f"; }
if [ "${WDB_ENABLE:-}" = 1 ]; then
  for k in WDB_AFR_DEPTH WDB_AFR_TRANSPORT WDB_AFR_XFER WDB_AFR_PACE WDB_AFR_REPORT WDB_AFR_PRESENT_QUEUE WDB_AFR_LATENCY WDB_TEST_ISOLATE WDB_MODE \
           WDB_AFR_PACE_POLICY WDB_AFR_DEPSYNC WDB_AFR_AUDIT WDB_AFR_PROFILE WDB_TEST_REPLAY_PROBE WDB_LIVE WDB_AFR_SCREEN \
           WDB_TEST_CHAOS WDB_TEST_CHAOS_B_MAX_MB; do
    case " ${FAKE_NO_KNOBS:-} " in *" $k "*) continue ;; esac
    t "config: $k=x (default)"
  done
  if [ "${WDB_TEST_CHAOS:-}" = 1 ] && [ -n "${WDB_GPU_B:-}" ]; then
    # a chaos pair: the layer says hetero=1; across two drivers it never replays A's addresses on B (bda app: record_only)
    if [ "${FAKE_PAIR:-cross}" = cross ]; then
      t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=unknown vm_isolated=yes replay=no app_bda=1 b_exec=record_only b_exec_reason=chaos_bda_unreplayed b_exec_forced=auto host_rung=hostptr hetero=1 pair_driver=cross b_icd=other"
    else
      t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=yes vm_isolated=yes replay=ok app_bda=1 b_exec=full b_exec_forced=auto host_rung=hostptr hetero=1 pair_driver=same b_icd=same"
    fi
  elif [ -n "${WDB_GPU_B:-}" ] && [ -z "${WDB_TEST_SAME_DEVICE:-}" ]; then
    t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=${FAKE_BDA_REPLAY:-yes} vm_isolated=yes replay=${FAKE_REPLAY:-ok} app_bda=1 b_exec=full b_exec_forced=auto host_rung=dmabuf"
  else
    t "MIRROR_TOPOLOGY topology=SameShared same_physical=1 bda_replay_b=no vm_isolated=no app_bda=1 b_exec=full b_exec_forced=auto host_rung=dmabuf"
  fi
  t "AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0"
  t "MIRROR_DEVICE_CREATE internal_added=VK_KHR_external_memory,VK_EXT_queue_family_foreign"
  # the memory types as the layer lists them (MIRROR_ICD_DIAG memtype): the RX 9070 XT's (type 5 = GTT cached), else the RTX 5080's
  if [ "${FAKE_DRIVER:-radv}" = nvidia ]; then
    i=0; for fl in -/h1/0x0 DL/h0/0x1 HV\|HC/h1/0x6 HV\|HC\|HCH/h1/0xe DL\|HV\|HC/h0/0x7; do t "MIRROR_ICD_DIAG memtype idx=$i A=$fl B=$fl"; i=$((i + 1)); done
    pt=${FAKE_XFER_PTYPE:-3}
  else
    i=0; for fl in DL/h0/0x1 DL/h0/0x1 HV\|HC/h1/0x6 DL\|HV\|HC/h2/0x7 DL\|HV\|HC/h2/0x7 HV\|HC\|HCH/h1/0xe; do t "MIRROR_ICD_DIAG memtype idx=$i A=$fl B=$fl"; i=$((i + 1)); done
    pt=${FAKE_XFER_PTYPE:-5}
  fi
  if [ -n "${FAKE_NV_NODMABUF:-}" ]; then
    t "AFR_XFER_SELFTEST dev=D0 rung=dmabuf result=fail p_type=- c_type=- us=900"
    t "AFR_XFER dev=D0 rung=hostptr basis=hostptr_selftest cap=auto handle=dma_buf export_mem=cached foreign=0 host_align=4096 dmabuf=fail hostptr=ok"
  else
    t "AFR_XFER_SELFTEST dev=D0 rung=dmabuf result=ok p_type=$pt c_type=3 us=900"
    t "AFR_XFER dev=D0 rung=dmabuf basis=dmabuf_selftest cap=auto handle=dma_buf export_mem=cached foreign=1 host_align=4096 dmabuf=ok hostptr=ok"
  fi
fi
if [ "${FAKE_DRIVER:-radv}" = nvidia ]; then
  echo 'device 0: name="NVIDIA GeForce RTX 5080" vendor=0x10de device=0x2c02 type=2 apiVersion=1.4.312'
  echo 'device 0: driver id=4 name="NVIDIA" info="580.95.05"'
  echo 'device 0: pci=0000:01:00.0'
else
  echo 'device 0: name="AMD Radeon RX 9070 XT (RADV GFX1201)" vendor=0x1002 device=0x7550 type=2 apiVersion=1.4.354'
  echo 'device 0: driver id=3 name="radv" info="Mesa 26.2.4-arch1.1"'
  echo 'device 0: pci=0000:03:00.0'
fi
echo "[vk] Insert instance layer VK_LAYER_WDB_afr (/x/lib.so)"
echo "vkcheck: ok"
EOF
  cat > "$k/bin/present_probe" <<'EOF'
#!/usr/bin/env bash
echo "pp_qf0_flags=graphics"; echo "pp_t3_f1_x_copy_behind_backlog_p50_ms=0.9"
echo "PRESENT_PROBE_SUMMARY=surface=xcb 2560x1440; family 1 present ok"
echo "PRESENT_PROBE_VERDICT=${FAKE_PROBE:-own_queue_ok}"
echo "PRESENT_PROBE_VERDICT_REASON=stand-in"
EOF
  cat > "$k/bin/xfer_probe" <<'EOF'
#!/usr/bin/env bash
for r in dmabuf opaque_fd hostptr; do for d in b2a a2b; do
  if [ "$r" = dmabuf ] && [ -n "${FAKE_NV_NODMABUF:-}" ]; then echo "XFER_PROBE rung=$r dir=$d result=setup_failed step=import vk=-1 bad_bytes=0 p_type=- c_type=-"; else echo "XFER_PROBE rung=$r dir=$d result=ok step=- vk=0 bad_bytes=0 p_type=3 c_type=3"; fi
done; done
echo "XFER_PROBE_SUMMARY validation=1 vuids=0"
EOF
  cat > "$k/bin/wdb_smoke" <<'EOF'
#!/usr/bin/env bash
# stand-in for wdb_smoke: lists scenarios, "runs" them, writes the layer's lines when WDB_ENABLE=1
if [ "${1:-}" = --help ]; then echo "  --no-bda  do not enable bufferDeviceAddress"; exit 0; fi
if [ "${1:-}" = --list ]; then
  for s in afr_clear afr_draw afr_inflight afr_mixed afr_layout afr_deep afr_recreate afr_idle afr_acquire afr_late bda present present_static hostmem; do echo "$s  stand-in"; done
  # the real wdb_smoke tags three (kit 2616904: smoke_afr_big_owner ran afr_fullsize,afr_gpuload,afr_gamelike)
  for s in afr_fullsize afr_gpuload afr_gamelike; do echo "$s  stand-in [full-size]"; done; exit 0
fi
scen="" out="." frames=120 w=1280 h=720
while [ $# -gt 0 ]; do
  case $1 in
    --scenario) scen=$2; shift ;; --out) out=$2; shift ;; --frames) frames=$2; shift ;; --width) w=$2; shift ;; --height) h=$2; shift ;;
  esac
  shift
done
rw=$w rh=$h
mkdir -p "$out"
n=0
for s in $(echo "$scen" | tr , ' '); do
  n=$((n + 1))
  sw=$w sh=$h
  # the three [full-size] scenarios each ask for 2560x1440 (wdb_smoke scenarios.cpp want_w / want_h) unless a size is given
  case $s in afr_fullsize|afr_gpuload|afr_gamelike) [ "$w" != 1280 ] || { sw=2560; sh=1440; rw=2560; rh=1440; } ;; *) rw=$w rh=$h ;; esac
  [ -z "${FAKE_EXTENT_BAD:-}" ] || sh=2
  ww=$sw wh=$sh
  m=1; [ "$sw" = "$rw" ] && [ "$sh" = "$rh" ] || m=0
  echo "SMOKE scenario=$s result=pass"
  case $s in afr_*|bda) printf 'SMOKE_EXTENT scenario=%s surface_kind=xcb requested=%sx%s window=%sx%s surface=%sx%s match=%s%s\n' "$s" "$rw" "$rh" "$ww" "$wh" "$sw" "$sh" "$m" "$([ "$m" = 1 ] || echo ' MISMATCH (the swapchain is not the size that was asked for)')" ;; esac
  [ "$s" != afr_fullsize ] || echo "AFR_FULLSIZE extent=${sw}x${sh} bytes_per_frame=$((sw * sh * 4)) frames=300"
  [ "${WDB_ENABLE:-}" = 1 ] || continue
  f=$out/layer-wdb_smoke-$$$n.log
  t() { printf '1 T%s/wdb_smoke INFO %s\n' "$$" "$1" >> "$f"; }
  echo "1 T$$/wdb_smoke INFO process filter: ACTIVE (WDB_PROCESS='', matched='')" >> "$f"
  topo=SameShared; [ "${WDB_TEST_ISOLATE:-}" != got ] || topo=SameIso
  deg=0
  if [ "${WDB_TEST_CHAOS:-}" = 1 ] && [ -n "${WDB_GPU_B:-}" ]; then
    if [ "${FAKE_PAIR:-cross}" = cross ]; then
      t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=unknown vm_isolated=yes replay=no app_bda=1 b_exec=record_only b_exec_reason=chaos_bda_unreplayed b_exec_forced=auto host_rung=hostptr hetero=1 pair_driver=cross b_icd=other"
    else
      t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=yes vm_isolated=yes replay=ok app_bda=1 b_exec=full b_exec_forced=auto host_rung=hostptr hetero=1 pair_driver=same b_icd=same"
    fi
    if [ -n "${FAKE_CHAOS_DEGRADE:-}" ]; then deg=1; t "MIRROR_B_DEGRADED reason=$FAKE_CHAOS_DEGRADE what=vkAllocateMemory object=0x1 vk=-2 b_lag_ms=0"; fi
  elif [ -n "${WDB_GPU_B:-}" ] && [ -z "${WDB_TEST_SAME_DEVICE:-}" ]; then
    t "MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=${FAKE_BDA_REPLAY:-yes} vm_isolated=yes replay=${FAKE_REPLAY:-ok} app_bda=1 b_exec=full b_exec_forced=auto host_rung=dmabuf"
  else
    # the bda_replay probe: RADV refuses B's replay at once. NVIDIA proprietary with one physical device is not probed (ruling 32:
    # shared by driver rule, vm_basis=driver_rule); FAKE_REPLAY_PROBE=force gives the probe's confirmed answer (WDB_TEST_REPLAY_PROBE=force)
    basis=replay
    if [ "${FAKE_DRIVER:-radv}" = nvidia ] && [ "${FAKE_REPLAY_PROBE:-}" = force ]; then
      t "MIRROR_ICD_DIAG probe name=bda_replay result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY vk=-2 note=\"WDB_TEST_REPLAY_PROBE=force: opaque=0xe000000000 a_addr=0xe000000000 b_addr=0x0 b_plain_addr=0x0 buf_opaque=0xe000000000 confirm: A's block freed, B replay=VK_SUCCESS b_addr=0xe000000000 (A's live block held the range: one shared VA space)\""
    elif [ "${FAKE_DRIVER:-radv}" = nvidia ]; then
      t "MIRROR_ICD_DIAG probe name=bda_replay result=no/not_probed vk=0 note=\"not probed: NVIDIA proprietary driver, one physical device => one shared VA space (driver rule, ruling 32)\""
      basis=driver_rule
    else
      t "MIRROR_ICD_DIAG probe name=bda_replay result=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS vk=-1000257000 note=\"opaque=0x1000 a_addr=0xffffbfffffbc0000 b_addr=0x0 b_plain_addr=0x0 buf_opaque=0xffffbfffffbc0000\""
    fi
    t "MIRROR_TOPOLOGY topology=$topo same_physical=1 bda_replay_b=no vm_isolated=no vm_basis=$basis app_bda=1 b_exec=full b_exec_forced=auto host_rung=dmabuf"
  fi
  if [ "${WDB_TEST_ISOLATE:-}" = got ]; then
    if [ -n "${FAKE_NO_ISO:-}" ]; then t "MIRROR_ISOLATE mode=got result=fallback reason=no_slot calls=0"
    else t "MIRROR_ISOLATE mode=got result=ok reason=none calls=1 init2_fail=0 restored=1 client=unique"; fi
  fi
  if [ "${WDB_MODE:-}" = mirror ]; then
    t "MIRROR_STATS b_state=on b_exec=full a_submits=10 b_submits=10 verify_ok=10 verify_mismatch=0 device_lost_a=0 device_lost_b=0"
    t "MIRROR_MEM why=destroy shadow_allocs=2"; t "MIRROR_MEM_TOTAL diff_bytes=4096"
    continue
  fi
  ex=${WDB_AFR_EXEC:-owner} pat=${WDB_AFR_PATTERN:-ab} ver=${WDB_AFR_VERIFY:-0}
  depth=${WDB_AFR_DEPTH:-$([ "$ex" = owner ] && echo 2 || echo 0)}
  rung=${WDB_AFR_TRANSPORT:-dmabuf}; [ "$rung" != auto ] || rung=dmabuf
  rung=${FAKE_TRANSPORT_LIVE:-$rung}
  dm=ok; [ -z "${FAKE_NV_NODMABUF:-}" ] || { dm=fail; [ "$rung" != dmabuf ] || rung=hostptr; }
  t "AFR_XFER dev=D0 rung=$rung basis=selftest cap=auto handle=dma_buf export_mem=cached foreign=1 host_align=4096 dmabuf=$dm hostptr=ok dedicated=00"
  case $pat in a) fb=0 ;; b) fb=$frames ;; aaab) fb=$((frames / 4)) ;; *) fb=$((frames / 2)) ;; esac
  [ "$deg" -eq 0 ] || fb=0
  echo "SMOKE_ARGS w=$w h=$h exec=${WDB_AFR_EXEC:-} pattern=$pat chaos=${WDB_TEST_CHAOS:--}" >&2
  vok=0; [ "$ex" != both ] || [ "$ver" != 1 ] || vok=$fb
  fsz=$((sw * sh * 4)); p50=150; [ "$s" != afr_fullsize ] || p50=${FAKE_FULLSIZE_P50:-1200}
  # FAKE_GPULOAD_P50: afr_gpuload's handover waits for B's own long frame (2026-11-23: p50 8192, p99 10842 us next to afr_fullsize's 870)
  [ "$s" != afr_gpuload ] || p50=${FAKE_GPULOAD_P50:-150}
  t "AFR_INIT dev=D0 state=on reason=none pattern=$pat exec=$ex handover=host verify=$ver xfer=on depth=$depth transport=$rung"
  [ "$depth" -eq 0 ] || t "AFR_PRESENT_THREAD dev=D0 state=started depth=$depth"
  [ "$ex" != owner ] || [ -z "${WDB_AFR_PRESENT_QUEUE:-}" ] || t "AFR_PRESENT_QUEUE dev=D0 requested=$WDB_AFR_PRESENT_QUEUE using=$WDB_AFR_PRESENT_QUEUE"
  [ "$s" != afr_late ] || [ "$depth" -eq 0 ] || t "AFR_LATE_RESULT sc=0x1 frame=5 result=VK_SUBOPTIMAL_KHR delivered_by=present frame_now=6"
  t "AFR_STATS why=destroy state=on off_reason=none pattern=$pat exec=$ex frame=$frames frames=$frames frames_a=$((frames - fb)) frames_b=$fb owner_forced_a=0 swapchains=1 handovers=$fb handover_fail=0 handover_bytes=$((fb * fsz)) handover_wait_us_avg=40 handover_copy_us_avg=60 handover_us_p50=$p50 handover_us_p99=$((p50 * 3)) handover_us_max=$((p50 * 5)) a_cbs_exec=10 a_cbs_skipped=5 b_cbs_exec=5 b_cbs_skipped=5 cbs_both=0 cbs_b_incomplete=0 verify_ok=$vok verify_mismatch=0 xfer=on xfer_cbs=4 xfer_empty=0 xfer_bad=0 xfer_partial=0 xfer_cmds=20 xfer_live=0 a_cbs_xfer=2 b_cbs_xfer=2 cbs_xfer_partial=0 cbs_xfer_full=2 cbs_xfer_lost=0 depth=$depth pt=$([ "$depth" -gt 0 ] && echo on || echo off) presents_stage2a=$([ "$depth" -eq 0 ] && echo "$fb" || echo 0) presents_inline=3 presents_deferred_b=$([ "$depth" -gt 0 ] && echo "$fb" || echo 0) presents_deferred_a=$([ "$depth" -gt 0 ] && echo $((frames - fb)) || echo 0) presents_stale=0 present_blocked=0 present_blocked_us_max=0 depth_overflow=0 depth_hist=10/5/2/1 late_results=$([ "$s" = afr_late ] && echo 1 || echo 0) acquire_polls=3 acquire_poll_path=0 acquire_late_errors=0 drains=1 drain_us_max=300 pt_wait_b_us_p50=200 pt_wait_b_us_p99=900 pt_wait_b_us_max=1500 release_lat_us_p50=300 release_lat_us_p99=1100 release_lat_us_max=2000 app_present_us_p50=50 app_present_us_p99=120 app_present_us_max=400 b_submit_watch_trips=0 bwatch_full=0 pt_present_errors=0 presents_not_deferrable=0 not_deferrable_stype=0 aq_wait_app_us_p99=30 aq_wait_app_us_max=90 aq_wait_pt_us_p99=40 aq_wait_pt_us_max=100 transport=$rung transport_cap=dmabuf xfer_channels=1 xfer_channel_fail=0 xfer_fallbacks=0 xfer_bytes=$((fb * fsz)) xfer_host_us_avg=70 xfer_misuse=0 handover_diag_us_p50=0 handover_diag_us_p99=0 handover_diag_us_max=0 handover_host_leg_us_p50=60 handover_host_leg_us_p99=90 handover_host_leg_us_max=120 stage2a_held_us_p50=0 stage2a_held_us_p99=0 stage2a_held_us_max=0 handover_split=$fb handover_ts=$fb handover_us_avg=$p50 handover_queued_us_avg=5 handover_b_render_us_avg=$((p50 / 2)) handover_b_copyout_us_avg=$((p50 / 4)) handover_after_b_us_avg=30 handover_copyin_us_avg=$((p50 / 4)) handover_xfer_us_avg=$((p50 / 2))"
  if [ "$ex" = owner ]; then
    t "AFR_PACE why=destroy dev=D0 mode=auto I_us=6900 svc_a_us=4000 svc_b_us=4200 samples_a=8 samples_b=8 c_app_us=1000 gpu_bound=0 releases=$frames releases_a=$((frames - fb)) releases_b=$fb held=20 late=2 runts=0 hold_us_avg=300 hold_us_p50=250 hold_us_p99=1200 hold_us_max=2000 ft_us_p50=6900 ft_us_p95=7500 ft_us_p99=9000 ft_us_max=12000 alt_pm=120 hr_I_us=6222 hr_svc_a_us=12445 hr_svc_b_us=11526 hr_samples_a=148 hr_samples_b=150 hr_c_app_us=6087 img_n=$fb img_ft_us_p50=13800 img_ft_us_p99=15000 img_alt_pm=$([ "$s" = afr_gpuload ] && echo 1400 || echo 900)"
    t "AFR_LAT why=destroy dev=D0 excl=input_sampling,compositor,scanout frames=$frames rec_a=$((frames - fb)) rec_b=$fb unready=0 ooo=0 own_unknown=0 resets=0 k2rel_a_us_p50=9000 k2rel_a_us_p99=12000 k2rel_b_us_p50=10000 k2rel_b_us_p99=14000 added_a_us_p50=100 added_a_us_p99=300 added_b_us_p50=900 added_b_us_p99=1500 ahead_avg_pm=1100"
  fi
  [ "$depth" -eq 0 ] || t "AFR_PRESENT_THREAD dev=D0 state=stopped records_left=0 waited_ms=1"
  if [ "${WDB_LOG_LEVEL:-info}" = debug ] && [ "$fb" -gt 0 ]; then
    for i in 1 2 3; do printf '1 T%s/wdb_smoke DEBUG AFR_FRAME frame=%s owner=b sc=0x1 idx=0 wait_us=10 copy_us=%s total_us=%s px0=0 pxc=0 uniform=0\n' "$$" "$i" "$((p50 - 20))" "$((p50 + i * 10))" >> "$f"; done
  fi
done
echo "SMOKE_RESULT pass=$n fail=0 skip=0"
EOF
  chmod +x "$k"/bin/*
}

make_sys() { # make_sys <root>: one discrete AMD card behind an AMD switch port
  local r=$1 br=$1/devices/pci0000:00/0000:01:00.0
  mkdir -p "$br/0000:03:00.0" "$r/bus/pci/devices"
  echo 0x1002 > "$br/vendor"; echo 0x060400 > "$br/class"
  d=$br/0000:03:00.0
  echo 0x1002 > "$d/vendor"; echo 0x030000 > "$d/class"; echo 0x7550 > "$d/device"
  echo 17163091968 > "$d/mem_info_vram_total"; echo 1 > "$d/boot_vga"
  ln -s "$d" "$r/bus/pci/devices/0000:03:00.0"
}

make_sys2() { # make_sys2 <root>: two identical RX 9070 XT, each behind its own CPU root port and AMD switch port (03:00.0 is boot_vga)
  local r=$1 bdf br d n=0
  mkdir -p "$r/bus/pci/devices"
  for bdf in 0000:03:00.0 0000:07:00.0; do
    n=$((n + 1))
    br=$r/devices/pci0000:00/0000:00:01.$n
    mkdir -p "$br"
    echo 0x1022 > "$br/vendor"; echo 0x060400 > "$br/class"
    br=$br/0000:0$((n * 4 - 2)):00.0   # the card's own AMD switch port, as on a real RX 9070 XT
    mkdir -p "$br/$bdf"
    echo 0x1002 > "$br/vendor"; echo 0x060400 > "$br/class"
    d=$br/$bdf
    echo 0x1002 > "$d/vendor"; echo 0x030000 > "$d/class"; echo 0x7550 > "$d/device"
    echo 17163091968 > "$d/mem_info_vram_total"; echo $((2 - n)) > "$d/boot_vga"
    mkdir -p "$d/power"; echo auto > "$d/power/control"; echo active > "$d/power/runtime_status"; echo D0 > "$d/power_state"
    printf 'RxErr 0\nBadTLP 0\nTOTAL_ERR_COR %s\n' "$((n - 1))" > "$d/aer_dev_correctable"
    printf 'Undefined 0\nTOTAL_ERR_NONFATAL 0\n' > "$d/aer_dev_nonfatal"; printf 'Undefined 0\nTOTAL_ERR_FATAL 0\n' > "$d/aer_dev_fatal"
    ln -s "$d" "$r/bus/pci/devices/$bdf"
  done
}
# make_vkcube <dir>: a vkcube stand-in that writes the REAL layer log of vkcube (Vulkan 1.0, the tester's one-card run) into WDB_LOG_DIR; on
# two cards with the MIRROR_TOPOLOGY line as a two-card layer writes it (replay stays skipped: an API 1.0 app never enables it).
make_vkcube() {
  mkdir -p "$1/bin"
  cat > "$1/bin/vkcube" <<EOF2
#!/usr/bin/env bash
f=\${WDB_LOG_DIR:-.}/layer-vkcube-\$\$.log
if [ "\${WDB_TEST_CHAOS:-}" = 1 ] && [ -n "\${WDB_GPU_B:-}" ]; then
  sed "s/topology=SameShared same_physical=1/topology=TwoCard same_physical=0/; s/vm_isolated=no vm_basis=drm_fd/vm_isolated=yes vm_basis=two_devices/; s/hetero=0/hetero=1 pair_driver=\${FAKE_PAIR:-cross} b_icd=other/" "$root/tests/tools/fixtures/kit_twocard/vkcube-afr-api10-onecard.log" > "\$f"
elif [ -n "\${WDB_GPU_B:-}" ] && [ -z "\${WDB_TEST_SAME_DEVICE:-}" ]; then
  sed 's/topology=SameShared same_physical=1/topology=TwoCard same_physical=0/; s/vm_isolated=no vm_basis=drm_fd/vm_isolated=yes vm_basis=two_devices/' "$root/tests/tools/fixtures/kit_twocard/vkcube-afr-api10-onecard.log" > "\$f"
else
  cp "$root/tests/tools/fixtures/kit_twocard/vkcube-afr-api10-onecard.log" "\$f"
fi
echo "vkcube stand-in"
EOF2
  chmod +x "$1/bin/vkcube"
}
# run_dual <name> [VAR=value ...]: run_stage3.sh on the two-card tree with the vkcube stand-in
run_dual() {
  local name=$1 base=$W/$1
  shift
  rm -rf "$base"
  mkdir -p "$base/home" "$base/sys"
  make_kit "$base/kit"
  make_sys2 "$base/sys"
  make_vkcube "$base/standin"
  ( cd "$base" && env HOME="$base/home" DISPLAY=:99 WDB_SYSFS_ROOT="$base/sys" WDB_STAGE3_LOGROOT="$base/home/wdb-logs" PATH="$base/standin/bin:$PATH" \
      "$@" bash "$base/kit/run_stage3.sh" ${KIT_ARGS:-} > "$base/console.txt" 2>&1 < /dev/null )
  rc=$?; echo "$rc" > "$base/rc.txt"; echo "     ($name: run_stage3.sh exit $rc)"
}

make_sys_chaos() { # make_sys_chaos <root> <cross|same>: A = a discrete card, B = the CPU's integrated GPU (class 0x030000 behind the GPP bridge 00:08.1)
  local r=$1 br d ig
  mkdir -p "$r/bus/pci/devices" "$r/drivers"
  if [ "$2" = cross ]; then
    br=$r/devices/pci0000:00/0000:00:01.1
    mkdir -p "$br/0000:01:00.0"
    echo 0x1022 > "$br/vendor"; echo 0x060400 > "$br/class"
    d=$br/0000:01:00.0
    echo 0x10de > "$d/vendor"; echo 0x030000 > "$d/class"; echo 0x2c02 > "$d/device"; echo 0 > "$d/boot_vga"
    ln -s "$d" "$r/bus/pci/devices/0000:01:00.0"; ln -s "$r/drivers/nvidia" "$d/driver"
  else
    br=$r/devices/pci0000:00/0000:00:01.1/0000:01:00.0
    mkdir -p "$br/0000:03:00.0"
    echo 0x1022 > "$r/devices/pci0000:00/0000:00:01.1/vendor"; echo 0x060400 > "$r/devices/pci0000:00/0000:00:01.1/class"
    echo 0x1002 > "$br/vendor"; echo 0x060400 > "$br/class"
    d=$br/0000:03:00.0
    echo 0x1002 > "$d/vendor"; echo 0x030000 > "$d/class"; echo 0x7550 > "$d/device"; echo 17163091968 > "$d/mem_info_vram_total"; echo 0 > "$d/boot_vga"
    ln -s "$d" "$r/bus/pci/devices/0000:03:00.0"; ln -s "$r/drivers/amdgpu" "$d/driver"
  fi
  br=$r/devices/pci0000:00/0000:00:08.1
  mkdir -p "$br/0000:0e:00.0"
  echo 0x1022 > "$br/vendor"; echo 0x060400 > "$br/class"
  ig=$br/0000:0e:00.0
  echo 0x1002 > "$ig/vendor"; echo 0x030000 > "$ig/class"; echo 0x13c0 > "$ig/device"; echo 2147483648 > "$ig/mem_info_vram_total"; echo 1 > "$ig/boot_vga"
  ln -s "$ig" "$r/bus/pci/devices/0000:0e:00.0"; ln -s "$r/drivers/amdgpu" "$ig/driver"
}
# run_chaos <name> <cross|same> [VAR=value ...]: run_stage3.sh $KIT_ARGS (default --chaos-pair) on a chaos tree; the cross pair is the owner's (NVIDIA
# stand-ins), the same-driver pair the tester's (RADV). vkcube writes the real Vulkan 1.0 layer log with the chaos fields.
run_chaos() {
  local name=$1 pair=$2 base=$W/$1 drv=radv
  shift 2
  [ "$pair" != cross ] || drv=nvidia
  rm -rf "$base"
  mkdir -p "$base/home" "$base/sys"
  make_kit "$base/kit"
  make_sys_chaos "$base/sys" "$pair"
  make_vkcube "$base/standin"
  make_standins "$base/standin"
  ( cd "$base" && env HOME="$base/home" DISPLAY=:99 WDB_SYSFS_ROOT="$base/sys" WDB_PROC_ROOT="$base/standin/proc" WDB_STAGE3_LOGROOT="$base/home/wdb-logs" \
      PATH="$base/standin/bin:$PATH" FAKE_DRIVER=$drv FAKE_PAIR=$pair "$@" bash "$base/kit/run_stage3.sh" ${KIT_ARGS---chaos-pair} > "$base/console.txt" 2>&1 < /dev/null )
  rc=$?; echo "$rc" > "$base/rc.txt"; echo "     ($name: run_stage3.sh exit $rc)"
}

make_sys_nv() { # make_sys_nv <root>: one RTX 5080 behind the CPU's root port (class 0x030000, no VRAM size in sysfs)
  local r=$1 br=$1/devices/pci0000:00/0000:00:01.1 d
  mkdir -p "$br/0000:01:00.0" "$r/bus/pci/devices"
  echo 0x1022 > "$br/vendor"; echo 0x060400 > "$br/class"
  d=$br/0000:01:00.0
  echo 0x10de > "$d/vendor"; echo 0x030000 > "$d/class"; echo 0x2c02 > "$d/device"; echo 1 > "$d/boot_vga"
  ln -s "$d" "$r/bus/pci/devices/0000:01:00.0"
}
make_standins() { # make_standins <dir>: nvidia-smi and dmesg stand-ins, and a /proc/driver/nvidia/version for WDB_PROC_ROOT
  mkdir -p "$1/bin" "$1/proc/driver/nvidia"
  printf '#!/bin/sh\necho "driver_version, name, vbios_version, pcie.link.gen.current, pcie.link.width.current, memory.total [MiB]"\necho "580.95.05, NVIDIA GeForce RTX 5080, 98.03.1e.00.f1, 5, 16, 16303 MiB"\n' > "$1/bin/nvidia-smi"
  printf '#!/bin/sh\necho "[ 10.1] NVRM: loading NVIDIA UNIX Open Kernel Module for x86_64  580.95.05"\n[ -z "$FAKE_XID" ] || echo "[ 99.2] NVRM: Xid (PCI:0000:01:00): 79, pid=1234, GPU has fallen off the bus."\n' > "$1/bin/dmesg"
  chmod +x "$1"/bin/*
  printf 'NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  580.95.05  Release Build  (archlinux-builder@archlinux)\nGCC version:  gcc version 15.2.1\n' > "$1/proc/driver/nvidia/version"
}
# run_nv <name> <script> [VAR=value ...]: run_case on the RTX 5080 tree with the NVIDIA stand-ins first on PATH
run_nv() {
  local name=$1 script=$2 base=$W/$1
  shift 2
  rm -rf "$base"
  mkdir -p "$base/home" "$base/sys"
  make_kit "$base/kit"
  make_sys_nv "$base/sys"
  make_standins "$base/standin"
  ( cd "$base" && env HOME="$base/home" DISPLAY=:99 WDB_SYSFS_ROOT="$base/sys" WDB_PROC_ROOT="$base/standin/proc" PATH="$base/standin/bin:$PATH" FAKE_DRIVER=nvidia \
      WDB_STAGE2_LOGROOT="$base/home/wdb-logs" "$@" bash "$base/kit/$script" ${KIT_ARGS:-} > "$base/console.txt" 2>&1 < /dev/null )
  rc=$?; echo "$rc" > "$base/rc.txt"; echo "     ($name: $script exit $rc)"
}
# run_case <name> <script> [VAR=value ...]: one dry run of a kit; leaves $W/<name>/home/wdb-logs/<stage>-*/
run_case() {
  local name=$1 script=$2 base=$W/$1
  shift 2
  rm -rf "$base"
  mkdir -p "$base/home" "$base/sys"
  make_kit "$base/kit"
  make_sys "$base/sys"
  ( cd "$base" && env HOME="$base/home" DISPLAY=:99 WDB_SYSFS_ROOT="$base/sys" WDB_STAGE2_LOGROOT="$base/home/wdb-logs" WDB_STAGE3_LOGROOT="$base/home/wdb-logs" \
      "$@" bash "$base/kit/$script" ${KIT_ARGS:-} > "$base/console.txt" 2>&1 < /dev/null )
  rc=$?; echo "$rc" > "$base/rc.txt"; echo "     ($name: $script exit $rc)"
}
rundir_of() { ls -d "$W/$1/home/wdb-logs/$2"-*/ 2>/dev/null | head -1 | sed 's:/$::'; }

new_steps="layer_knobs window_check smoke_afr_deferred_d2 smoke_afr_deferred_d0 smoke_afr_xfer smoke_afr_gpuload smoke_afr_tp_dmabuf smoke_afr_tp_hostptr smoke_afr_tp_memcpy smoke_afr_pq_app smoke_afr_pq_own smoke_mirror_iso smoke_afr_iso_both smoke_afr_iso_owner present_probe smoke_afr_fullsize_b smoke_afr_fullsize_ab"

# ---- all good (started with --with-isolation: ruling 62 keeps the isolation steps off without it) -------------------------------------
KIT_ARGS=--with-isolation run_case good run_stage2.sh
r=$(rundir_of good stage2)
[ -n "$r" ] || { echo "FAIL good: no run directory"; cat "$W/good/console.txt" | tail -20; exit 1; }
has "good: --with-isolation prints the first warning line" "WARNING: the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines on 2026-11-20 (ruling 62)." "$W/good/console.txt"
has "good: --with-isolation prints the second warning line" "WARNING: run it only attended, on a machine whose owner agrees" "$W/good/console.txt"
has "good: facts.txt records --with-isolation" "with_isolation=1" "$r/facts.txt"
has "good: RUN (c) carries the warning" "WARNING: the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines" "$r/NEXT_STEPS.txt"
for s in $new_steps; do check "good: step $s ok" ok "$(row "$s" "$r")"; done
for s in recon install vkcheck smoke_afr_both smoke_afr_owner_ab vkcube_afr xfer_probe xfer_select xfer_bench; do
  case $s in vkcube_afr) check "good: step $s skipped (no vkcube in the container)" SKIPPED "$(row "$s" "$r")" ;; xfer_bench) ;; *) check "good: existing step $s ok" ok "$(row "$s" "$r")" ;; esac
done
has "good: probe meaning" "ruling 22 holds on this driver" "$r/summary.txt"
hasre "good: deferred block depth 2" "depth 2 +depth=2 pt=on frames=" "$r/summary.txt"
hasre "good: deferred block depth 0" "depth 0 +depth=0 pt=off frames=" "$r/summary.txt"
has "good: records queued" "records queued (FIFO size after each enqueue, 1/2/3/4+)=" "$r/summary.txt"
has "good: late results counted" "AFR_LATE_RESULT lines" "$r/summary.txt"
has "good: transport rung forced" "hostptr    verify run: transport=hostptr" "$r/summary.txt"
has "good: transport handover times as bucket edges" "handover_ms p50<=" "$r/summary.txt"
hasnt "good: no speed from a histogram bucket edge" "MB_per_s at p50" "$r/summary.txt"
has "good: full-size block" "extent=2560x1440 (asked for 2560x1440) frames=300 MB_per_frame=14.06" "$r/summary.txt"
has "good: xfer block" "xfer=on xfer_cbs=" "$r/summary.txt"
has "good: pacer line" "AFR_PACE mode=auto" "$r/summary.txt"
has "good: the GPU-bound pacer step meters (hr_*, img_*)" "afr-gpuload          AFR_PACE mode=auto" "$r/summary.txt"
has "good: the host leg is reported (pre-mortem 7)" "handover_host_leg_us p50=60 p99=90 max=120 (worst process, exact)" "$r/summary.txt"
has "good: the pacer's image cadence (img_*)" "AFR_PACE images on screen (img_*): n=" "$r/summary.txt"
has "good: the pacer's learnt estimator (hr_*)" "AFR_PACE learnt (hr_*, at the last reset): I_us=6222 svc_a_us=12445 svc_b_us=11526" "$r/summary.txt"
has "good: latency line" "AFR_LAT frames=" "$r/summary.txt"
has "good: xfer_select judges the exporter by its flags" "ok: dmabuf exporter type 5 is cached system memory (HV|HC|HCH)" "$r/step-xfer_select.log"
has "good: xfer_probe notes the memory types" "memory types p/c: dmabuf b2a 3/3" "$r/summary.txt"
has "good: the address space (RADV's answer)" "address_space: bda_replay=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS vm_basis=replay: one shared VA space (the RADV answer" "$r/summary.txt"
has "good: own queue line quoted" "present queue own" "$r/summary.txt"
has "good: isolation answer" "A D3D12 game CAN run AFR on this one card" "$r/summary.txt"
hasre "good: knob listed" "WDB_AFR_REPORT +listed" "$r/summary.txt"
for k in WDB_AFR_PACE_POLICY WDB_AFR_DEPSYNC WDB_AFR_AUDIT WDB_AFR_PROFILE WDB_TEST_REPLAY_PROBE WDB_LIVE WDB_AFR_SCREEN; do
  hasre "good: wave 3 / 4 knob $k listed" "$k +listed" "$r/summary.txt"
done
has "good: manual (a) game, both then owner" "WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab WDB_PROCESS=<Game>.exe WDB_LOG_DIR=$r/g1-dx11-both" "$r/NEXT_STEPS.txt"
has "good: manual (a) owner" "WDB_LOG_DIR=$r/g1-dx11-owner" "$r/NEXT_STEPS.txt"
has "good: manual (a) Proton 10.0" 'Force "Proton 10.0-4"' "$r/NEXT_STEPS.txt"
has "good: manual (b) measure only" "WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_AFR_REPORT=1" "$r/NEXT_STEPS.txt"
has "good: manual (c) isolation line" "WDB_TEST_ISOLATE=got WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=$r/g3-d3d12-iso" "$r/NEXT_STEPS.txt"
hasnt "good: no WDB_TEST_B_EXEC in a game line" "WDB_TEST_B_EXEC=full WDB_AFR" "$r/NEXT_STEPS.txt"
check "good: iso verdict file" yes "$(cut -d' ' -f1 "$r/iso-afr-both.verdict")"
for t in dmabuf hostptr memcpy; do [ -d "$r/smoke-afr-tp-$t-full" ] && echo "ok   good: dir smoke-afr-tp-$t-full" || { echo "FAIL good: no smoke-afr-tp-$t-full"; fail=1; }; done
# --finish (needs python for REPORT.md: install it when the image has none)
command -v python3 >/dev/null 2>&1 || { apt-get update -qq >/dev/null 2>&1 && apt-get install -y -qq python3-minimal >/dev/null 2>&1; }
if command -v python3 >/dev/null 2>&1; then
  ( cd "$W/good" && env HOME="$W/good/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/good/sys" WDB_STAGE2_LOGROOT="$W/good/home/wdb-logs" bash "$W/good/kit/run_stage2.sh" --finish "$r" > "$W/good/finish.txt" 2>&1 )
  has "good: --finish wrote REPORT.md" "REPORT.md written: **Verdict" "$W/good/finish.txt"
  [ -s "$r/REPORT.md" ] && echo "ok   good: REPORT.md exists" || { echo "FAIL good: no REPORT.md"; fail=1; }
  tar -tzf "$W/good/home/wdb-logs/$(basename "$r").tar.gz" 2>/dev/null | grep -q REPORT.md && echo "ok   good: REPORT.md is in the archive" || { echo "FAIL good: REPORT.md not in the archive"; fail=1; }
  # --finish of a run directory outside the log root: the archive is written beside it, not in the default log root
  mkdir -p "$W/good/elsewhere"; cp -R "${r%/}" "$W/good/elsewhere/"; rm -f "$W/good/home/wdb-logs/$(basename "$r").tar.gz"
  ( cd "$W/good" && env HOME="$W/good/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/good/sys" WDB_STAGE2_LOGROOT="$W/good/home/wdb-logs" bash "$W/good/kit/run_stage2.sh" --finish "$W/good/elsewhere/$(basename "${r%/}")" > "$W/good/finish2.txt" 2>&1 )
  [ -s "$W/good/elsewhere/$(basename "${r%/}").tar.gz" ] && echo "ok   good: --finish writes the archive beside the run directory" || { echo "FAIL good: no archive beside the run directory: $(cat "$W/good/finish2.txt" | tail -3)"; fail=1; }
  [ ! -e "$W/good/home/wdb-logs/$(basename "${r%/}").tar.gz" ] && echo "ok   good: --finish left the default log root alone" || { echo "FAIL good: --finish wrote to the default log root"; fail=1; }
else
  echo "note: no python3 in the container: --finish / REPORT.md not exercised here"
fi

# ---- ruling 62: the default run (no --with-isolation), with WDB_TEST_ISOLATE=got inherited from the caller's environment -----------------
run_case noisoflag run_stage2.sh WDB_TEST_ISOLATE=got
r=$(rundir_of noisoflag stage2)
[ -n "$r" ] || { echo "FAIL noisoflag: no run directory"; tail -20 "$W/noisoflag/console.txt"; exit 1; }
for s in smoke_mirror_iso smoke_afr_iso_both smoke_afr_iso_owner; do
  check "noisoflag: $s SKIPPED (not failed, not passed)" SKIPPED "$(row "$s" "$r")"
  has "noisoflag: $s gives the reason" "is off by default (ruling 62: it reset two machines on 2026-11-20); start the kit with --with-isolation" "$r/step-$s.log"
done
check "noisoflag: the run exits 0 (the skips are expected)" 0 "$(cat "$W/noisoflag/rc.txt")"
has "noisoflag: the summary says isolation is off" "isolation: off (ruling 62)" "$r/summary.txt"
has "noisoflag: the inherited variable was removed" "note: WDB_TEST_ISOLATE=got from the environment was removed (ruling 62" "$r/summary.txt"
hasnt "noisoflag: no warning lines without the option" "WARNING: the one-card isolation mode" "$W/noisoflag/console.txt"
hasnt "noisoflag: facts.txt does not record the option" "with_isolation=1" "$r/facts.txt"
if grep -rlq 'MIRROR_ISOLATE ' "$r" 2>/dev/null; then echo "FAIL noisoflag: a step ran with WDB_TEST_ISOLATE=got: $(grep -rl 'MIRROR_ISOLATE ' "$r" | head -3)"; fail=1
else echo "ok   noisoflag: no step ran with WDB_TEST_ISOLATE=got (no MIRROR_ISOLATE line in the run directory)"; fi
has "noisoflag: RUN (c) is skipped with the reason" "RUN (c): SKIPPED: the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default (ruling 62" "$r/NEXT_STEPS.txt"
hasnt "noisoflag: no isolation game line" "WDB_TEST_ISOLATE=got WDB_TEST_SAME_DEVICE=1" "$r/NEXT_STEPS.txt"
[ -f "$r/iso-afr-both.verdict" ] && { echo "FAIL noisoflag: an isolation verdict was written"; fail=1; } || echo "ok   noisoflag: no isolation verdict"
has "noisoflag: the isolation block says not run" "not run: the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default" "$r/summary.txt"

# ---- a layer without the new knobs -------------------------------------------------------------------------------------------------
run_case noknobs run_stage2.sh FAKE_NO_KNOBS="WDB_AFR_REPORT WDB_AFR_PRESENT_QUEUE WDB_AFR_LATENCY"
r=$(rundir_of noknobs stage2)
check "noknobs: pq app skipped" SKIPPED "$(row smoke_afr_pq_app "$r")"
check "noknobs: pq own skipped" SKIPPED "$(row smoke_afr_pq_own "$r")"
has "noknobs: the reason names the knob" "does not list WDB_AFR_PRESENT_QUEUE" "$r/step-smoke_afr_pq_own.log"
check "noknobs: deferred still runs" ok "$(row smoke_afr_deferred_d2 "$r")"
hasre "noknobs: summary says not listed" "WDB_AFR_REPORT +NOT listed" "$r/summary.txt"
has "noknobs: manual (b) is skipped with the reason" "does not list WDB_AFR_REPORT" "$r/NEXT_STEPS.txt"
hasnt "noknobs: no (b) launch line" "WDB_AFR_REPORT=1 WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe" "$r/NEXT_STEPS.txt"

# ---- a surface that is not the size asked for -------------------------------------------------------------------------------------
run_case badext run_stage2.sh FAKE_EXTENT_BAD=1
r=$(rundir_of badext stage2)
check "badext: window_check FAILs" FAIL "$(row window_check "$r")"
check "badext: full-size b FAILs" FAIL "$(row smoke_afr_fullsize_b "$r")"
check "badext: transport full-size FAILs" FAIL "$(row smoke_afr_tp_dmabuf "$r")"
has "badext: loud warning in the step log" "THE SURFACE DID NOT GIVE THE REQUESTED SIZE" "$r/step-window_check.log"
has "badext: loud warning in the summary" "WARNING: THE SURFACE DID NOT GIVE THE REQUESTED SIZE" "$r/summary.txt"
has "badext: full-size block flags it" "EXTENT MISMATCH" "$r/summary.txt"

# ---- isolation does not engage -------------------------------------------------------------------------------------------------------
KIT_ARGS=--with-isolation run_case noiso run_stage2.sh FAKE_NO_ISO=1
r=$(rundir_of noiso stage2)
check "noiso: afr iso both FAILs" FAIL "$(row smoke_afr_iso_both "$r")"
check "noiso: verdict" no "$(cut -d' ' -f1 "$r/iso-afr-both.verdict")"
has "noiso: plain answer" "A D3D12 game can NOT be shown to run AFR on this one card" "$r/summary.txt"
has "noiso: manual (c) not recommended" "NOT RECOMMENDED" "$r/NEXT_STEPS.txt"

# ---- the transport runs on another rung than the forced one ----------------------------------------------------------------------------
run_case rung run_stage2.sh FAKE_TRANSPORT_LIVE=hostptr
r=$(rundir_of rung stage2)
check "rung: forced dmabuf that ran on hostptr FAILs on one card" FAIL "$(row smoke_afr_tp_dmabuf "$r")"
check "rung: forced hostptr is fine" ok "$(row smoke_afr_tp_hostptr "$r")"
check "rung: forced memcpy that ran on hostptr FAILs" FAIL "$(row smoke_afr_tp_memcpy "$r")"

# ---- one RTX 5080: the driver fact, the RADV-only steps skip with their reason, a forced rung the driver cannot do ------------------------------
KIT_ARGS=--with-isolation run_nv nv run_stage2.sh FAKE_NV_NODMABUF=1 FAKE_XID=1
r=$(rundir_of nv stage2)
[ -n "$r" ] || { echo "FAIL nv: no run directory"; tail -20 "$W/nv/console.txt"; exit 1; }
has "nv: summary names the vendor" "gpu_vendor: nvidia" "$r/summary.txt"
has "nv: summary names the driver, its source and the version" 'vulkan_driver: nvidia (source: vkcheck; driverID 4, driverName "NVIDIA"' "$r/summary.txt"
has "nv: summary has the driver version" "driver_version: 580.95.05" "$r/summary.txt"
has "nv: summary says the kernel modules are open" "nvidia_kernel_modules: open" "$r/summary.txt"
has "nv: summary has the nvidia-smi line" "nvidia_smi: driver_version" "$r/summary.txt"
has "nv: summary says what the skipped isolation means" "is the layer's own decision, shown by MIRROR_TOPOLOGY" "$r/summary.txt"
has "nv: facts.txt has the driver" "gpu_driver=nvidia" "$r/facts.txt"
has "nv: gpu_mode counts the RTX 5080" "gpu_mode: single (auto; discrete GPUs detected: 1)" "$r/summary.txt"
for s in smoke_mirror_iso smoke_afr_iso_both smoke_afr_iso_owner; do
  check "nv: $s SKIPPED, not FAIL" SKIPPED "$(row "$s" "$r")"
  has "nv: $s reason" "RADV specific" "$r/step-$s.log"
done
has "nv: skip reason carries the BDA sentence" "every D3D12 game through vkd3d-proton, and DXVK 2.7+" "$r/step-smoke_afr_iso_both.log"
check "nv: vkcheck ok" ok "$(row vkcheck "$r")"
check "nv: xfer_select records the answer, no RADV expectation" ok "$(row xfer_select "$r")"
has "nv: xfer_select says unavailable" "UNAVAILABLE on this driver (nvidia): dmabuf=fail" "$r/step-xfer_select.log"
check "nv: xfer_probe: a dmabuf that cannot be set up is not a failure" ok "$(row xfer_probe "$r")"
has "nv: xfer_probe says unavailable" "UNAVAILABLE on this driver (nvidia): dmabuf" "$r/step-xfer_probe.log"
check "nv: forced dmabuf is SKIPPED as unavailable, not FAIL" SKIPPED "$(row smoke_afr_tp_dmabuf "$r")"
has "nv: forced dmabuf reason" "the dmabuf rung is unavailable on this driver (nvidia)" "$r/step-smoke_afr_tp_dmabuf.log"
check "nv: forced hostptr is fine" ok "$(row smoke_afr_tp_hostptr "$r")"
check "nv: forced memcpy is fine" ok "$(row smoke_afr_tp_memcpy "$r")"
check "nv: present_probe runs unchanged" ok "$(row present_probe "$r")"
check "nv: the shared steps run unchanged (deferred)" ok "$(row smoke_afr_deferred_d2 "$r")"
check "nv: the shared steps run unchanged (xfer variant)" ok "$(row smoke_afr_xfer "$r")"
check "nv: the shared steps run unchanged (full-size)" ok "$(row smoke_afr_fullsize_b "$r")"
check "nv: kernel step ok" ok "$(row kernel "$r")"
has "nv: the kernel README counts the nvidia and Xid lines" "nvidia lines: 2; Xid lines: 1" "$r/kernel/README.txt"
has "nv: the summary shouts about the Xid" "!!! NVIDIA Xid in dmesg" "$r/summary.txt"
has "nv: manual (c) says not possible" "NOT POSSIBLE on this driver" "$r/NEXT_STEPS.txt"
# stage 0 on the same machine: the inventory kit decides the driver and counts the card too (its own bin tools are not stand-ins here, so
# those steps skip or fail; only the header and the mode are judged)
run_nv nv0 run_stage0.sh
r0=$(rundir_of nv0 stage0)
[ -n "$r0" ] || { echo "FAIL nv0: no run directory"; tail -20 "$W/nv0/console.txt"; exit 1; }
has "nv0: stage 0 names the driver" 'vulkan_driver: nvidia (source: vkcheck' "$r0/summary.txt"
has "nv0: stage 0 counts the RTX 5080" "gpu_mode: single (auto; discrete GPUs detected: 1)" "$r0/summary.txt"
run_nv nvclean run_stage2.sh
r2=$(rundir_of nvclean stage2)
hasnt "nvclean: no Xid shout without an Xid" "NVIDIA Xid" "$r2/summary.txt"
check "nvclean: forced dmabuf runs when the driver can do it" ok "$(row smoke_afr_tp_dmabuf "$r2")"
check "nvclean: xfer_select passes with NVIDIA's cached exporter (type 3)" ok "$(row xfer_select "$r2")"
has "nvclean: xfer_select judges type 3 by its flags" "ok: dmabuf exporter type 3 is cached system memory (HV|HC|HCH)" "$r2/step-xfer_select.log"
has "nvclean: the address space (ruling 32: NVIDIA by driver rule)" "address_space: bda_replay=no/not_probed vm_basis=driver_rule: one shared VA space, by driver rule" "$r2/summary.txt"
hasnt "nvclean: driver rule is not read as the probe's confirmation" "one shared VA space, confirmed" "$r2/summary.txt"
# a write-combined exporter (type 2, HV|HC without HCH) is not the cached exporter the layer must choose, on any driver
run_nv nvwc run_stage2.sh FAKE_XFER_PTYPE=2
r3=$(rundir_of nvwc stage2)
check "nvwc: xfer_select FAILs on a write-combined exporter" FAIL "$(row xfer_select "$r3")"
has "nvwc: the reason names the flags" "dmabuf exporter type 2 is HV|HC, expected HOST_VISIBLE and HOST_CACHED" "$r3/step-xfer_select.log"
run_case radvdl run_stage2.sh FAKE_XFER_PTYPE=4
r4=$(rundir_of radvdl stage2)
check "radvdl: xfer_select FAILs on a device-local exporter" FAIL "$(row xfer_select "$r4")"
# kit-f 2026-11-18: the stage scripts ended with exit 0 whatever the steps said; the exit status now follows them (as run_chaos.sh's)
check "exit status: a run with a FAIL step exits 1" 1 "$(cat "$W/radvdl/rc.txt")"
check "exit status: the all-good run exits 0 (SKIPPED rows are not failures)" 0 "$(cat "$W/good/rc.txt")"
has "exit status: the console names the failed step" "run_stage2: exit 1: step(s) FAIL, TIMEOUT or CRASHED: xfer_select" "$W/radvdl/console.txt"

# ---- the two-card kit, rehearsal on this one card -----------------------------------------------------------------------------------------
KIT_ARGS=--rehearse run_case rehearse run_stage3.sh
r=$(rundir_of rehearse stage3)
if [ -n "$r" ]; then
  for s in layer_knobs window_check smoke_afr_deferred_d2 smoke_afr_deferred_d0 smoke_afr_xfer smoke_afr_tp_dmabuf smoke_afr_tp_hostptr smoke_afr_tp_memcpy smoke_afr_pq_app smoke_afr_pq_own; do
    check "rehearse: step $s ok" ok "$(row "$s" "$r")"
  done
  has "rehearse: deferred block in the summary" "Deferred present" "$r/summary.txt"
  has "rehearse: transport block in the summary" "Transport rungs" "$r/summary.txt"
  hasnt "rehearse: no isolation block on two cards" "Single-card isolation" "$r/summary.txt"
else
  echo "FAIL rehearse: no run directory"; tail -20 "$W/rehearse/console.txt"; fail=1
fi

# ---- the two-card kit on a fake two-card tree (the layer's lines from the stand-ins, vkcube's from a real Vulkan 1.0 log) ------------
run_dual dual WDB_STAGE3_SKIP=probe_p2p,shadow FAKE_GPULOAD_P50=4000
r=$(rundir_of dual stage3)
if [ -n "$r" ]; then
  check "dual: mode" "dual" "$(sed -n 's/^mode=//p' "$r/ab.env")"
  check "dual: the first check ran" ok "$(row afr_alive "$r")"
  check "dual: vkcheck_afr ok" ok "$(row vkcheck_afr "$r")"
  # rehearsal F2: the learn and play lines of TWO_CARD_DAY row 22 are printed (G5-G7), with WDB_ENABLE=1 and log directories in the run
  has "dual: G5 learn line" "WDB_AFR_VERIFY=1 WDB_AFR_LEARN=1 WDB_AFR_LEARN_OUT=$r/g5-learn/Darktide.profile WDB_LOG_DIR=$r/g5-learn" "$W/dual/console.txt"
  has "dual: G6 play line" "WDB_AFR_PROFILE=$r/g5-learn/Darktide.profile WDB_AFR_AUDIT=61 WDB_LOG_DIR=$r/g6-play-profile" "$W/dual/console.txt"
  check "dual: G5-G7 lines load the layer" 3 "$(grep -E 'WDB_LOG_DIR=[^ ]*/g[567]-' "$W/dual/console.txt" | grep -c '^WDB_ENABLE=1 ')"
  has "dual: console says AFR is alive on two cards" "AFR ON TWO CARDS (first check): ALIVE" "$W/dual/console.txt"
  hasre "dual: gate 0 PASS" "^AFR alive on two cards \(first\) +PASS" "$r/summary.txt"
  check "dual: afr_alive runs before every probe" 1 "$(awk '$1 == "afr_alive" {a = NR} $1 == "probe_bda" {b = NR} END {print (a && b && a < b) ? 1 : 0}' "$r/summary.txt")"
  check "dual: probe_p2p runs after the AFR and mirror steps" 1 "$(awk '$1 == "smoke_mirror" {a = NR} $1 == "probe_p2p" {b = NR} END {print (a && b && a < b) ? 1 : 0}' "$r/summary.txt")"
  check "dual: WDB_STAGE3_SKIP" SKIPPED "$(row probe_p2p "$r")"
  has "dual: WDB_STAGE3_SKIP reason" "skipped by WDB_STAGE3_SKIP" "$r/summary.txt"
  check "dual: vkcube (Vulkan 1.0, replay=skipped) under AFR passes on two cards" ok "$(row vkcube_afr "$r")"
  check "dual: vkcube (Vulkan 1.0) under mirror passes on two cards" ok "$(row vkcube_mirror "$r")"
  has "dual: vkcube says replay was not probed" "bda replay not probed" "$r/step-vkcube_afr.log"
  check "dual: timed full-size step at the default log level" 1 "$(grep -c 'WDB_LOG_LEVEL=info' "$r/step-smoke_afr_big_owner.log")"
  check "dual: the verify step keeps debug" 1 "$(grep -c 'WDB_LOG_LEVEL=debug' "$r/step-smoke_afr_big_both.log")"
  hasre "dual: full-size gate shows the surface" "^handover time at full size +PASS .*surface 2560x1440" "$r/summary.txt"
  # 2026-11-23: the gate and the legs line took the worst process of the step (afr_gpuload, p99 above the gate's own 8300 us) and said PASS
  hasre "dual: full-size gate judges the afr_fullsize process" "^handover time at full size +PASS .*afr_fullsize \(wdb_smoke-[0-9]+\): p50=1200 us p99=3600 us;" "$r/summary.txt"
  hasre "dual: ... and names the other processes as what they are" "^handover time at full size .*not judged .*afr_gpuload p50=4000 p99=12000, afr_gamelike p50=150 p99=450 us;" "$r/summary.txt"
  hasre "dual: legs line per process, afr_fullsize" "handover legs avg us \(afr_fullsize\): total=1200 queued=5 b_render=600 b_copyout=300 after_b=30 copyin=300 xfer=600" "$r/summary.txt"
  hasre "dual: legs line per process, afr_gpuload" "handover legs avg us \(afr_gpuload\): total=4000 " "$r/summary.txt"
  hasnt "dual: no legs line that mixes processes" "; worst process)" "$r/summary.txt"
  check "dual: kernel log copied before a cross-card step" 1 "$(grep -c '^\[pre-afr_alive\] dmesg' "$r/kernel/README.txt")"
  check "dual: AER counters of A at the start" "0000:03:00.0 0 0 0" "$(grep '^0000:03:00.0 ' "$r/kernel/aer-start.txt")"
  check "dual: AER counters of B before a cross-card step" "0000:07:00.0 1 0 0" "$(grep '^0000:07:00.0 ' "$r/kernel/aer-pre-afr_alive.txt")"
  hasre "dual: kernel gate shows the AER increase" "^kernel log clean .*AER counter increase: correctable=0 nonfatal=0 fatal=0" "$r/summary.txt"
  hasre "dual: B's runtime PM is reported" "^card B runtime PM \(BACO\) +WARN +B power/control=auto" "$r/summary.txt"
  # (the stand-in steps end before the 1 s link sampler's first sample; link_dist is tested in test-kit-twocard.sh)
  hasre "dual: power and link of both cards before a cross-card step" "before afr_alive: A runtime_status=active power_state=D0 .*; B runtime_status=active power_state=D0" "$r/power-before-steps.txt"
  check "dual: no .running left" 0 "$(ls "$r/.running" 2>/dev/null | wc -l | tr -d ' ')"
  # a machine that hung in probe_p2p: the boot id changed; --finish marks the step CRASHED and the DESIGN gate FAILs
  c=$W/dual-crash; rm -rf "$c"; cp -R "$r" "$c"
  sed -i '/^probe_p2p /d; /^=== Decision table/,$d' "$c/summary.txt"
  printf 'step=probe_p2p\nstart=%s\nboot_id=00000000-dead-beef-0000-000000000000\n' "$(date +%s)" > "$c/.running"
  ( cd "$W/dual" && env HOME="$W/dual/home" WDB_SYSFS_ROOT="$W/dual/sys" WDB_STAGE3_LOGROOT="$W/dual/home/wdb-logs" bash "$W/dual/kit/run_stage3.sh" --finish "$c" > "$W/dual-crash.txt" 2>&1 < /dev/null )
  check "crash: the hung step is CRASHED" CRASHED "$(row probe_p2p "$c")"
  hasre "crash: the DESIGN gate FAILs, not NOT RUN" "^B's slot: P2P or >= x8 \(DESIGN\) +FAIL" "$c/summary.txt"
  has "crash: the console shows the decision table" "=== Decision table" "$W/dual-crash.txt"
  # --resume: the steps without a row run again into the same directory, the others not
  c=$W/dual-resume; rm -rf "$c"; cp -R "$r" "$c"
  sed -i '/^smoke_afr_owner_a /d; /^kernel /d; /^=== Decision table/,$d; /^finished:/d' "$c/summary.txt"
  printf 'step=smoke_afr_owner_a\nstart=%s\nboot_id=00000000-dead-beef-0000-000000000000\n' "$(date +%s)" > "$c/.running"
  ( cd "$W/dual" && env HOME="$W/dual/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/dual/sys" WDB_STAGE3_LOGROOT="$W/dual/home/wdb-logs" PATH="$W/dual/standin/bin:$PATH" bash "$W/dual/kit/run_stage3.sh" --resume "$c" > "$W/dual-resume.txt" 2>&1 < /dev/null )
  check "resume: the crashed step got its CRASHED row" CRASHED "$(row smoke_afr_owner_a "$c")"
  check "resume: steps with a row are not run again" 1 "$(awk '$1 == "afr_alive"' "$c/summary.txt" | wc -l | tr -d ' ')"
  check "resume: a step without a row ran" ok "$(row kernel "$c")"
  # --rerun (TWO_CARD_DAY section 4, rehearsal F1): a TIMEOUT step runs again alone; a WDB_STAGE3_SKIP row does not block --resume
  c=$W/dual-rerun; rm -rf "$c"; cp -R "$r" "$c"
  sed -i '/^=== Decision table/,$d; /^finished:/d; s/^afr_alive .*/afr_alive                TIMEOUT  124   240    hit the 240s step limit/' "$c/summary.txt"
  sed -i 's/^kernel .*/kernel                   SKIPPED  77    0      skipped by WDB_STAGE3_SKIP/' "$c/summary.txt"
  ( cd "$W/dual" && env HOME="$W/dual/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/dual/sys" WDB_STAGE3_LOGROOT="$W/dual/home/wdb-logs" PATH="$W/dual/standin/bin:$PATH" bash "$W/dual/kit/run_stage3.sh" --rerun afr_alive "$c" > "$W/dual-rerun.txt" 2>&1 < /dev/null )
  check "rerun: the TIMEOUT step ran again" ok "$(row afr_alive "$c")"
  check "rerun: it has one row" 1 "$(awk '$1 == "afr_alive"' "$c/summary.txt" | wc -l | tr -d ' ')"
  check "rerun: the old step log is kept" 1 "$(ls "$c/step-afr_alive.log.prev" 2>/dev/null | wc -l | tr -d ' ')"
  # step rows only: the decision table written again at the end has its own "kernel log clean" line ($1 = kernel)
  check "rerun: no other step ran (the skip row went, kernel has no row)" "" "$(sed '/^=== Decision table/,$d' "$c/summary.txt" | awk '$1 == "kernel" {print $2}' | head -1)"
  check "rerun: other rows untouched" ok "$(row smoke_afr_owner_b "$c")"
  ( cd "$W/dual" && env HOME="$W/dual/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/dual/sys" WDB_STAGE3_LOGROOT="$W/dual/home/wdb-logs" PATH="$W/dual/standin/bin:$PATH" bash "$W/dual/kit/run_stage3.sh" --rerun no_such_step "$c" > "$W/dual-rerun-bad.txt" 2>&1 < /dev/null; echo $? > "$W/dual-rerun-bad.rc" )
  check "rerun: an unknown step is refused" 2 "$(cat "$W/dual-rerun-bad.rc")"
  ( cd "$W/dual" && env HOME="$W/dual/home" DISPLAY=:99 WDB_SYSFS_ROOT="$W/dual/sys" WDB_STAGE3_LOGROOT="$W/dual/home/wdb-logs" PATH="$W/dual/standin/bin:$PATH" bash "$W/dual/kit/run_stage3.sh" --resume "$c" > "$W/dual-rerun-resume.txt" 2>&1 < /dev/null )
  check "resume after a skip row: the skipped step ran" ok "$(row kernel "$c")"
else
  echo "FAIL dual: no run directory"; tail -30 "$W/dual/console.txt"; fail=1
fi

# the afr_fullsize process's own p99 above the rule of thumb (8300 us): WARN, not PASS
run_dual dualslow WDB_STAGE3_SKIP=probe_p2p,shadow,probe_bda,probe_hostshare,smoke_mirror,smoke_mirror_win FAKE_FULLSIZE_P50=3000
r=$(rundir_of dualslow stage3)
if [ -n "$r" ]; then
  hasre "dualslow: full-size gate WARNs above its own rule" "^handover time at full size +WARN .*afr_fullsize \(wdb_smoke-[0-9]+\): p50=3000 us p99=9000 us;" "$r/summary.txt"
else
  echo "FAIL dualslow: no run directory"; tail -30 "$W/dualslow/console.txt"; fail=1
fi

# a replay problem and a surface that is not full size, on two cards
run_dual dual2 WDB_STAGE3_SKIP=probe_p2p,shadow,probe_bda,probe_hostshare FAKE_BDA_REPLAY=no FAKE_REPLAY=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS FAKE_EXTENT_BAD=1
r=$(rundir_of dual2 stage3)
if [ -n "$r" ]; then
  check "dual2: a replay problem does not fail AFR (pattern b)" ok "$(row afr_alive "$r")"
  has "dual2: ... it is noted" "NOTE: bda_replay_b=no" "$r/step-afr_alive.log"
  check "dual2: a replay problem fails the bda mirror step" FAIL "$(row vkcheck_mirror "$r")"
  hasre "dual2: full-size gate VOID when the surface was not full size" "^handover time at full size +FAIL +VOID" "$r/summary.txt"
  check "dual2: the full-size step fails on the extent" FAIL "$(row smoke_afr_big_owner "$r")"
  check "dual2: run_stage3.sh exits 1 when a step failed" 1 "$(cat "$W/dual2/rc.txt")"
else
  echo "FAIL dual2: no run directory"; tail -30 "$W/dual2/console.txt"; fail=1
fi

# ---- the rehearsal on a mismatched pair: --chaos-pair ---------------------------------------------------------------------------------
# The ladder is run_chaos.sh's (the kit's stand-in above); the real script must take the options run_stage3.sh passes.
bash "$root/scripts/run_chaos.sh" --help > "$W/run_chaos-usage.txt" 2>&1
# The owner's pair (RTX 5080 + iGPU, two drivers): the layer knows chaos exec.
run_chaos chaos-cross cross
r=$(rundir_of chaos-cross stage3)
if [ -n "$r" ]; then
  check "chaos-cross: run_stage3.sh exits 0 when every step is ok or skipped" 0 "$(cat "$W/chaos-cross/rc.txt")"
  check "chaos-cross: mode" chaos "$(sed -n 's/^mode=//p' "$r/ab.env")"
  check "chaos-cross: A is the discrete card" 0000:01:00.0 "$(sed -n 's/^gpu_a=//p' "$r/ab.env")"
  check "chaos-cross: B is the integrated GPU" 0000:0e:00.0 "$(sed -n 's/^gpu_b=//p' "$r/ab.env")"
  check "chaos-cross: two drivers" cross "$(sed -n 's/^chaos_pair_driver=//p' "$r/facts.txt")"
  check "chaos-cross: the layer knows chaos exec" ok "$(row chaos_knobs "$r")"
  check "chaos-cross: AFR alive first" ok "$(row afr_alive "$r")"
  has "chaos-cross: console says AFR is alive on the pair" "AFR ON TWO CARDS (first check): ALIVE (REHEARSAL ON A MISMATCHED PAIR" "$W/chaos-cross/console.txt"
  has "chaos-cross: the run says what it is" "REHEARSAL ON A MISMATCHED PAIR (--chaos-pair)" "$r/summary.txt"
  for s in chaos_ladder vkcheck_afr smoke_afr_present_both smoke_afr_present_owner smoke_afr_tp_dmabuf smoke_afr_tp_hostptr smoke_afr_tp_memcpy vkcube_afr kernel; do
    check "chaos-cross: step $s ok" ok "$(row "$s" "$r")"
  done
  # the ladder is run_chaos.sh's: called once with the pair, the kit's tools, and only its Vulkan steps; the two-card steps it owns are not repeated
  check "chaos-cross: the ladder ran before afr_alive" 1 "$(awk '$1 == "chaos_ladder" {a = NR} $1 == "afr_alive" {b = NR} END {print (a && b && a < b) ? 1 : 0}' "$r/summary.txt")"
  has "chaos-cross: run_chaos.sh gets the pair" "--gpu-a 0000:01:00.0 --gpu-b 0000:0e:00.0" "$r/chaos-ladder/args.txt"
  has "chaos-cross: run_chaos.sh gets the ladder steps (c1_no_b on two drivers)" "--steps c1_bringup,c1_no_b,c2_mirror,c3_memory,c4_present,c5_afr_both,c6_afr_owner,c7_bda" "$r/chaos-ladder/args.txt"
  check "chaos-cross: ladder verdict recorded" yes "$(sed -n 's/^chaos_ladder_c5_afr_both=//p' "$r/facts.txt")"
  check "chaos-cross: the ladder's expected degrade is a fact" 2 "$(sed -n 's/^chaos_ladder_expected_degrades_c2_mirror=//p' "$r/facts.txt")"
  hasre "chaos-cross: the degrade gate says B degraded in c2, not 'never degraded'" "^B degrade recorded \(known limits\) +r:PASS +B degraded 2 time\(s\) in the ladder's c2_mirror" "$r/summary.txt"
  hasnt "chaos-cross: ... no 'B never degraded' line" "B never degraded" "$r/summary.txt"
  hasre "chaos-cross: the live rung is read from a step that ran" "live rung \(chosen\): [a-z]+ in (vkcheck-afr|smoke-afr-alive)" "$r/summary.txt"
  for s in vkcheck_mirror smoke_mirror smoke_mirror_win vkcube_mirror smoke_afr_both smoke_afr_both_aaab smoke_afr_owner_ab smoke_afr_owner_aaab smoke_afr_big_owner; do
    check "chaos-cross: $s is the ladder's" SKIPPED "$(row "$s" "$r")"
  done
  hasre "chaos-cross: an owned step names its ladder step" "^smoke_afr_both +SKIPPED .*owned by run_chaos.sh \(step chaos_ladder: c5_afr_both yes\)" "$r/summary.txt"
  for o in --steps --bin --gpu-a --gpu-b; do has "run_chaos.sh takes $o" "$o" "$W/run_chaos-usage.txt"; done
  for s in probe_p2p probe_bda shadow smoke_afr_big_both smoke_afr_xfer smoke_afr_deferred_d2 smoke_afr_pq_own probe_hostshare; do
    check "chaos-cross: $s is skipped (identical cards only)" SKIPPED "$(row "$s" "$r")"
  done
  hasre "chaos-cross: probe_p2p is skipped with its reason" "^probe_p2p +SKIPPED .*peer-DMA gates for B" "$r/summary.txt"
  has "chaos-cross: WDB_TEST_CHAOS=1 on the launch line" "WDB_TEST_CHAOS=1" "$r/step-smoke_afr_present_both.log"
  has "chaos-cross: small window" "--width 640 --height 360" "$r/step-smoke_afr_present_both.log"
  has "chaos-cross: wdb_smoke without bufferDeviceAddress (H11)" "--no-bda" "$r/step-smoke_afr_present_both.log"
  has "chaos-cross: exec=both verifies" "WDB_AFR_EXEC=both WDB_AFR_PATTERN=ab WDB_AFR_VERIFY=1" "$r/step-smoke_afr_present_both.log"
  has "chaos-cross: the transport steps have no full-size timed run" "chaos pair: no full-size timed run" "$r/summary.txt"
  hasnt "chaos-cross: no full-size transport run" "afr_fullsize" "$r/step-smoke_afr_tp_hostptr.log"
  hasre "chaos-cross: decision table says rehearsal" "^REHEARSAL ON A MISMATCHED PAIR: A 0000:01:00.0 \(nvidia\), B 0000:0e:00.0 \(amdgpu\), pair_driver=cross" "$r/summary.txt"
  hasre "chaos-cross: address replay SKIPPED on a cross-driver pair" "^address replay \(rung 7\) +SKIPPED +cross-driver pair" "$r/summary.txt"
  hasre "chaos-cross: speed claims SKIPPED" "^speed-up and handover timing +SKIPPED" "$r/summary.txt"
  hasre "chaos-cross: the AFR gates are r:PASS" "^AFR exec=both, tolerant verify +r:PASS" "$r/summary.txt"
  has "chaos-cross: second column set" "On two identical cards (the second column set" "$r/summary.txt"
  hasre "chaos-cross: exercised count" "^chaos gates exercised: [0-9]+ of 12" "$r/summary.txt"
  check "chaos-cross: recon runs (the report needs the machine facts)" ok "$(row recon "$r")"
  has "chaos-cross: the game launch lines carry the chaos variables" "WDB_TEST_CHAOS=1 WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:0e:00.0" "$r/NEXT_STEPS.txt"
else
  echo "FAIL chaos-cross: no run directory"; tail -30 "$W/chaos-cross/console.txt"; fail=1
fi

# The tester's pair (RX 9070 XT + iGPU, one driver): address replay is possible, so bda is part of the mirror steps and gate 'address replay' is judged.
run_chaos chaos-same same
r=$(rundir_of chaos-same stage3)
if [ -n "$r" ]; then
  check "chaos-same: one driver" same "$(sed -n 's/^chaos_pair_driver=//p' "$r/facts.txt")"
  check "chaos-same: chaos_knobs" ok "$(row chaos_knobs "$r")"
  check "chaos-same: chaos_ladder ok" ok "$(row chaos_ladder "$r")"
  has "chaos-same: one driver: no c1_no_b in the ladder" "--steps c1_bringup,c2_mirror,c3_memory,c4_present,c5_afr_both,c6_afr_owner,c7_bda" "$r/chaos-ladder/args.txt"
  hasre "chaos-same: address replay is judged (the ladder's c7_bda)" "^address replay \(rung 7\) +r:PASS" "$r/summary.txt"
  check "chaos-same: the AFR steps ok" ok "$(row smoke_afr_present_owner "$r")"
else
  echo "FAIL chaos-same: no run directory"; tail -30 "$W/chaos-same/console.txt"; fail=1
fi

# A layer that does not know chaos exec: the whole mode is skipped, once, with one reason.
run_chaos chaos-old cross FAKE_NO_KNOBS=WDB_TEST_CHAOS_B_MAX_MB
r=$(rundir_of chaos-old stage3)
if [ -n "$r" ]; then
  check "chaos-old: chaos_knobs SKIPPED" SKIPPED "$(row chaos_knobs "$r")"
  has "chaos-old: the reason names the missing knob" "lacks: WDB_TEST_CHAOS_B_MAX_MB" "$r/summary.txt"
  for s in chaos_ladder vkcheck_afr afr_alive smoke_afr_both smoke_afr_big_owner smoke_mirror vkcube_afr; do check "chaos-old: $s SKIPPED" SKIPPED "$(row "$s" "$r")"; done
  hasre "chaos-old: later steps say the mode is skipped as a whole" "^afr_alive +SKIPPED .*chaos mode skipped as a whole: this kit's layer does not know chaos exec" "$r/summary.txt"
  check "chaos-old: the reason is stated once as the mode line" 1 "$(grep -c '^chaos_mode: SKIPPED' "$r/summary.txt")"
  has "chaos-old: console says so" "CHAOS MODE SKIPPED:" "$W/chaos-old/console.txt"
  has "chaos-old: the decision table says so" "CHAOS MODE SKIPPED: this kit's layer does not know chaos exec" "$r/summary.txt"
  check "chaos-old: no chaos exec was ever launched" 0 "$(grep -l 'WDB_TEST_CHAOS=1' "$r"/step-smoke*.log 2>/dev/null | wc -l | tr -d ' ')"
  check "chaos-old: the kernel step is skipped too (nothing ran)" SKIPPED "$(row kernel "$r")"
  hasre "chaos-old: 0 gates exercised" "^chaos gates exercised: 0 of 12" "$r/summary.txt"
else
  echo "FAIL chaos-old: no run directory"; tail -30 "$W/chaos-old/console.txt"; fail=1
fi

# B degrades for a known limit of the pair (its memory budget): a WARN, recorded with its reason, not a FAIL.
run_chaos chaos-budget cross FAKE_CHAOS_DEGRADE=chaos_b_budget
r=$(rundir_of chaos-budget stage3)
if [ -n "$r" ]; then
  check "chaos-budget: afr_alive is not a FAIL" ok "$(row afr_alive "$r")"
  check "chaos-budget: AFR both is not a FAIL" ok "$(row smoke_afr_present_both "$r")"
  has "chaos-budget: the degrade is a WARN with its reason" "WARN: B degraded, a known limit of this pair: MIRROR_B_DEGRADED reason=chaos_b_budget" "$r/step-afr_alive.log"
  has "chaos-budget: noted in the row" "WARN B degraded reason=chaos_b_budget" "$r/summary.txt"
  hasre "chaos-budget: the degrade gate is a WARN" "^B degrade recorded \(known limits\) +r:WARN" "$r/summary.txt"
  hasre "chaos-budget: the first check says B degraded" "AFR ON TWO CARDS \(first check\): B DEGRADED before it owned a frame \(known limit of this pair: chaos_b_budget\)" "$W/chaos-budget/console.txt"
else
  echo "FAIL chaos-budget: no run directory"; tail -30 "$W/chaos-budget/console.txt"; fail=1
fi

# A degrade that is not a known limit stays a FAIL.
run_chaos chaos-error cross FAKE_CHAOS_DEGRADE=chaos_b_error
r=$(rundir_of chaos-error stage3)
if [ -n "$r" ]; then
  check "chaos-error: afr_alive FAILs on chaos_b_error" FAIL "$(row afr_alive "$r")"
  hasre "chaos-error: the first gate is r:FAIL" "^AFR alive on the pair \(first\) +r:FAIL" "$r/summary.txt"
else
  echo "FAIL chaos-error: no run directory"; tail -30 "$W/chaos-error/console.txt"; fail=1
fi

# A transport rung the pair cannot do: "unavailable on this pair", never a FAIL.
run_chaos chaos-nodmabuf cross FAKE_NV_NODMABUF=1
r=$(rundir_of chaos-nodmabuf stage3)
if [ -n "$r" ]; then
  check "chaos-nodmabuf: the dmabuf rung is SKIPPED, not FAIL" SKIPPED "$(row smoke_afr_tp_dmabuf "$r")"
  hasre "chaos-nodmabuf: ... as unavailable on this pair" "^smoke_afr_tp_dmabuf +SKIPPED .*unavailable on this pair" "$r/summary.txt"
  check "chaos-nodmabuf: the other rungs ran" ok "$(row smoke_afr_tp_hostptr "$r")"
  hasre "chaos-nodmabuf: the gate names the rung" "^transport, each rung forced +r:WARN +dmabuf=unavailable on this pair hostptr=ok memcpy=ok" "$r/summary.txt"
else
  echo "FAIL chaos-nodmabuf: no run directory"; tail -30 "$W/chaos-nodmabuf/console.txt"; fail=1
fi

# Never automatic: the same machine without the flag is a one-discrete-card run.
KIT_ARGS= run_chaos chaos-auto cross
r=$(rundir_of chaos-auto stage3)
if [ -n "$r" ]; then
  check "chaos-auto: without --chaos-pair the mode is not chaos" single "$(sed -n 's/^mode=//p' "$r/ab.env")"
  check "chaos-auto: no chaos step in the run" 0 "$(grep -c '^chaos_knobs' "$r/summary.txt")"
  check "chaos-auto: no chaos variable in any step" 0 "$(grep -l 'WDB_TEST_CHAOS=1' "$r"/step-*.log 2>/dev/null | wc -l | tr -d ' ')"
else
  echo "FAIL chaos-auto: no run directory"; tail -30 "$W/chaos-auto/console.txt"; fail=1
fi

# WDB_GPU_A / WDB_GPU_B name the cards.
run_chaos chaos-named cross WDB_GPU_A=01:00.0 WDB_GPU_B=0e:00.0
r=$(rundir_of chaos-named stage3)
if [ -n "$r" ]; then
  check "chaos-named: A by name" 0000:01:00.0 "$(sed -n 's/^gpu_a=//p' "$r/ab.env")"
  check "chaos-named: B by name" 0000:0e:00.0 "$(sed -n 's/^gpu_b=//p' "$r/ab.env")"
  has "chaos-named: the user's choice is recorded" "WDB_GPU_B (set by the user)" "$r/ab-decision.txt"
else
  echo "FAIL chaos-named: no run directory"; tail -30 "$W/chaos-named/console.txt"; fail=1
fi

[ "$fail" -eq 0 ] && echo "inner: PASS" || echo "inner: FAIL"
exit "$fail"
