#!/usr/bin/env bash
# Kit GPU detection test (no GPU needed): kit_init_min_vram / amd_display_devices / count_amd_gpus / gpu_a_bdf of scripts/kit_gpus.sh (sourced
# by run_stage0.sh, run_stage1.sh, run_stage2.sh and run_stage3.sh; each kit is checked for it), the vendor-neutral display_devices /
# count_gpus / kit_pair_check, the driver fact (kit_decide_driver and its parsers) and vk_summary_index of run_stage1.sh, against fake sysfs
# trees (WDB_SYSFS_ROOT) and stand-in tools. The trees mimic sysfs: the device
# directory lives under its parent bridge and bus/pci/devices/<bdf> is a symlink to it (the kit reads the parent through readlink -f).
# The AMD cases are the ones this test had before NVIDIA and Intel were added: their output lines are unchanged (the one card tree lost its
# stray NVIDIA device, which is now a case of its own: an NVIDIA card is counted). New: RTX 5080 alone / with an AMD iGPU / with an Intel
# iGPU, two identical NVIDIA cards, NVIDIA + AMD discrete (mixed), an NVIDIA laptop (class 0x0302) with an Intel iGPU, an Intel Arc card,
# the driver fact from vkcheck / vulkaninfo / sysfs, the NVIDIA kernel log filter and the Xid alert.
# Cases: one card; card + iGPU where the iGPU is boot_vga with an 8 or 16 GiB UMA carve-out; two cards + iGPU; the iGPU alone; an iGPU
# without bridge info (APU ID list); the VRAM fallback; a non-numeric WDB_DISCRETE_MIN_VRAM_MIB.
# Run: scripts/test-kit-gpus.sh   (any bash >= 3.2, no root, no Docker)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
fail=0
check() { # check <label> <expected> <actual>
  if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; fail=1; fi
}

# dev <root> <bdf> <vendor> <class> <device id> <vram bytes|-> <boot_vga> <parent bdf|-> <parent vendor> <parent class>
dev() {
  local r=$1 bdf=$2 par=$8 d
  if [ "$par" = - ]; then
    d=$r/devices/pci0000:00/$bdf
  else
    d=$r/devices/pci0000:00/$par/$bdf
    mkdir -p "$d/.."
    echo "$9" > "$d/../vendor"
    echo "${10}" > "$d/../class"
  fi
  mkdir -p "$d" "$r/bus/pci/devices"
  echo "$3" > "$d/vendor"
  echo "$4" > "$d/class"
  echo "$5" > "$d/device"
  [ "$6" = - ] || echo "$6" > "$d/mem_info_vram_total"
  echo "$7" > "$d/boot_vga"
  ln -s "$d" "$r/bus/pci/devices/$bdf"
}
connector() { # connector <root> <bdf> <connector> <status>: <bdf>/drm/cardN/cardN-<connector>/status
  mkdir -p "$1/bus/pci/devices/$2/drm/card9/card9-$3"; echo "$4" > "$1/bus/pci/devices/$2/drm/card9/card9-$3/status"
}
GIB=1073741824
XT=0000:05:00.0 XT2=0000:09:00.0 IGPU=0000:0e:00.0
# the card sits behind its own PCIe switch (vendor 0x1002, class 0x0604xx); the iGPU behind the CPU's GPP bridge 00:08.1 (vendor 0x1022)
card() { dev "$1" "$2" 0x1002 0x030000 0x7550 "$3" "$4" "$5" 0x1002 0x060400; }                  # card <root> <bdf> <vram> <boot> <parent>
igpu() { dev "$1" $IGPU 0x1002 0x030000 0x164e "$2" "$3" 0000:00:08.1 0x1022 0x060400; }        # igpu <root> <vram> <boot>

# shellcheck disable=SC1091
. "$root/scripts/kit_gpus.sh"
run() { kit_init_min_vram 2>>"$tmp/err.txt"; WDB_SYSFS_ROOT=$1 "$2"; }  # run <root> <function>

