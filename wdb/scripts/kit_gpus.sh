#!/usr/bin/env bash
# shellcheck disable=SC2034,SC2154  # a sourced library: the host script owns rundir, gpu_a and the variables it exports
# GPU detection and the driver fact of the run kits. Sourced (never run) by run_stage0.sh, run_stage1.sh, run_stage2.sh and run_stage3.sh,
# so it must sit next to them; scripts/test-kit-gpus.sh and test-kit-twocard.sh test it against fake sysfs trees (WDB_SYSFS_ROOT).
# Env (testing only): WDB_SYSFS_ROOT replaces /sys, WDB_PROC_ROOT replaces /proc.
#
# display_devices: display-class (0x03xxxx; an NVIDIA laptop's dGPU is 0x0302) PCI devices of AMD (0x1002), NVIDIA (0x10de) and Intel
# (0x8086), one line each:
#   "<bdf> <discrete|integrated> <vram bytes|-> <boot_vga 0|1> <why> <vendor amd|nvidia|intel> <device id 0x....>"
#   why: bridge | apu_id | vram | default | vendor
# Discrete vs integrated, from sysfs only, the first rule that applies wins:
#  AMD
#   1. The parent PCI bridge (the parent directory of `readlink -f /sys/bus/pci/devices/<bdf>`): a vendor-0x1002 PCIe switch port
#      (class 0x0604xx, the switch every RDNA board carries) means discrete; a vendor-0x1022 (AMD) bridge on bus 00 (the Raphael iGPU
#      sits behind the CPU's GPP bridge 0000:00:08.1), or a display device that is itself on bus 00, means integrated.
#      Caveat: a pre-RDNA discrete card plugged straight into the CPU's root port (also a 0x1022 bridge on bus 00) reads as integrated.
#   2. The device ID is in an APU list (Raphael 0x164e, Granite Ridge 0x13c0, Phoenix 0x15bf / 0x15c8, Rembrandt 0x1681, Cezanne 0x1638,
#      ...): integrated.
#   3. Fallback only: amdgpu's mem_info_vram_total below WDB_DISCRETE_MIN_VRAM_MIB (default 6144) is integrated (the iGPU's UMA carve-out
#      is 2-4 GiB, or 8-16 GiB when the BIOS is generous; the RX 9070 XT's board memory is 16 GiB, so the bridge rule is what protects a
#      large carve-out). An unreadable size (no amdgpu bound, e.g. vfio) counts as discrete, as before the iGPU existed.
#   boot_vga is NOT used: with the iGPU as the primary display it names the iGPU.
#  NVIDIA: always discrete (NVIDIA ships no iGPU; a laptop's NVIDIA part is a dGPU next to the Intel or AMD iGPU). Sysfs has no VRAM
#   size for it: the size field is "-" (nvidia-smi has it, see kit_nvidia_facts).
#  Intel: integrated, unless the device sits behind a PCIe bridge of its own vendor (0x8086, class 0x0604xx: the switch every Arc board
#   carries) and is not on bus 00. An iGPU is always on bus 00 (00:02.0). When unsure: integrated.
# The old AMD-only names stay (amd_display_devices, count_amd_gpus) because scripts/test-kit-gpus.sh pins their output.
kit_min_vram=6144
# Validates WDB_DISCRETE_MIN_VRAM_MIB once (call it at start-up): non-numeric falls back to the default with a WARN on stderr.
kit_init_min_vram() {
  kit_min_vram=6144
  [ -n "${WDB_DISCRETE_MIN_VRAM_MIB+x}" ] || return 0
  case $WDB_DISCRETE_MIN_VRAM_MIB in
    '' | *[!0-9]*) echo "WARN: WDB_DISCRETE_MIN_VRAM_MIB='$WDB_DISCRETE_MIN_VRAM_MIB' is not a non-negative integer (MiB); using the default 6144" >&2 ;;
    *) kit_min_vram=$((10#$WDB_DISCRETE_MIN_VRAM_MIB)) ;;
  esac
}

display_devices() {
  local d v c dev vram boot kind why real parent pbdf pv pc pbus dbus bdf vend
  for d in "${WDB_SYSFS_ROOT:-/sys}"/bus/pci/devices/*; do
    [ -r "$d/vendor" ] && [ -r "$d/class" ] || continue
    v=$(cat "$d/vendor" 2>/dev/null)
    c=$(cat "$d/class" 2>/dev/null)
    case $v:$c in 0x1002:0x03???? | 0x10de:0x03???? | 0x8086:0x03????) ;; *) continue ;; esac
    case $v in 0x1002) vend=amd ;; 0x10de) vend=nvidia ;; *) vend=intel ;; esac
    bdf=${d##*/}
    dev=$(cat "$d/device" 2>/dev/null)
    vram=$(cat "$d/mem_info_vram_total" 2>/dev/null)
    case $vram in '' | *[!0-9]*) vram=- ;; esac
    boot=$(cat "$d/boot_vga" 2>/dev/null)
    kind="" why=""
    dbus=""
    case $bdf in ????:??:??.?) dbus=${bdf#*:}; dbus=${dbus%%:*} ;; esac
    real=$(readlink -f "$d" 2>/dev/null)
    parent=${real%/*}
    pbdf=${parent##*/}
    pv="" pc="" pbus=""
    case $pbdf in
      ????:??:??.?)
        pv=$(cat "$parent/vendor" 2>/dev/null)
        pc=$(cat "$parent/class" 2>/dev/null)
        pbus=${pbdf#*:}
        pbus=${pbus%%:*}
        ;;
    esac
    case $vend in
      nvidia) kind=discrete why=vendor ;;
      intel)
        kind=integrated why=default
        case $pv:$pc in 0x8086:0x0604??) [ "$dbus" = 00 ] || { kind=discrete; why=bridge; } ;; esac
        [ "$kind" = discrete ] || [ "$dbus" != 00 ] || why=bridge
        ;;
      amd)
        # 1. parent bridge
        case $pv:$pc in
          0x1002:0x0604??) kind=discrete why=bridge ;;
        esac
        if [ -z "$kind" ]; then
          if [ "$pv" = 0x1022 ] && [ "$pbus" = 00 ]; then kind=integrated why=bridge
          elif [ "$dbus" = 00 ]; then kind=integrated why=bridge
          fi
        fi
        # 2. APU device IDs
        if [ -z "$kind" ]; then
          case $dev in
            0x164e | 0x13c0 | 0x15bf | 0x15c8 | 0x1681 | 0x1638 | 0x1636 | 0x164c | 0x150e | 0x1586 | 0x163f | 0x15dd | 0x15d8 | 0x15e7) kind=integrated why=apu_id ;;
          esac
        fi
        # 3. VRAM size, fallback only
        if [ -z "$kind" ]; then
          if [ "$vram" = - ]; then kind=discrete why=default
          elif [ "$vram" -lt $((kit_min_vram * 1048576)) ]; then kind=integrated why=vram
          else kind=discrete why=vram
          fi
        fi
        ;;
    esac
    printf '%s %s %s %s %s %s %s\n' "$bdf" "$kind" "$vram" "${boot:-0}" "$why" "$vend" "${dev:--}"
  done
}

# The AMD devices only, five fields (the format before NVIDIA and Intel were listed).
# chaos_pick_b <A's BDF>: the chaos report's B. Prints "ok <B's BDF or empty>" or "skip <reason>". Chaos pairs A with a device of its own
# vendor or an AMD one (the iGPU the layer's chaos check was built around); B is the integrated candidate (a second discrete card is never
# chosen by accident), else the only other candidate. An Intel iGPU next to an AMD card is not a candidate. A B on another vendor's driver
# than A's (an NVIDIA A next to an AMD iGPU: A's ICD cannot see B, bring_up:gpu_b_not_found) is skipped until the cross-driver chaos work.
chaos_pick_b() {
  local list avend cands n gb bvend
  list=$(display_devices)
  avend=$(printf '%s\n' "$list" | awk -v a="${1:-}" '$1 == a {print $6; exit}')
  cands=$(printf '%s\n' "$list" | awk -v a="$avend" 'NF && ($6 == "amd" || $6 == a)')
  n=$(printf '%s\n' "$cands" | grep -c .)
  if [ "$n" -lt 2 ]; then echo "skip fewer than two display devices the chaos check supports ($n: the same vendor as A, or AMD)"; return 0; fi
  if [ -z "${1:-}" ]; then echo "skip two display devices but no discrete one to be A (WDB_GPU_A unset)"; return 0; fi
  gb=$(printf '%s\n' "$cands" | awk '$2 == "integrated" {print $1; exit}')
  if [ -n "$gb" ]; then
    bvend=$(printf '%s\n' "$cands" | awk -v b="$gb" '$1 == b {print $6; exit}')
  else
    bvend=$(printf '%s\n' "$cands" | awk -v a="$1" '$1 != a {print $6; exit}')
  fi
  if [ -n "$bvend" ] && [ "$bvend" != "$avend" ]; then
    echo "skip cross-driver pair: needs the chaos exec work (A $1 is $avend, B ${gb:-the other device} is $bvend; the layer's chaos mode accepts only a B on A's own driver today)"
    return 0
  fi
  echo "ok $gb"
}

amd_display_devices() { display_devices | awk '$6 == "amd" {print $1, $2, $3, $4, $5}'; }

# Number of discrete GPUs of any vendor (an enabled iGPU does not count: it must neither make gpu_mode=dual nor un-skip the two-GPU steps).
count_gpus() { display_devices | awk '$2 == "discrete" {n++} END {print n + 0}'; }
count_amd_gpus() { amd_display_devices | awk '$2 == "discrete" {n++} END {print n + 0}'; }