for kit in run_stage0.sh run_stage1.sh run_stage2.sh run_stage3.sh; do
  # Each kit sources kit_gpus.sh and carries no copy of the detection functions.
  grep -q '^\. "\$here/kit_gpus.sh"' "$root/scripts/$kit" && ! grep -q '^amd_display_devices()\|^display_devices()\|^gpu_a_bdf()' "$root/scripts/$kit" \
    || { echo "FAIL $kit: must source kit_gpus.sh and not define the detection functions"; fail=1; continue; }
  k=$kit

  r=$tmp/$k-one; card "$r" $XT $((16 * GIB)) 1 0000:04:00.0
  dev "$r" 0000:05:00.1 0x1002 0x040300 0xab30 - 0 0000:04:00.0 0x1002 0x060400   # the card's HDMI audio function
  check "$k one card: count" 1 "$(run "$r" count_amd_gpus)"
  check "$k one card: no WDB_GPU_A needed" "" "$(run "$r" gpu_a_bdf)"
  check "$k one card: decided by the bridge" "$XT discrete $((16 * GIB)) 1 bridge" "$(run "$r" amd_display_devices)"

  for gib in 2 8 16; do
    r=$tmp/$k-igpu$gib; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; igpu "$r" $((gib * GIB)) 1
    check "$k card + iGPU with a $gib GiB carve-out, iGPU is boot_vga: count" 1 "$(run "$r" count_amd_gpus)"
    check "$k card + $gib GiB iGPU: A is the card" $XT "$(run "$r" gpu_a_bdf)"
    check "$k card + $gib GiB iGPU: iGPU integrated by its bridge" "$IGPU integrated $((gib * GIB)) 1 bridge" "$(run "$r" amd_display_devices | awk -v i=$IGPU '$1 == i')"
  done

  r=$tmp/$k-two; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; card "$r" $XT2 $((24 * GIB)) 0 0000:08:00.0; igpu "$r" $((4 * GIB)) 1
  check "$k two cards + iGPU: count" 2 "$(run "$r" count_amd_gpus)"
  check "$k two cards of different sizes + iGPU, no display on either: VRAM is not in the order, the lowest address (ruling 53)" $XT "$(run "$r" gpu_a_bdf)"
  connector "$r" $XT2 DP-1 connected; connector "$r" $XT HDMI-A-1 disconnected
  check "$k two cards of different sizes: the monitor on the smaller one decides" $XT2 "$(run "$r" gpu_a_bdf)"
  r=$tmp/$k-two-mon; card "$r" $XT $((24 * GIB)) 0 0000:04:00.0; card "$r" $XT2 $((16 * GIB)) 0 0000:08:00.0; igpu "$r" $((4 * GIB)) 1; connector "$r" $XT2 DP-1 connected
  check "$k the larger card without the monitor is not A" $XT2 "$(run "$r" gpu_a_bdf)"
  connector "$r" $XT DP-1 connected; connector "$r" $XT DP-2 connected
  check "$k both with monitors: the most connectors" $XT "$(run "$r" gpu_a_bdf)"
  r=$tmp/$k-igpu-mon; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; card "$r" $XT2 $((16 * GIB)) 0 0000:08:00.0; igpu "$r" $((4 * GIB)) 1; connector "$r" $IGPU DP-1 connected
  check "$k the iGPU's monitor does not make it A: the lowest address of the discrete cards" $XT "$(run "$r" gpu_a_bdf)"
  r=$tmp/$k-two-boot; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; card "$r" $XT2 $((16 * GIB)) 1 0000:08:00.0; igpu "$r" $((4 * GIB)) 0
  check "$k two equal cards + iGPU: the boot_vga one of equals (no display connected; run_stage3.sh's A)" $XT2 "$(run "$r" gpu_a_bdf)"

  r=$tmp/$k-igpu-only; igpu "$r" $((2 * GIB)) 1
  check "$k iGPU alone: count" 0 "$(run "$r" count_amd_gpus)"
  check "$k iGPU alone: no A" "" "$(run "$r" gpu_a_bdf)"

  r=$tmp/$k-small-card; card "$r" $XT $((2 * GIB)) 1 0000:04:00.0
  check "$k small discrete card behind a switch port stays discrete (bridge beats VRAM)" 1 "$(run "$r" count_amd_gpus)"

  r=$tmp/$k-bus00; dev "$r" 0000:00:01.0 0x1002 0x030000 0x9999 $((16 * GIB)) 1 - 0 0   # on the root bus itself, unknown ID
  check "$k a display device on bus 00 is integrated" 0 "$(run "$r" count_amd_gpus)"

  r=$tmp/$k-apuid; dev "$r" $IGPU 0x1002 0x030000 0x164e $((16 * GIB)) 1 - 0 0           # no bridge info at all: the APU ID list
  check "$k iGPU without bridge info, 16 GiB carve-out: APU ID" "$IGPU integrated $((16 * GIB)) 1 apu_id" "$(run "$r" amd_display_devices)"

  r=$tmp/$k-novram; dev "$r" $XT 0x1002 0x030000 0x7550 - 1 - 0 0   # no bridge info, amdgpu not bound: unreadable size
  check "$k unreadable VRAM size counts as discrete" "$XT discrete - 1 default" "$(run "$r" amd_display_devices)"

  r=$tmp/$k-vram; dev "$r" $XT 0x1002 0x030000 0x7550 $((4 * GIB)) 1 - 0 0
  check "$k fallback: 4 GiB without bridge or APU ID is integrated" "$XT integrated $((4 * GIB)) 1 vram" "$(run "$r" amd_display_devices)"
  check "$k fallback: WDB_DISCRETE_MIN_VRAM_MIB=2048 makes it discrete" 1 "$(WDB_DISCRETE_MIN_VRAM_MIB=2048 run "$r" count_amd_gpus)"
  : > "$tmp/err.txt"
  check "$k non-numeric WDB_DISCRETE_MIN_VRAM_MIB falls back to 6144" 0 "$(WDB_DISCRETE_MIN_VRAM_MIB=lots run "$r" count_amd_gpus)"
  # the function runs in a command substitution: warn text goes to err.txt
  check "$k non-numeric threshold warns" 1 "$(grep -c "WARN: WDB_DISCRETE_MIN_VRAM_MIB='lots' is not a non-negative integer" "$tmp/err.txt")"
  : > "$tmp/err.txt"
  check "$k empty threshold falls back, with a warning" 0 "$(WDB_DISCRETE_MIN_VRAM_MIB='' run "$r" count_amd_gpus)"
  check "$k empty threshold warns" 1 "$(grep -c "WARN: WDB_DISCRETE_MIN_VRAM_MIB=''" "$tmp/err.txt")"
  check "$k numeric threshold 004096 (leading zeros) is read as decimal" 1 "$(WDB_DISCRETE_MIN_VRAM_MIB=004096 run "$r" count_amd_gpus)"
done

# ---- NVIDIA and Intel (the same file serves the RTX 5080 machine) ------------------------------------------------------------------
# The RTX 5080 is 10de:2c02 (GB203; an expectation from public ID lists, the tests only need an ID that repeats). It sits behind the CPU's
# root port (an AMD or Intel bridge on bus 00), not behind a switch of its own vendor: the vendor alone decides, the bridge is not read.
NV=0000:01:00.0 NV2=0000:03:00.0 INTEL_IGPU=0000:00:02.0
nvcard() { dev "$1" "$2" 0x10de 0x030000 0x2c02 - "$3" 0000:00:01.1 0x1022 0x060400; }                # nvcard <root> <bdf> <boot>
nvlaptop() { dev "$1" $NV 0x10de 0x030200 0x2c19 - 0 0000:00:01.0 0x8086 0x060400; }                 # a laptop dGPU is class 0x0302
intel_igpu() { dev "$1" $INTEL_IGPU 0x8086 0x030000 0x7d55 - "$2" - 0 0; }                           # intel_igpu <root> <boot>

r=$tmp/nv-one; nvcard "$r" $NV 1
dev "$r" 0000:01:00.1 0x10de 0x040300 0x22e9 - 0 0000:00:01.1 0x1022 0x060400                       # its HDMI audio function
check "RTX 5080 alone: listed, discrete by vendor" "$NV discrete - 1 vendor nvidia 0x2c02" "$(run "$r" display_devices)"
check "RTX 5080 alone: count_gpus" 1 "$(run "$r" count_gpus)"
check "RTX 5080 alone: no WDB_GPU_A needed" "" "$(run "$r" gpu_a_bdf)"
check "RTX 5080 alone: the AMD view is empty" "" "$(run "$r" amd_display_devices)"
check "RTX 5080 alone: count_amd_gpus" 0 "$(run "$r" count_amd_gpus)"
check "RTX 5080 alone: no pair check message" "" "$(run "$r" kit_pair_check)"

r=$tmp/nv-amdigpu; nvcard "$r" $NV 0; igpu "$r" $((2 * GIB)) 1
check "RTX 5080 + AMD iGPU: count_gpus (the iGPU does not count)" 1 "$(run "$r" count_gpus)"
check "RTX 5080 + AMD iGPU: A is the NVIDIA card although the iGPU is boot_vga" $NV "$(run "$r" gpu_a_bdf)"
check "RTX 5080 + AMD iGPU: both listed with their vendor" "$NV discrete nvidia
$IGPU integrated amd" "$(run "$r" display_devices | awk '{print $1, $2, $6}')"

check "RTX 5080 + AMD iGPU: chaos_report skips the cross-driver pair" "skip cross-driver pair: needs the chaos exec work (A $NV is nvidia, B $IGPU is amd; the layer's chaos mode accepts only a B on A's own driver today)" "$(WDB_SYSFS_ROOT=$r chaos_pick_b $NV)"
r=$tmp/chaos-amd; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; igpu "$r" $((2 * GIB)) 1
check "9070 XT + AMD iGPU: chaos_report pairs A with the iGPU (one driver)" "ok $IGPU" "$(WDB_SYSFS_ROOT=$r chaos_pick_b $XT)"
check "9070 XT alone: chaos_report skips (one device)" "skip fewer than two display devices the chaos check supports (1: the same vendor as A, or AMD)" "$(r=$tmp/chaos-one; card "$r" $XT $((16 * GIB)) 1 0000:04:00.0; WDB_SYSFS_ROOT=$r chaos_pick_b $XT)"

r=$tmp/nv-inteligpu; nvcard "$r" $NV 0; intel_igpu "$r" 1
check "RTX 5080 + Intel iGPU: count_gpus" 1 "$(run "$r" count_gpus)"
check "RTX 5080 + Intel iGPU: A is the NVIDIA card" $NV "$(run "$r" gpu_a_bdf)"
check "RTX 5080 + Intel iGPU: the iGPU is integrated (bus 00)" "$INTEL_IGPU integrated - 1 bridge intel 0x7d55" "$(run "$r" display_devices | awk -v i=$INTEL_IGPU '$1 == i')"

r=$tmp/nv-two; nvcard "$r" $NV 1; dev "$r" $NV2 0x10de 0x030000 0x2c02 - 0 0000:00:01.2 0x1022 0x060400
check "two identical NVIDIA cards: count_gpus" 2 "$(run "$r" count_gpus)"
check "two identical NVIDIA cards: A is the boot_vga one" $NV "$(run "$r" gpu_a_bdf)"
check "two identical NVIDIA cards: a matching pair" "" "$(run "$r" kit_pair_check)"

r=$tmp/nv-amd-mixed; nvcard "$r" $NV 1; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0
check "NVIDIA + AMD discrete: count_gpus" 2 "$(run "$r" count_gpus)"
check "NVIDIA + AMD discrete: count_amd_gpus still 1" 1 "$(run "$r" count_amd_gpus)"
check "NVIDIA + AMD discrete: refused for two cards, with the reason" \
  "mixed cards: nvidia:0x2c02 ($NV) and amd:0x7550 ($XT); the layer needs two cards of the same vendor and device ID" "$(run "$r" kit_pair_check)"