# kit_connected_by_card: "<bdf> <n>" for every PCI display device with n >= 1 connected connectors (which card drives the displays):
# <bdf>/drm/cardN/cardN-*/status reading "connected", the very files the layer's enumerate_gpus and meat3's sysfs_gpus count (ruling 53).
# The same reading as run_stage3.sh's connected_by_card.
kit_connected_by_card() {
  local sys=${WDB_SYSFS_ROOT:-/sys} d st
  for d in "$sys"/bus/pci/devices/*; do
    for st in "$d"/drm/card[0-9]*/card[0-9]*-*/status; do
      [ -r "$st" ] || continue
      [ "$(cat "$st" 2>/dev/null)" = connected ] && printf '%s\n' "${d##*/}"
    done
  done | sort | uniq -c | awk '{print $2, $1}'
}

# The BDF every launch line passes as WDB_GPU_A: empty unless more than one display device is present (then A must be named,
# because boot_vga can be the iGPU). Ruling 53, the one order the layer (choose_gpu_a), meat3 (choose_a) and run_stage3.sh choose_ab
# also use, among the discrete devices (display_devices' kind: its bridge / APU-id / VRAM rules above are what "discrete" means here,
# the Vulkan device type being unavailable before a run): the most connected display connectors (the card that drives the monitors),
# then boot_vga, then the lowest address. VRAM size is NOT in the order: two cards of different sizes are told apart by the display,
# not by memory (an earlier order put the larger card first and named the card without the monitor). boot_vga only breaks ties between
# discrete cards here; it never makes the iGPU A. tests/tools/test_pick_a_crosscheck.py pins the three implementations together.
gpu_a_bdf() {
  local list conn
  list=$(display_devices)
  [ "$(printf '%s\n' "$list" | grep -c .)" -gt 1 ] || return 0
  conn=$(kit_connected_by_card | tr '\n' ';')  # one line: a BSD awk refuses a newline in a -v string
  printf '%s\n' "$list" | awk -v conn="$conn" '
    BEGIN { n = split(conn, l, ";"); for (i = 1; i <= n; i++) { split(l[i], f, " "); if (f[1] != "") c[f[1]] = f[2] + 0 } }
    $2 == "discrete" { printf "%s %d %d\n", $1, ($1 in c) ? c[$1] : 0, ($4 == 1) ? 1 : 0 }' |
    sort -k2,2nr -k3,3nr -k1,1 | awk 'NR == 1 {printf "%s", $1}'
}

# kit_pair_check: for run_stage3.sh. Prints nothing when the discrete cards are one vendor and device ID (or fewer than two), else
# the reason a two-card run is refused: the layer needs matching cards.
kit_pair_check() {
  display_devices | awk '$2 == "discrete" {
      key = $6 ":" $7; if (!(key in seen)) { seen[key] = 1; order[++n] = key; first[key] = $1 }
    }
    END {
      if (n > 1) {
        s = ""
        for (i = 1; i <= n; i++) s = s (i > 1 ? " and " : "") order[i] " (" first[order[i]] ")"
        printf "mixed cards: %s; the layer needs two cards of the same vendor and device ID", s
      }
    }'
}

# ---- The driver fact ---------------------------------------------------------------------------------------------------------
# kit_classify_driver <driverID number or DRIVER_ID_ name or "-"> <driverName>: radv | nvidia | amdvlk | other.
# VK_DRIVER_ID values (Vulkan spec): 1 AMD_PROPRIETARY, 2 AMD_OPEN_SOURCE, 3 MESA_RADV, 4 NVIDIA_PROPRIETARY.
kit_classify_driver() {
  local lname
  lname=$(printf '%s' "$2" | tr 'A-Z' 'a-z')
  case $1 in
    3 | *MESA_RADV*) echo radv; return ;;
    4 | *NVIDIA*) echo nvidia; return ;;
    1 | 2 | *AMD_PROPRIETARY* | *AMD_OPEN_SOURCE*) echo amdvlk; return ;;
  esac
  case $lname in
    radv*) echo radv ;;
    nvidia*) echo nvidia ;;
    "amd open-source driver"* | "amd proprietary driver"* | amdvlk*) echo amdvlk ;;
    *) echo other ;;
  esac
}

# kit_pick_vkcheck <vkcheck output> <bdf|""> <vendor 0x....|"">: the device vkcheck printed that the run is about, as
# "<id> <name> <info>" with spaces turned into underscores ("-" for what is missing): the device with that PCI address, else the first
# of that vendor, else the first discrete one, else the first that is not a software renderer (vendor 0x10005).
# vkcheck prints: device N: name="..." vendor=0x.. device=0x.. type=T ...; device N: driver id=I name="..." info="..."; device N: pci=...
kit_pick_vkcheck() {
  awk -v want_bdf="$2" -v want_vendor="$3" '
    function q(s, k,   i, j) { i = index(s, k "=\""); if (!i) return ""; s = substr(s, i + length(k) + 2); j = index(s, "\""); return substr(s, 1, j - 1) }
    function out(n,   nm, inf) {
      nm = dname[n]; gsub(/ /, "_", nm); inf = info[n]; gsub(/ /, "_", inf)
      printf "%s %s %s\n", ((n in id) ? id[n] : "-"), ((nm == "") ? "-" : nm), ((inf == "") ? "-" : inf)
      exit
    }
    /^device [0-9]+: / {
      n = $2; sub(/:/, "", n); n += 0
      if (!(n in seen)) { seen[n] = 1; order[++cnt] = n }
      if ($0 ~ /: name="/) {
        if (match($0, /vendor=0x[0-9a-fA-F]+/)) vendor[n] = tolower(substr($0, RSTART + 7, RLENGTH - 7))
        if (match($0, /type=[0-9]+/)) type[n] = substr($0, RSTART + 5, RLENGTH - 5)
      }
      if ($0 ~ /: driver id=/) {
        if (match($0, /id=-?[0-9]+/)) id[n] = substr($0, RSTART + 3, RLENGTH - 3)
        dname[n] = q($0, "name"); info[n] = q($0, "info")
      }
      if ($0 ~ /: pci=/ && match($0, /pci=[0-9a-fA-F:.]+/)) pci[n] = substr($0, RSTART + 4, RLENGTH - 4)
    }
    END {
      for (i = 1; i <= cnt; i++) if (want_bdf != "" && pci[order[i]] == want_bdf) out(order[i])
      for (i = 1; i <= cnt; i++) if (want_vendor != "" && vendor[order[i]] == tolower(want_vendor)) out(order[i])
      for (i = 1; i <= cnt; i++) if (type[order[i]] == 2) out(order[i])
      for (i = 1; i <= cnt; i++) if (vendor[order[i]] != "0x10005") out(order[i])
    }' "$1" 2>/dev/null
}

# kit_pick_vulkaninfo <vulkaninfo --summary output> <vendor 0x....|"">: the same for `vulkaninfo --summary`
# (GPUn: blocks of "key = value" lines: vendorID, driverID, driverName, driverInfo, deviceType).
kit_pick_vulkaninfo() {
  awk -v want_vendor="$2" '
    function val(s) { sub(/^[^=]*=[ \t]*/, "", s); sub(/[ \t]+$/, "", s); return s }
    function out(i,   nm, inf) {
      nm = dname[i]; gsub(/ /, "_", nm); inf = info[i]; gsub(/ /, "_", inf)
      printf "%s %s %s\n", ((i in id) ? id[i] : "-"), ((nm == "") ? "-" : nm), ((inf == "") ? "-" : inf)
      exit
    }
    /^GPU[0-9]+:/ { n++; next }
    n > 0 && /vendorID/ { vendor[n] = tolower(val($0)) }
    n > 0 && /driverID/ { id[n] = val($0) }
    n > 0 && /driverName/ { dname[n] = val($0) }
    n > 0 && /driverInfo/ { info[n] = val($0) }
    n > 0 && /deviceType/ { type[n] = val($0) }
    END {
      for (i = 1; i <= n; i++) if (want_vendor != "" && vendor[i] == tolower(want_vendor)) out(i)
      for (i = 1; i <= n; i++) if (type[i] ~ /DISCRETE/) out(i)
      for (i = 1; i <= n; i++) if (vendor[i] != "0x10005") out(i)
    }' "$1" 2>/dev/null
}

# kit_nvidia_facts: key=value lines about the NVIDIA kernel and user driver (nothing from /proc when no NVIDIA module is loaded).
kit_nvidia_facts() {
  local pv=${WDB_PROC_ROOT:-/proc}/driver/nvidia/version first csv
  if [ -r "$pv" ]; then
    first=$(grep -m1 'NVRM version' "$pv" 2>/dev/null | cut -c1-200)
    [ -n "$first" ] || first=$(head -1 "$pv" 2>/dev/null | cut -c1-200)
    echo "nvidia_proc_version=$first"
    if grep -qi 'Open Kernel Module' "$pv" 2>/dev/null; then echo "nvidia_kernel_modules=open"
    elif grep -qi 'Kernel Module' "$pv" 2>/dev/null; then echo "nvidia_kernel_modules=proprietary"
    else echo "nvidia_kernel_modules=unknown"; fi
  else
    echo "nvidia_kernel_modules=not loaded ($pv unreadable)"
  fi
  if command -v nvidia-smi >/dev/null 2>&1; then
    csv=$(timeout 20 nvidia-smi --query-gpu=driver_version,name,vbios_version,pcie.link.gen.current,pcie.link.width.current,memory.total --format=csv 2>&1 | head -4 | tr '\n' '|' | sed 's/|$//')
    echo "nvidia_smi=${csv:-no output}"
  else
    echo "nvidia_smi=not installed (package nvidia-utils)"
  fi
}