check "NVIDIA + AMD discrete (a refused pair anyway): no display, boot_vga on the NVIDIA card: it is A, VRAM plays no part" $NV "$(run "$r" gpu_a_bdf)"

r=$tmp/amd-two-ids; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0
dev "$r" $XT2 0x1002 0x030000 0x7551 $((16 * GIB)) 0 0000:08:00.0 0x1002 0x060400
check "two AMD cards of different device IDs: refused too" \
  "mixed cards: amd:0x7550 ($XT) and amd:0x7551 ($XT2); the layer needs two cards of the same vendor and device ID" "$(run "$r" kit_pair_check)"
r=$tmp/amd-two-same; card "$r" $XT $((16 * GIB)) 0 0000:04:00.0; card "$r" $XT2 $((16 * GIB)) 0 0000:08:00.0
check "two identical AMD cards: a matching pair (as before)" "" "$(run "$r" kit_pair_check)"

r=$tmp/nv-laptop; nvlaptop "$r"; intel_igpu "$r" 1
check "NVIDIA laptop (class 0x0302) + Intel iGPU: the 0x0302 device is listed and discrete" "$NV discrete - 0 vendor nvidia 0x2c19" "$(run "$r" display_devices | awk -v n=$NV '$1 == n')"
check "NVIDIA laptop + Intel iGPU: count_gpus" 1 "$(run "$r" count_gpus)"
check "NVIDIA laptop + Intel iGPU: A is the NVIDIA part, not the boot_vga iGPU" $NV "$(run "$r" gpu_a_bdf)"

r=$tmp/intel-arc; dev "$r" 0000:04:00.0 0x8086 0x030000 0x56a0 - 0 0000:03:00.0 0x8086 0x060400
check "Intel Arc behind an Intel bridge, not on bus 00: discrete" "0000:04:00.0 discrete - 0 bridge intel 0x56a0" "$(run "$r" display_devices)"
r=$tmp/intel-arc-boot; dev "$r" 0000:00:02.0 0x8086 0x030000 0x56a0 - 1 0000:00:01.0 0x8086 0x060400
check "an Intel device on bus 00 behind an Intel bridge: integrated (when unsure)" "0000:00:02.0 integrated - 1 bridge intel 0x56a0" "$(run "$r" display_devices)"
r=$tmp/intel-nobridge; dev "$r" 0000:04:00.0 0x8086 0x030000 0x56a0 - 0 - 0 0
check "an Intel device with no bridge information, off bus 00: integrated (when unsure)" "0000:04:00.0 integrated - 0 default intel 0x56a0" "$(run "$r" display_devices)"

# ---- the driver fact ---------------------------------------------------------------------------------------------------------------
check "kit_classify_driver: id 3 is radv" radv "$(kit_classify_driver 3 radv)"
check "kit_classify_driver: id 4 is nvidia" nvidia "$(kit_classify_driver 4 NVIDIA)"
check "kit_classify_driver: id 2 is amdvlk" amdvlk "$(kit_classify_driver 2 'AMD open-source driver')"
check "kit_classify_driver: DRIVER_ID_NVIDIA_PROPRIETARY (vulkaninfo's spelling)" nvidia "$(kit_classify_driver DRIVER_ID_NVIDIA_PROPRIETARY NVIDIA)"
check "kit_classify_driver: DRIVER_ID_MESA_RADV" radv "$(kit_classify_driver DRIVER_ID_MESA_RADV radv)"
check "kit_classify_driver: no id, name radv" radv "$(kit_classify_driver - radv)"
check "kit_classify_driver: llvmpipe is other" other "$(kit_classify_driver 13 llvmpipe)"

cat > "$tmp/vkcheck-nv.txt" <<'VK'
vkcheck: loader instance version 1.4.321
vkcheck: 2 physical devices
device 0: name="llvmpipe (LLVM 19.1.7, 256 bits)" vendor=0x10005 device=0x0000 type=4 apiVersion=1.4.305
device 0: driver id=13 name="llvmpipe" info="Mesa 25.1.0 (LLVM 19.1.7)"
device 0: pci bus info unavailable (no VK_EXT_pci_bus_info)
device 1: name="NVIDIA GeForce RTX 5080" vendor=0x10de device=0x2c02 type=2 apiVersion=1.4.312
device 1: driver id=4 name="NVIDIA" info="580.95.05"
device 1: pci=0000:01:00.0
device 1: OK (device created, fenced submit completed)
vkcheck: PASS (0 failures, 2 devices)
VK
check "kit_pick_vkcheck: by PCI address" "4 NVIDIA 580.95.05" "$(kit_pick_vkcheck "$tmp/vkcheck-nv.txt" $NV 0x10de)"
check "kit_pick_vkcheck: by vendor when the address is not there" "4 NVIDIA 580.95.05" "$(kit_pick_vkcheck "$tmp/vkcheck-nv.txt" "" 0x10de)"
check "kit_pick_vkcheck: the discrete one with neither" "4 NVIDIA 580.95.05" "$(kit_pick_vkcheck "$tmp/vkcheck-nv.txt" "" "")"
printf 'device 0: name="AMD Radeon RX 9070 XT (RADV GFX1201)" vendor=0x1002 device=0x7550 type=2 apiVersion=1.4.354\ndevice 0: driver id=3 name="radv" info="Mesa 26.2.4-arch1.1"\ndevice 0: pci=0000:03:00.0\n' > "$tmp/vkcheck-radv.txt"
check "kit_pick_vkcheck: RADV, the info string keeps its spaces as underscores" "3 radv Mesa_26.2.4-arch1.1" "$(kit_pick_vkcheck "$tmp/vkcheck-radv.txt" 0000:03:00.0 0x1002)"
printf 'vkcheck: FAIL dlopen libvulkan.so.1: not found\n' > "$tmp/vkcheck-none.txt"
check "kit_pick_vkcheck: no device lines gives nothing" "" "$(kit_pick_vkcheck "$tmp/vkcheck-none.txt" "" 0x10de)"

cat > "$tmp/vkinfo-nv.txt" <<'VI'
Devices:
========
GPU0:
	apiVersion         = 1.4.312
	driverVersion      = 580.95.5.0
	vendorID           = 0x10de
	deviceID           = 0x2c02
	deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
	deviceName         = NVIDIA GeForce RTX 5080
	driverID           = DRIVER_ID_NVIDIA_PROPRIETARY
	driverName         = NVIDIA
	driverInfo         = 580.95.05
GPU1:
	vendorID           = 0x10005
	deviceType         = PHYSICAL_DEVICE_TYPE_CPU
	driverID           = DRIVER_ID_MESA_LLVMPIPE
	driverName         = llvmpipe
	driverInfo         = Mesa 25.1.0
VI
check "kit_pick_vulkaninfo: the NVIDIA GPU" "DRIVER_ID_NVIDIA_PROPRIETARY NVIDIA 580.95.05" "$(kit_pick_vulkaninfo "$tmp/vkinfo-nv.txt" 0x10de)"

# kit_decide_driver with stand-in tools on PATH: the order vkcheck, vulkaninfo, sysfs.
mkdir -p "$tmp/kitbin" "$tmp/standin" "$tmp/proc/driver/nvidia"
printf '#!/bin/sh\necho "icd=${AMD_VULKAN_ICD:-unset}" > "$VKCHECK_ENV"\ncat "$VKCHECK_OUT"\n' > "$tmp/kitbin/vkcheck"; chmod +x "$tmp/kitbin/vkcheck"
printf '#!/bin/sh\ncat "$VKINFO_OUT"\n' > "$tmp/standin/vulkaninfo"; chmod +x "$tmp/standin/vulkaninfo"
printf '#!/bin/sh\necho "driver_version, name, vbios_version, pcie.link.gen.current, pcie.link.width.current, memory.total [MiB]"\necho "580.95.05, NVIDIA GeForce RTX 5080, 98.03.1e.00.f1, 5, 16, 16303 MiB"\n' > "$tmp/standin/nvidia-smi"; chmod +x "$tmp/standin/nvidia-smi"
cat > "$tmp/proc/driver/nvidia/version" <<'NV'
NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  580.95.05  Release Build  (archlinux-builder@archlinux)  Mon Oct  6 2025
GCC version:  gcc version 15.2.1 20250813 (GCC)
NV
decide() { # decide <sysfs root> <vkcheck output file> <vulkaninfo output file>: kit_decide_driver in a subshell with stand-in tools, prints facts.txt
  local rd=$tmp/run-$RANDOM
  mkdir -p "$rd"
  (
    export WDB_SYSFS_ROOT=$1 WDB_PROC_ROOT=$tmp/proc VKCHECK_ENV=$tmp/vkcheck-env.txt VKCHECK_OUT=$2 VKINFO_OUT=${3:-/dev/null} PATH="$tmp/standin:$PATH"
    gpu_a=$(gpu_a_bdf)
    kit_decide_driver "$rd" "$tmp/kitbin"
  ) > /dev/null 2>&1
  cat "$rd/facts.txt" 2>/dev/null
}
f=$(decide "$tmp/nv-one" "$tmp/vkcheck-nv.txt")
case $f in *"gpu_vendor=nvidia"*"gpu_driver=nvidia"*"gpu_driver_source=vkcheck"*"gpu_driver_id=4"*"gpu_driver_version=580.95.05"*) echo "ok   driver fact, RTX 5080 from vkcheck: nvidia, id 4, 580.95.05";; *) echo "FAIL driver fact from vkcheck: $f"; fail=1;; esac
case $f in *"nvidia_kernel_modules=open"*) echo "ok   driver fact: the open kernel modules are recognised";; *) echo "FAIL open kernel modules: $f"; fail=1;; esac
case $f in *"nvidia_smi="*"580.95.05, NVIDIA GeForce RTX 5080"*"16303 MiB"*) echo "ok   driver fact: nvidia-smi csv recorded";; *) echo "FAIL nvidia-smi csv: $f"; fail=1;; esac
f=$(decide "$tmp/nv-one" "$tmp/vkcheck-none.txt" "$tmp/vkinfo-nv.txt")
case $f in *"gpu_driver=nvidia"*"gpu_driver_source=vulkaninfo"*"gpu_driver_id=DRIVER_ID_NVIDIA_PROPRIETARY"*) echo "ok   driver fact: vkcheck without a device line falls back to vulkaninfo";; *) echo "FAIL vulkaninfo fallback: $f"; fail=1;; esac
r=$tmp/card-radv; card "$r" $XT $((16 * GIB)) 1 0000:04:00.0
f=$(decide "$r" "$tmp/vkcheck-radv.txt")
case $f in *"gpu_vendor=amd"*"gpu_driver=radv"*"gpu_driver_version=Mesa 26.2.4-arch1.1"*) echo "ok   driver fact, RX 9070 XT from vkcheck: radv, Mesa version kept";; *) echo "FAIL RADV driver fact: $f"; fail=1;; esac
check "driver fact runs vkcheck with AMD_VULKAN_ICD=RADV (amdvlk must not win)" "icd=RADV" "$(cat "$tmp/vkcheck-env.txt")"
case $f in *nvidia_smi*) echo "FAIL a RADV run records NVIDIA facts: $f"; fail=1;; *) echo "ok   driver fact: a RADV run has no NVIDIA lines";; esac
# no Vulkan answer at all (no vkcheck, no vulkaninfo): the kernel driver bound in sysfs
mkdir -p "$tmp/emptybin"; printf '#!/bin/sh\nexit 0\n' > "$tmp/emptybin/vulkaninfo"; chmod +x "$tmp/emptybin/vulkaninfo"  # a Vulkan that says nothing
rm -rf "$tmp/sys-amdbound"; r=$tmp/sys-amdbound; card "$r" $XT $((16 * GIB)) 1 0000:04:00.0
mkdir -p "$r/drivers/amdgpu"; ln -s "$r/drivers/amdgpu" "$r/devices/pci0000:00/0000:04:00.0/$XT/driver"
rd=$tmp/run-sysfs; mkdir -p "$rd"
( WDB_SYSFS_ROOT=$r WDB_PROC_ROOT=$tmp/noproc PATH="$tmp/emptybin:/usr/bin:/bin" gpu_a=""; export gpu_a; kit_decide_driver "$rd" "$tmp/emptybin" ) > /dev/null 2>&1
f=$(cat "$rd/facts.txt")
case $f in *"gpu_driver=radv"*"RADV ASSUMED"*"gpu_kernel_driver=amdgpu"*) echo "ok   driver fact: amdgpu bound and no Vulkan answer is radv, marked ASSUMED";; *) echo "FAIL sysfs fallback: $f"; fail=1;; esac