# kit_decide_driver <rundir> <bin dir>: decide the Vulkan driver once for this run and append it to <rundir>/facts.txt (key=value).
# Order: bin/vkcheck without the layer (its device lines carry driverID, driverName and driverInfo), else `vulkaninfo --summary`, else
# the kernel driver bound in sysfs (amdgpu -> radv, ASSUMED; nvidia -> nvidia). Exports KIT_DRIVER (the step processes inherit it).
# Needs gpu_a (the BDF, may be empty) from the caller.
kit_decide_driver() {
  local r=$1 b=$2 want_bdf=${gpu_a:-} want_vendor="" first bdf kdrv="" src="" id="-" name="-" info="-" pick="" drv vend="" sys=${WDB_SYSFS_ROOT:-/sys}
  first=$(display_devices | awk '$2 == "discrete" {print $1, $6; exit}')
  if [ -n "$first" ]; then
    bdf=${first%% *}
    vend=${first#* }
    [ -n "$want_bdf" ] || want_bdf=$bdf
    case $vend in amd) want_vendor=0x1002 ;; nvidia) want_vendor=0x10de ;; intel) want_vendor=0x8086 ;; esac
    [ -L "$sys/bus/pci/devices/$bdf/driver" ] && kdrv=$(basename "$(readlink "$sys/bus/pci/devices/$bdf/driver")")
    if [ -x "$b/vkcheck" ]; then
      # no WDB_ENABLE: the layer stays off; MangoHud off as for every program of the kit. AMD_VULKAN_ICD=RADV like every step: with amdvlk
      # installed too, the driver fact must be the one the steps run on (NVIDIA's ICD ignores the variable).
      env -u WDB_ENABLE AMD_VULKAN_ICD=RADV DISABLE_MANGOHUD=1 timeout 60 "$b/vkcheck" > "$r/driver-vkcheck.txt" 2>&1
      pick=$(kit_pick_vkcheck "$r/driver-vkcheck.txt" "$want_bdf" "$want_vendor")
      case $pick in '' | "- "*) pick="" ;; *) src=vkcheck ;; esac
    fi
    if [ -z "$pick" ] && command -v vulkaninfo >/dev/null 2>&1; then
      env -u WDB_ENABLE DISABLE_MANGOHUD=1 AMD_VULKAN_ICD=RADV timeout 60 vulkaninfo --summary > "$r/driver-vulkaninfo.txt" 2>&1
      pick=$(kit_pick_vulkaninfo "$r/driver-vulkaninfo.txt" "$want_vendor")
      case $pick in '' | "- - -") pick="" ;; *) src=vulkaninfo ;; esac
    fi
  fi
  if [ -n "$pick" ]; then
    read -r id name info <<EOT
$pick
EOT
    name=${name//_/ }
    info=${info//_/ }
    drv=$(kit_classify_driver "$id" "$name")
  elif [ -z "$first" ]; then
    drv=unknown src="none: no discrete GPU in sysfs"
  else
    case $kdrv in
      amdgpu) drv=radv src="sysfs (amdgpu bound: RADV ASSUMED, Vulkan did not say)" ;;
      nvidia) drv=nvidia src="sysfs (nvidia bound)" ;;
      '') drv=other src="sysfs (no kernel driver bound)" ;;
      *) drv=other src="sysfs ($kdrv bound)" ;;
    esac
  fi
  {
    echo "gpu_vendor=${vend:--}"
    echo "gpu_driver=$drv"
    echo "gpu_driver_source=${src:--}"
    echo "gpu_driver_id=$id"
    echo "gpu_driver_name=$name"
    echo "gpu_driver_version=$info"
    echo "gpu_kernel_driver=${kdrv:--}"
    if [ "$vend" = nvidia ] || [ "$drv" = nvidia ]; then kit_nvidia_facts; fi
  } >> "$r/facts.txt"
  KIT_DRIVER=$drv
  export KIT_DRIVER
}

# kit_driver: the run's driver ("" when not decided: a step started by hand). From KIT_DRIVER, else <rundir>/facts.txt.
kit_driver() {
  if [ -n "${KIT_DRIVER:-}" ]; then printf '%s' "$KIT_DRIVER"; return; fi
  [ -n "${rundir:-}" ] && sed -n 's/^gpu_driver=//p' "$rundir/facts.txt" 2>/dev/null | tail -1
  return 0
}

# kit_radv_only <what it is>: in a step, skip (exit 77) when the run's driver is known and is not RADV. Needs the kit's skip().
kit_radv_only() {
  local d
  d=$(kit_driver)
  case $d in '' | radv | unknown) return 0 ;; esac
  skip "$1 is RADV / amdgpu specific and this machine's Vulkan driver is $d"
}

# What a skipped single-card isolation means for the user, in the one sentence the summary carries.
kit_iso_meaning() {
  printf '%s' "on this driver ($1) single-card isolation of device B is not available (the mechanism patches the amdgpu_device_initialize slot of libdrm_amdgpu, a RADV detail). Whether a game that uses buffer device addresses (every D3D12 game through vkd3d-proton, and DXVK 2.7+) still runs with B executing is the layer's own decision, shown by MIRROR_TOPOLOGY in the smoke and game logs: topology=SameIso b_exec=full (its replay probe said yes, so no isolation is needed) or topology=SameShared (measure-only on one card). Read that line; do not assume either"
}