# kit_radv_only / kit_iso_gate: skip (exit 77) on another driver, pass on RADV and when nothing was decided
skip() { echo "SKIP: $*"; exit 77; }
# Ruling 62: without --with-isolation (KIT_WITH_ISOLATION unset) kit_iso_gate skips on EVERY driver, RADV included, with the reason
for drv in radv nvidia ''; do
  check "ruling 62: kit_iso_gate without --with-isolation skips (driver '${drv}'), exit 77" 77 "$( (unset KIT_WITH_ISOLATION; KIT_DRIVER=$drv rundir='' kit_iso_gate) >/dev/null; echo $?)"
done
case $( (unset KIT_WITH_ISOLATION; KIT_DRIVER=radv rundir='' kit_iso_gate) ) in
  "SKIP: the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default (ruling 62: it reset two machines on 2026-11-20); start the kit with --with-isolation"*) echo "ok   ruling 62: the skip gives the reason and the option" ;;
  *) echo "FAIL ruling 62 skip text: $( (unset KIT_WITH_ISOLATION; KIT_DRIVER=radv rundir='' kit_iso_gate) )"; fail=1 ;;
esac
case $( (unset KIT_WITH_ISOLATION; KIT_DRIVER=radv rundir='' kit_iso_note) ) in *"not run: the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default (ruling 62"*) echo "ok   ruling 62: kit_iso_note says not run and why";; *) echo "FAIL ruling 62 kit_iso_note"; fail=1;; esac
mkdir -p "$tmp/isorun"; echo with_isolation=1 > "$tmp/isorun/facts.txt"
check "ruling 62: a run directory started with --with-isolation keeps it (facts.txt)" 0 "$( (unset KIT_WITH_ISOLATION; KIT_DRIVER=radv rundir=$tmp/isorun kit_iso_gate) >/dev/null; echo $?)"
case $( (KIT_WITH_ISOLATION=1 KIT_DRIVER=radv rundir='' kit_iso_gate) ) in
  "WARNING: the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines on 2026-11-20 (ruling 62)."*"WARNING: run it only attended, on a machine whose owner agrees"*) echo "ok   ruling 62: with --with-isolation the step prints the two warning lines first" ;;
  *) echo "FAIL ruling 62 warning lines"; fail=1 ;;
esac
# kit_gpus.sh removes an inherited WDB_TEST_ISOLATE unless --with-isolation (KIT_WITH_ISOLATION=1) was given
check "ruling 62: sourcing kit_gpus.sh drops an inherited WDB_TEST_ISOLATE" "unset dropped=got" \
  "$(env -u KIT_WITH_ISOLATION WDB_TEST_ISOLATE=got bash -c '. "$1/scripts/kit_gpus.sh"; echo "${WDB_TEST_ISOLATE:-unset} dropped=$kit_iso_env_dropped"' _ "$root")"
check "ruling 62: with KIT_WITH_ISOLATION=1 it is kept" "got dropped=" \
  "$(env KIT_WITH_ISOLATION=1 WDB_TEST_ISOLATE=got bash -c '. "$1/scripts/kit_gpus.sh"; echo "${WDB_TEST_ISOLATE:-unset} dropped=$kit_iso_env_dropped"' _ "$root")"
# WDB_KIT_SKIP: a listed step skips with its reason, an unlisted one runs
check "WDB_KIT_SKIP: a listed step skips, exit 77" 77 "$( (WDB_KIT_SKIP=recon,hostshare_same kit_skip_requested hostshare_same) >/dev/null; echo $?)"
check "WDB_KIT_SKIP: the reason" "SKIP: skipped by WDB_KIT_SKIP" "$( (WDB_KIT_SKIP=hostshare_same kit_skip_requested hostshare_same) )"
check "WDB_KIT_SKIP: an unlisted step runs" 0 "$( (WDB_KIT_SKIP=hostshare kit_skip_requested hostshare_same) >/dev/null; echo $?)"
check "WDB_KIT_SKIP: unset, every step runs" 0 "$( (unset WDB_KIT_SKIP; kit_skip_requested recon) >/dev/null; echo $?)"
for kit in run_stage0.sh run_stage1.sh run_stage2.sh; do
  grep -q 'kit_skip_requested "\$step_name"' "$root/scripts/$kit" && echo "ok   $kit honours WDB_KIT_SKIP" || { echo "FAIL $kit does not call kit_skip_requested"; fail=1; }
done
export KIT_WITH_ISOLATION=1  # the driver checks below are those of a kit started with --with-isolation
check "kit_iso_gate on nvidia skips, exit 77" 77 "$( (KIT_DRIVER=nvidia kit_iso_gate) >/dev/null; echo $?)"
check "kit_iso_gate on radv passes" 0 "$( (KIT_DRIVER=radv kit_iso_gate) >/dev/null; echo $?)"
check "kit_iso_gate with no driver decided passes" 0 "$( (KIT_DRIVER='' rundir='' kit_iso_gate) >/dev/null; echo $?)"
case $( (KIT_DRIVER=nvidia kit_iso_gate) ) in *"buffer device addresses (every D3D12 game through vkd3d-proton, and DXVK 2.7+) still runs with B executing is the layer's own decision"*) echo "ok   the isolation skip says what it means for the user";; *) echo "FAIL isolation skip text"; fail=1;; esac
check "kit_radv_only on nvidia skips, exit 77" 77 "$( (KIT_DRIVER=nvidia kit_radv_only "the Mesa gate") >/dev/null; echo $?)"
unset KIT_WITH_ISOLATION

# ---- NVIDIA kernel messages -----------------------------------------------------------------------------------------------------
kd=$tmp/kern; mkdir -p "$kd/kernel"
printf '[ 10.1] NVRM: loading NVIDIA UNIX Open Kernel Module for x86_64  580.95.05\n[ 11.0] amdgpu 0000:74:00.0: something\n[ 99.2] NVRM: Xid (PCI:0000:01:00): 79, pid=1234, GPU has fallen off the bus.\n[ 99.3] unrelated\n' > "$kd/raw"
sfx=$(WDB_SYSFS_ROOT=$tmp/nv-one kit_kernel_nvidia "$kd/raw" "$kd/kernel" auto)
check "kit_kernel_nvidia: the README suffix counts NVRM and Xid lines" "; nvidia lines: 2; Xid lines: 1" "$sfx"
echo '100.00 400.00' > "$kd/uptime"   # booted 100 s ago; the run started 5 s ago: only the line stamped 99.2 is in its window
sfx=$(WDB_SYSFS_ROOT=$tmp/nv-one kit_kernel_nvidia "$kd/raw" "$kd/kernel" win "$(( $(date +%s) - 5 ))" "$kd/uptime")
check "kit_kernel_nvidia: with the run's start only the run's window is kept" "; nvidia lines: 1; Xid lines: 1" "$sfx"
check "kit_kernel_nvidia: the window's file holds the Xid line only" "[ 99.2] NVRM: Xid (PCI:0000:01:00): 79, pid=1234, GPU has fallen off the bus." "$(cat "$kd/kernel/dmesg-nvidia-win.txt")"
rm -f "$kd/kernel/dmesg-nvidia-win.txt"
kit_kernel_amdgpu "$kd/raw" "$kd/kernel" all
check "kit_kernel_amdgpu: without the run's start every amdgpu line (the ring buffer)" "[ 11.0] amdgpu 0000:74:00.0: something" "$(cat "$kd/kernel/dmesg-amdgpu-all.txt")"
printf '[ 11.0] amdgpu 0000:79:00.0: ring gfx timeout\n   continuation of the old line\n[ 99.5] amdgpu 0000:79:00.0: in window\n' > "$kd/raw2"
kit_kernel_amdgpu "$kd/raw2" "$kd/kernel" win "$(( $(date +%s) - 5 ))" "$kd/uptime"
check "kit_kernel_amdgpu: with the run's start the earlier amdgpu lines are left out" "[ 99.5] amdgpu 0000:79:00.0: in window" "$(cat "$kd/kernel/dmesg-amdgpu-win.txt")"
rm -f "$kd/kernel/dmesg-amdgpu-win.txt" "$kd/kernel/dmesg-amdgpu-all.txt"
check "kit_kernel_nvidia: nothing without an NVIDIA device" "" "$(WDB_SYSFS_ROOT=$tmp/card-radv kit_kernel_nvidia "$kd/raw" "$kd/kernel" other)"
alert=$(WDB_SYSFS_ROOT=$tmp/nv-one kit_xid_alert "$kd")
case $alert in "!!! NVIDIA Xid in dmesg"*"Xid (PCI:0000:01:00): 79"*) echo "ok   an Xid in dmesg only is shouted, with the caveat that dmesg is the whole boot";; *) echo "FAIL Xid alert (dmesg): $alert"; fail=1;; esac
printf '2026-11-18T10:00:00+0100 host kernel: NVRM: Xid (PCI:0000:01:00): 13, Graphics Exception\n' > "$kd/kernel/journal-kernel-auto.txt"
alert=$(kit_xid_alert "$kd")
case $alert in "!!! NVIDIA Xid during this run"*) echo "ok   an Xid in the journal of the run window is shouted as during this run";; *) echo "FAIL Xid alert (journal): $alert"; fail=1;; esac
mkdir -p "$tmp/kern-clean/kernel"; echo 'NVRM: loading driver' > "$tmp/kern-clean/kernel/dmesg-nvidia-auto.txt"
check "kit_xid_alert: silent without an Xid" "" "$(kit_xid_alert "$tmp/kern-clean")"