# kit_driver_summary: the summary header lines about the driver (stdout; nothing when no driver was decided).
kit_driver_summary() {
  local f=${rundir:-/nonexistent}/facts.txt d
  [ -r "$f" ] || return 0
  kit_g() { sed -n "s/^$1=//p" "$f" | tail -1; }
  d=$(kit_g gpu_driver)
  echo "gpu_vendor: $(kit_g gpu_vendor)"
  echo "vulkan_driver: $d (source: $(kit_g gpu_driver_source); driverID $(kit_g gpu_driver_id), driverName \"$(kit_g gpu_driver_name)\", kernel driver $(kit_g gpu_kernel_driver))"
  echo "driver_version: $(kit_g gpu_driver_version)"
  if [ -n "$(kit_g nvidia_kernel_modules)" ]; then
    echo "nvidia_kernel_modules: $(kit_g nvidia_kernel_modules) ($(kit_g nvidia_proc_version))"
    echo "nvidia_smi: $(kit_g nvidia_smi)"
  fi
  case $d in
    radv | unknown | '') ;;
    *) echo "note: the Vulkan driver is $d, not RADV: the RADV-specific steps are SKIPPED, each with its reason; $(kit_iso_meaning "$d")" ;;
  esac
}

# Ruling 62 (2026-11-20): the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines with AMD GPUs during the project's
# tests on 2026-11-20. It runs nowhere by default: a kit runs or prints it only when started with --with-isolation, which exports
# KIT_WITH_ISOLATION=1 to every step; without it each isolation step is SKIPPED (exit 77) with kit_iso_off_reason, and
# tools/kit_report.py treats that skip as expected.
kit_iso_off_reason="the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default (ruling 62: it reset two machines on 2026-11-20); start the kit with --with-isolation to run it, attended, on a machine whose owner agrees"
# On: KIT_WITH_ISOLATION=1 (exported by the kit's --with-isolation), or with_isolation=1 in the run's facts.txt (written at the start
# of a run with the option, so --finish and a step started by hand on that run directory read the same answer).
kit_with_isolation() {
  [ "${KIT_WITH_ISOLATION:-0}" = 1 ] && return 0
  [ -n "${rundir:-}" ] && grep -qx 'with_isolation=1' "$rundir/facts.txt" 2>/dev/null
}
# kit_isolation_warning: the two lines a kit prints first when it was started with --with-isolation (stdout).
kit_isolation_warning() {
  echo "WARNING: the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines on 2026-11-20 (ruling 62)."
  echo "WARNING: run it only attended, on a machine whose owner agrees; without --with-isolation the kit skips it."
}

# WDB_KIT_SKIP=<step>,<step>: steps a person leaves out of a run of stage 0, 1 or 2 (each a SKIPPED row with the reason "skipped by
# WDB_KIT_SKIP"), for example a probe the machine's owner does not want run. kit_skip_requested <step>: in the step's own process,
# skip (exit 77) when it is listed. Needs the kit's skip().
kit_skip_requested() {
  case ",${WDB_KIT_SKIP:-}," in *",$1,"*) skip "skipped by WDB_KIT_SKIP" ;; esac
  return 0
}

# Without --with-isolation no step inherits the mode from the caller's environment either (a launch line or a shell profile that
# exports it): it is removed here, when a kit sources this file, and the kit's summary says so (kit_iso_env_dropped).
kit_iso_env_dropped=""
if [ "${KIT_WITH_ISOLATION:-0}" != 1 ] && [ -n "${WDB_TEST_ISOLATE:-}" ]; then
  kit_iso_env_dropped=$WDB_TEST_ISOLATE
  unset WDB_TEST_ISOLATE
fi

# What a skipped single-card isolation step does: skip (exit 77) with kit_iso_off_reason unless the kit was started with
# --with-isolation, then with the sentence of kit_iso_meaning on another driver. Needs the kit's skip().
kit_iso_gate() {
  local d
  kit_with_isolation || skip "$kit_iso_off_reason"
  d=$(kit_driver)
  case $d in '' | radv | unknown) kit_isolation_warning; return 0 ;; esac
  skip "single-card isolation of device B is RADV specific; $(kit_iso_meaning "$d")"
}

# kit_iso_note: one summary line in the place of an isolation answer that was not asked (nothing on RADV).
kit_iso_note() {
  local d
  kit_with_isolation || { echo "  not run: $kit_iso_off_reason"; return 0; }
  d=$(kit_driver)
  case $d in '' | radv | unknown) return 0 ;; esac
  echo "  not run: $(kit_iso_meaning "$d")"
}

# kit_addr_space <layer logs...>: one line (stdout) on the address space of devices A and B, from the layer's bda_replay probe
# (MIRROR_ICD_DIAG probe name=bda_replay, docs/MIRROR_LOG_FORMAT.md) and MIRROR_TOPOLOGY's vm_basis. Nothing without a probe line.
# The reading: result=yes means separate VA spaces (B can replay A's addresses); no with INVALID_OPAQUE_CAPTURE_ADDRESS is RADV's
# shared-space answer; no whose note says "one shared VA space" is the NVIDIA answer (OUT_OF_DEVICE_MEMORY while A's block held
# the range, then B got exactly A's address once A freed it: the probe's confirmation step, which makes NVIDIA's kernel module log
# one "NVRM: ... VA Space alloc failed" line per process). no/not_probed with vm_basis=driver_rule is ruling 32: NVIDIA proprietary
# with one physical device is shared by driver rule and not probed (so no such kernel line). "cached" counts devices that reused the
# process's first verdict.
kit_addr_space() {
  local lines n first res basis how topo ncached nconf
  lines=$(grep -h ' MIRROR_ICD_DIAG probe name=bda_replay ' "$@" 2>/dev/null)
  [ -n "$lines" ] || return 0
  n=$(printf '%s\n' "$lines" | grep -c .)
  first=$(printf '%s\n' "$lines" | head -1)
  res=$(printf '%s\n' "$first" | grep -oE ' result=[^ ]+' | head -1 | cut -d= -f2-)
  topo=$(grep -h ' MIRROR_TOPOLOGY ' "$@" 2>/dev/null | head -1)
  basis=$(printf '%s\n' "$topo" | grep -oE ' vm_basis=[^ ]+' | head -1 | cut -d= -f2-)
  ncached=$(printf '%s\n' "$lines" | grep -c 'cached from this process')
  nconf=$(printf '%s\n' "$lines" | grep -c 'one shared VA space')
  case $res in
    yes*) how="separate VA spaces: B can take A's buffer addresses" ;;
    no/not_probed*) how="one shared VA space, by driver rule (ruling 32: NVIDIA proprietary, one physical device; not probed, so no 'VA Space alloc failed' kernel line is expected)" ;;
    no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS*) how="one shared VA space (the RADV answer: B's replay at A's address is refused)" ;;
    no*)
      if [ "$nconf" -gt 0 ]; then how="one shared VA space, confirmed (the NVIDIA answer: OUT_OF_DEVICE_MEMORY while A held the range, then B got A's exact address once A freed it; one 'NVRM: ... VA Space alloc failed' kernel line per process is this probe)"
      else how="not separate ($(printf '%s\n' "$first" | grep -oE '\((B.s address|a plain buffer)[^)]*\)' | head -1))"; fi ;;
    *) how="not decided by the probe" ;;
  esac
  printf 'address_space: bda_replay=%s vm_basis=%s: %s (%s probe line(s), %s cached)\n' "${res:--}" "${basis:--}" "$how" "$n" "$ncached"
}

# ---- NVIDIA kernel messages ------------------------------------------------------------------------------------------------------
# kit_have_nvidia: true when an NVIDIA display device is in sysfs.
kit_have_nvidia() { display_devices | awk '$6 == "nvidia" {f = 1} END {exit !f}'; }

# kit_kernel_nvidia <raw dmesg file> <kernel dir> <tag> [<run start, epoch s> [<uptime file>]]: the NVRM, Xid and nvidia lines of dmesg
# into dmesg-nvidia-<tag>.txt, when an NVIDIA device is present (the amdgpu filter stays as it was). With the run's start only the lines
# from the run's window are kept, as journal-kernel-<tag>.txt holds (dmesg stamps are seconds since boot: boot = now - /proc/uptime;
# a line without a stamp follows the line before it). Prints the README suffix ("; nvidia lines: N; Xid lines: M") or nothing.
# kit_dmesg_window <extended regex> <raw dmesg file> [<run start, epoch s> [<uptime file>]]: the lines of the raw dmesg that match the
# regex, to stdout; with the run's start only those from the run's window (dmesg stamps are seconds since boot: boot = now - /proc/uptime;
# a line without a stamp follows the line before it). Without a start, or without a readable uptime, every matching line (the ring buffer).
# The one window rule for the amdgpu and the NVIDIA lines of every stage.
kit_dmesg_window() {
  local from="" up
  up=$(cut -d' ' -f1 "${4:-${WDB_PROC_ROOT:-/proc}/uptime}" 2>/dev/null)
  case ${3:-}:$up in [0-9]*:[0-9]*) from=$(awk -v s="$3" -v u="$up" -v n="$(date +%s)" 'BEGIN {printf "%.6f", s - (n - u) - 1}') ;; esac
  grep -iE "$1" "$2" 2>/dev/null | awk -v from="$from" '
    from == "" {print; next}
    /^\[ *[0-9]+\.[0-9]+\]/ {t = $0; sub(/^\[ */, "", t); sub(/\].*/, "", t); keep = (t + 0 >= from + 0)}
    keep'
}

# kit_kernel_amdgpu <raw dmesg file> <kernel dir> <tag> [<run start, epoch s> [<uptime file>]]: the amdgpu lines of dmesg into
# dmesg-amdgpu-<tag>.txt, limited to the run's window like the NVIDIA lines (kit_dmesg_window).
kit_kernel_amdgpu() {
  kit_dmesg_window amdgpu "$1" "${4:-}" "${5:-}" > "$2/dmesg-amdgpu-$3.txt" || true
}