# vk_summary_index (run_stage1.sh): the GPU index of a PCI vendor / device ID in `vulkaninfo --summary`.
awk '/^vk_summary_index\(\) \{/ {on = 1} on {print} on && /^\}/ {exit}' "$root/scripts/run_stage1.sh" > "$tmp/vk.sh"
# shellcheck disable=SC1091
. "$tmp/vk.sh"
cat > "$tmp/summary.txt" <<'SUM'
Devices:
========
GPU0:
	apiVersion         = 1.4.311
	driverVersion      = 25.1.0
	vendorID           = 0x1002
	deviceID           = 0x164e
	deviceType         = PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
	deviceName         = AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO)
GPU1:
	apiVersion         = 1.4.311
	vendorID           = 0x1002
	deviceID           = 0x7550
	deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
	deviceName         = AMD Radeon RX 9070 XT (RADV GFX1201)
GPU2:
	vendorID           = 0x1002
	deviceID           = 0x7550
	deviceName         = AMD Radeon RX 9070 XT (RADV GFX1201)
GPU3:
	vendorID           = 0x10005
	deviceID           = 0x0000
	deviceName         = llvmpipe
SUM
check "vk_summary_index: the iGPU is GPU0" 0 "$(vk_summary_index "$tmp/summary.txt" 0x1002 0x164e)"
check "vk_summary_index: the 9070 XT is GPU1" 1 "$(vk_summary_index "$tmp/summary.txt" 0x1002 0x7550)"
check "vk_summary_index: a second card with the same ID is the 2nd match" 2 "$(vk_summary_index "$tmp/summary.txt" 0x1002 0x7550 2)"
check "vk_summary_index: case-insensitive" 0 "$(vk_summary_index "$tmp/summary.txt" 0x1002 0x164E)"
check "vk_summary_index: no match prints nothing" "" "$(vk_summary_index "$tmp/summary.txt" 0x1002 0x7551)"

# the stage scripts' exit status follows their steps (kit-f 2026-11-18: run_stage1.sh exited 0 with vkcube_mirror TIMEOUT)
cat > "$tmp/stage-summary.txt" <<'SUM'
step                   status   exit  secs   note
recon                  ok       0     3
vkcube_mirror          TIMEOUT  124   180    hit the 180s step limit
smoke_mirror_win       SKIPPED  77    0      needs a display
afr_alive              FAIL     1     12     NOT ALIVE
kernel                 CRASHED  255   40     the machine rebooted
Decision table (mode dual): FAIL 1 2
afr gate FAIL 1 2 3
SUM
check "kit_steps_failed: TIMEOUT, FAIL and CRASHED rows, not SKIPPED, not table lines" "vkcube_mirror afr_alive kernel" "$(kit_steps_failed "$tmp/stage-summary.txt" | tr '\n' ' ' | sed 's/ $//')"
kit_exit_status run_stage1 "$tmp/stage-summary.txt" > "$tmp/exit.out"; check "kit_exit_status: returns 1 when a step failed" 1 "$?"
check "kit_exit_status: names them in one line" "run_stage1: exit 1: step(s) FAIL, TIMEOUT or CRASHED: vkcube_mirror afr_alive kernel (the table above has the reasons)" "$(cat "$tmp/exit.out")"
printf 'step status exit secs note\nrecon ok 0 3\nx SKIPPED 77 0 why\n' > "$tmp/stage-ok.txt"
kit_exit_status run_stage1 "$tmp/stage-ok.txt" > "$tmp/exit.out"; check "kit_exit_status: ok and SKIPPED rows exit 0" 0 "$?"
check "kit_exit_status: ... and print nothing" "" "$(cat "$tmp/exit.out")"
for n in 0 1 2 3; do
  check "run_stage$n.sh: ends with the exit status of its steps" 1 "$(tail -2 "$root/scripts/run_stage$n.sh" | grep -c 'kit_exit_status run_stage'"$n"' "\$summary" || exit 1')"
done

[ "$fail" -eq 0 ] && echo "test-kit-gpus: PASS" || echo "test-kit-gpus: FAIL"
exit "$fail"