# kit_kernel_nvidia <raw dmesg file> <kernel dir> <tag> [<run start, epoch s> [<uptime file>]]: the NVRM, Xid and nvidia lines of dmesg
# into dmesg-nvidia-<tag>.txt, when an NVIDIA device is present (the window as kit_dmesg_window, as journal-kernel-<tag>.txt holds).
# Prints the README suffix ("; nvidia lines: N; Xid lines: M") or nothing.
kit_kernel_nvidia() {
  kit_have_nvidia || return 0
  kit_dmesg_window 'NVRM|Xid|nvidia' "$1" "${4:-}" "${5:-}" > "$2/dmesg-nvidia-$3.txt" || true
  printf '; nvidia lines: %s; Xid lines: %s' "$(wc -l < "$2/dmesg-nvidia-$3.txt" | tr -d ' ')" "$(grep -c 'Xid' "$2/dmesg-nvidia-$3.txt" | tr -d ' ')"
}

# kit_xid_alert <rundir>: shouts (stdout) when an NVIDIA Xid is in the kernel files: "NVRM: Xid (PCI:0000:01:00): 79, ..." is the driver
# reporting a GPU fault (79 = fell off the bus, 13/31 = a graphics engine or MMU error, 43 = a channel was reset). The journal files cover
# the run's own window; dmesg is the whole boot and may predate the run.
kit_xid_alert() {
  local k=$1/kernel j d
  [ -d "$k" ] || return 0
  j=$(cat "$k"/journal-kernel-*.txt 2>/dev/null | grep 'Xid' | sort -u)
  d=$(cat "$k"/dmesg-nvidia-*.txt 2>/dev/null | grep 'Xid' | sort -u)
  if [ -n "$j" ]; then
    echo "!!! NVIDIA Xid during this run ($(printf '%s\n' "$j" | grep -c .) line(s), journalctl -k): the driver reported a GPU fault. This is a real finding; send the archive back."
    printf '%s\n' "$j" | head -5 | cut -c1-240 | sed 's/^/    /'
  fi
  if [ -n "$d" ] && [ -z "$j" ]; then
    echo "!!! NVIDIA Xid in dmesg ($(printf '%s\n' "$d" | grep -c .) line(s); dmesg holds the run's window when the kit could place it by /proc/uptime, else the whole boot: check the timestamps)."
    printf '%s\n' "$d" | head -5 | cut -c1-240 | sed 's/^/    /'
  fi
  return 0
}

# kit_driver_label: the driver as the summary headings name it: "RADV" when it is RADV or not decided, else the driver's own name.
kit_driver_label() {
  case $(kit_driver) in '' | radv | unknown) printf RADV ;; *) kit_driver ;; esac
}

# ---- REPORT.md ------------------------------------------------------------------------------------------------------------------
# kit_write_report <rundir> <kit dir>: REPORT.md (kit_report.py ships in the kit; python 3 standard library only): one verdict per step
# and the numbers that matter. Every stage's --finish writes it (stage 0 and 1 too, so a stage 1 FAIL appears in a report).
kit_write_report() {
  local r=$1 here=$2
  if command -v python3 >/dev/null 2>&1 && [ -f "$here/kit_report.py" ]; then
    if timeout -k 10 300 python3 "$here/kit_report.py" --out "$r/REPORT.md" "$r" > "$r/kit_report.out" 2>&1; then
      echo "REPORT.md written: $(grep -m1 '^\*\*Verdict' "$r/REPORT.md" 2>/dev/null)"
    else
      echo "kit_report.py failed (see $r/kit_report.out); the logs are in the tarball"
    fi
  else
    echo "python3 (or kit_report.py) not available: REPORT.md not written; the logs are in the tarball"
  fi
}

# kit_steps_failed <summary.txt>: the step rows (name status exit secs note) whose status is FAIL, TIMEOUT or CRASHED, one name per
# line. The stage scripts end with exit 1 when there is any (as run_chaos.sh does when a step says no), else 0: a SKIPPED step
# is not a failure. The row shape (status, then two whole numbers) keeps decision-table and note lines from matching.
kit_steps_failed() {
  awk '$2 ~ /^(FAIL|TIMEOUT|CRASHED)$/ && $3 ~ /^[0-9]+$/ && $4 ~ /^[0-9]+$/ {print $1}' "$1" 2>/dev/null
}
# kit_exit_status <script name> <summary.txt>: prints one line and returns 1 when a step failed, timed out or crashed; else 0.
kit_exit_status() {
  local bad
  bad=$(kit_steps_failed "$2" | tr '\n' ' ')
  [ -z "$bad" ] && return 0
  echo "$1: exit 1: step(s) FAIL, TIMEOUT or CRASHED: $bad(the table above has the reasons)"
  return 1
}
