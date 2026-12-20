#!/usr/bin/env bash
# run_stage3.sh facts test (no GPU needed): the sysfs readers and the choice of A and B against fake sysfs trees (WDB_SYSFS_ROOT),
# and the pure parsers (p2p_bench routes, MangoHud log statistics, the decision table) against canned input.
# Trees: one card; two cards on CPU lanes with the display on the second; two cards with B on a chipset x4 link; two cards + an iGPU
# (display on the card, on the iGPU, on both cards); overrides WDB_GPU_A / WDB_GPU_B; three discrete cards.
# A tree mimics sysfs: every bridge is a directory inside its parent, the card inside its last bridge, bus/pci/devices/<bdf> is a
# symlink to the card, class/drm/cardN a symlink to a directory whose `device` is a symlink to the card, connectors are cardN-<name>/status.
# Run: scripts/test-kit-twocard.sh   (bash >= 4, no root, no Docker)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
kit=$root/scripts/run_stage3.sh
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
fail=0
check() { # check <label> <expected> <actual>
  if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; fail=1; fi
}
contains() { # contains <label> <needle> <haystack>
  case $3 in *"$2"*) echo "ok   $1" ;; *) echo "FAIL $1: '$2' not in: $3"; fail=1 ;; esac
}

# Load the kit's functions without running it: from `name() {` to the closing brace in column 0.
fn() { awk -v n="$1" '$0 ~ "^" n "\\(\\) \\{" {on = 1} on {print} on && /^\}/ {exit}' "$kit"; }
{
  echo 'set -u'
  echo ". '$root/scripts/kit_gpus.sh'"   # kit_init_min_vram, display_devices, amd_display_devices, count_gpus, gpu_a_bdf, kit_pair_check
  for f in field fv rd norm_bdf link_of pci_chain_scan bar0_mib \
    connected_by_card choose_ab kernel_trouble kernel_sources p2p_routes mh_stats role_of util_summary link_dist fact getfact; do fn "$f"; done
  echo 'chain_text="" chain_n=0 chain_lanes=unknown chain_slot="" sel_a="" sel_b="" sel_why_a="" sel_why_b="" sel_warn=""'
} > "$tmp/fn.sh"
# shellcheck disable=SC1091
. "$tmp/fn.sh"

GIB=1073741824
# pcidir <root> <bdf>...: create the nested directories of a path (outermost first) and print the innermost.
node() { # node <root> <parent dir|-> <bdf> <vendor> <class> <device> <cur GT/s> <cur w> <max GT/s> <max w>
  local r=$1 par=$2 bdf=$3 d
  if [ "$par" = - ]; then d=$r/devices/pci0000:00/$bdf; else d=$par/$bdf; fi
  mkdir -p "$d" "$r/bus/pci/devices"
  echo "$4" > "$d/vendor"; echo "$5" > "$d/class"; echo "$6" > "$d/device"
  echo "$7 GT/s PCIe" > "$d/current_link_speed"; echo "$8" > "$d/current_link_width"
  echo "$9 GT/s PCIe" > "$d/max_link_speed"; echo "${10}" > "$d/max_link_width"
  [ "$5" != 0x060400 ] || ln -sfn "$d" "$r/bus/pci/devices/$bdf"  # bridges are listed in bus/pci/devices as well
  printf '%s\n' "$d"
}
# gpu <root> <bdf> <vram> <boot> <cur GT/s> <cur w> <bar0 MiB> <parent dir>: a card inside a directory
gpu() {
  local r=$1 bdf=$2 par=$8 d
  d=$(node "$r" "$par" "$bdf" 0x1002 0x030000 0x7550 "$5" "$6" 32.0 16)
  echo "$3" > "$d/mem_info_vram_total"; echo "$4" > "$d/boot_vga"
  printf '0x%016x 0x%016x 0x000000000014220c\n' 0 $(($7 * 1048576 - 1)) > "$d/resource"
  ln -s "$d" "$r/bus/pci/devices/$bdf"
  printf '%s\n' "$d"
}
# cpu_path <root> <n> <bus>: root port (AMD) -> switch up -> switch down; prints the switch-down dir. n makes the names unique.
cpu_path() {
  local rp up dn
  rp=$(node "$1" - 0000:00:0$2.1 0x1022 0x060400 0x14ab 32.0 8 32.0 8)
  up=$(node "$1" "$rp" 0000:$3:00.0 0x1002 0x060400 0x1478 32.0 8 32.0 16)
  dn=$(node "$1" "$up" 0000:$4:00.0 0x1002 0x060400 0x1479 32.0 8 32.0 16)
  printf '%s\n' "$dn"
}
# chipset_path <root> <n> <bus up> <bus down> <bus sw up> <bus sw dn>: root port -> chipset up -> chipset down (x4 8 GT/s) -> switch pair
chipset_path() {
  local rp cu cd up dn
  rp=$(node "$1" - 0000:00:0$2.2 0x1022 0x060400 0x14ab 32.0 4 32.0 4)
  cu=$(node "$1" "$rp" 0000:$3:00.0 0x1022 0x060400 0x43f4 32.0 4 32.0 4)
  cd=$(node "$1" "$cu" 0000:$4:08.0 0x1022 0x060400 0x43f5 8.0 4 8.0 4)
  up=$(node "$1" "$cd" 0000:$5:00.0 0x1002 0x060400 0x1478 8.0 4 8.0 16)
  dn=$(node "$1" "$up" 0000:$6:00.0 0x1002 0x060400 0x1479 8.0 4 8.0 16)
  printf '%s\n' "$dn"
}
igpu() { # igpu <root> <vram> <boot>: the iGPU behind the CPU's GPP bridge 00:08.1
  local br d
  br=$(node "$1" - 0000:00:08.1 0x1022 0x060400 0x14b5 16.0 16 16.0 16)
  d=$(node "$1" "$br" 0000:0e:00.0 0x1002 0x030000 0x13c0 16.0 16 16.0 16)
  echo "$2" > "$d/mem_info_vram_total"; echo "$3" > "$d/boot_vga"
  ln -s "$d" "$1/bus/pci/devices/0000:0e:00.0"
}
connector() { # connector <root> <card name> <bdf> <connector> <status>
  mkdir -p "$1/class/drm/$2-$4"
  [ -e "$1/class/drm/$2" ] || { mkdir -p "$1/class/drm/$2x"; ln -s "$1/bus/pci/devices/$3" "$1/class/drm/$2x/device"; ln -s "$2x" "$1/class/drm/$2"; }
  echo "$5" > "$1/class/drm/$2-$4/status"
  # the reading every tool uses (ruling 53): <bdf>/drm/cardN/cardN-<connector>/status
  mkdir -p "$1/bus/pci/devices/$3/drm/$2/$2-$4"
  echo "$5" > "$1/bus/pci/devices/$3/drm/$2/$2-$4/status"
}
run() { # run <root> <function> [args]: with the tree as /sys
  local r=$1
  shift
  WDB_SYSFS_ROOT=$r sys=$r "$@"
}
A=0000:03:00.0 B=0000:08:00.0 C=0000:0b:00.0

# ---- one card -----------------------------------------------------------------------------------------------------------------
r=$tmp/one; gpu "$r" $A $((16 * GIB)) 1 2.5 16 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
connector "$r" card1 $A DP-1 connected; connector "$r" card1 $A HDMI-A-1 disconnected
check "one card: count" 1 "$(run "$r" count_amd_gpus)"
run "$r" choose_ab
check "one card: A" $A "$sel_a"
check "one card: no B" "" "$sel_b"
contains "one card: A drives the display" "drives the display (1 connected" "$sel_why_a"
run "$r" pci_chain_scan $A
check "one card: lanes" cpu "$chain_lanes"
check "one card: three bridges above (root port + the card's switch pair)" 3 "$(printf '%s' "$chain_text" | grep -c bridge)"
check "one card: only the root port counts" 1 "$chain_n"
check "one card: BAR0 is 16 GiB (ReBAR on)" 16384 "$(run "$r" bar0_mib $A)"
check "one card: link of the card" "2.5 16 32.0 16" "$(run "$r" link_of "$r/bus/pci/devices/$A")"
check "one card: connected connectors" "$A 1" "$(run "$r" connected_by_card)"
r=$tmp/one-nobar; gpu "$r" $A $((16 * GIB)) 1 32.0 16 256 "$(cpu_path "$r" 1 01 02)" > /dev/null
check "one card: BAR0 of 256 MiB (ReBAR off)" 256 "$(run "$r" bar0_mib $A)"

# ---- two identical NVIDIA cards: the vendor-neutral choice of A and B ------------------------------------------------------------
r=$tmp/two-nv
nvgpu() { # nvgpu <root> <bdf> <boot> <parent dir>: an RTX 5080 (no VRAM size in sysfs) behind a CPU root port
  local d
  d=$(node "$1" "$4" "$2" 0x10de 0x030000 0x2c02 32.0 8 32.0 16)
  echo "$3" > "$d/boot_vga"
  ln -s "$d" "$1/bus/pci/devices/$2"
}
nvgpu "$r" $A 0 "$(node "$r" - 0000:00:01.1 0x1022 0x060400 0x14ab 32.0 8 32.0 8)"
nvgpu "$r" $B 1 "$(node "$r" - 0000:00:02.1 0x1022 0x060400 0x14ab 32.0 8 32.0 8)"
connector "$r" card1 $B DP-1 connected
check "two NVIDIA cards: count" 2 "$(run "$r" count_gpus)"
check "two NVIDIA cards: the AMD count stays 0" 0 "$(run "$r" count_amd_gpus)"
run "$r" choose_ab
check "two NVIDIA cards: A is the one with the display, B the other" "$B $A" "$sel_a $sel_b"
check "two NVIDIA cards: no warnings" "" "$sel_warn"
check "two NVIDIA cards: a matching pair" "" "$(run "$r" kit_pair_check)"
r=$tmp/mixed
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
nvgpu "$r" $B 1 "$(node "$r" - 0000:00:02.1 0x1022 0x060400 0x14ab 32.0 8 32.0 8)"
check "AMD + NVIDIA: refused for two cards" "mixed cards:" "$(run "$r" kit_pair_check | cut -c1-12)"

# ---- two cards on CPU lanes, the display on the second -----------------------------------------------------------------------
r=$tmp/two
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
connector "$r" card2 $B DP-1 connected
check "two cards: count" 2 "$(run "$r" count_amd_gpus)"
run "$r" choose_ab
check "two cards: A is the card with the display (not the lower address)" $B "$sel_a"
check "two cards: B is the other" $A "$sel_b"
contains "two cards: why B" "the other discrete card" "$sel_why_b"
check "two cards: no warnings" "" "$sel_warn"
# Two identical cards (one vendor, one device ID, one VRAM size): stage 0-2's WDB_GPU_A (kit_gpus.sh gpu_a_bdf) is the card with the
# display too, not the lower address the VRAM tie used to leave.
check "two identical cards: gpu_a_bdf = choose_ab's A (the display card)" "$B" "$(run "$r" gpu_a_bdf)"
check "two identical cards: a matching pair" "" "$(run "$r" kit_pair_check)"
check "two identical cards: kit_connected_by_card = connected_by_card" "$(run "$r" connected_by_card)" "$(run "$r" kit_connected_by_card)"
check "two identical cards: two AMD lines, one device ID" "2 0x7550" "$(run "$r" display_devices | awk '{n++; id[$7] = 1} END {k = 0; for (i in id) {k++; v = i}; print n, (k == 1 ? v : "mixed")}')"
for c in $A $B; do run "$r" pci_chain_scan $c; check "two cards: $c on CPU lanes" cpu "$chain_lanes"; done
WDB_GPU_A=$A run "$r" choose_ab
check "override WDB_GPU_A: A" $A "$sel_a"
check "override WDB_GPU_A: B follows" $B "$sel_b"
contains "override WDB_GPU_A: reason" "WDB_GPU_A" "$sel_why_a"
WDB_GPU_A=03:00.0 WDB_GPU_B=08:00.0 run "$r" choose_ab
check "override with short addresses: A" $A "$sel_a"
check "override with short addresses: B" $B "$sel_b"
WDB_GPU_A=$A WDB_GPU_B=$A run "$r" choose_ab
contains "A = B is warned about" "same device" "$sel_warn"
WDB_GPU_A=0000:99:00.0 run "$r" choose_ab
contains "an unknown A is warned about" "not a discrete GPU found in sysfs" "$sel_warn"

# ---- both cards have displays: the one with more connectors, a warning --------------------------------------------------------
connector "$r" card1 $A DP-1 connected; connector "$r" card1 $A DP-2 connected
run "$r" choose_ab
check "both with displays: most connectors wins" $A "$sel_a"
contains "both with displays: warning" "both discrete cards have connected displays" "$sel_warn"

# ---- no display on either: boot_vga, then the address (ruling 53: no VRAM) ----------------------------------------------------------------
r=$tmp/two-nodisp
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
run "$r" choose_ab
check "no display: boot_vga" $B "$sel_a"
contains "no display: why" "boot_vga" "$sel_why_a"
r=$tmp/two-nodisp2
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
run "$r" choose_ab
check "no display, no boot_vga: the lowest address" $A "$sel_a"
contains "no display, no boot_vga: warned" "no display connected and no boot_vga" "$sel_warn"
r=$tmp/two-nodisp3
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((24 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
run "$r" choose_ab
check "no display, no boot_vga, the other card larger: still the lowest address" $A "$sel_a"
check "no display, different sizes: gpu_a_bdf agrees" $A "$(run "$r" gpu_a_bdf)"

# ---- two cards, B on a chipset x4 link ---------------------------------------------------------------------------------------
r=$tmp/chipset
gpu "$r" $A $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 8.0 4 16384 "$(chipset_path "$r" 2 04 05 06 07)" > /dev/null
connector "$r" card1 $A DP-1 connected
run "$r" pci_chain_scan $A
check "chipset case: A on CPU lanes" cpu "$chain_lanes"
run "$r" pci_chain_scan $B
check "chipset case: B behind the chipset" chipset "$chain_lanes"
check "chipset case: B has three non-AMD-GPU bridges above it" 3 "$chain_n"
contains "chipset case: the chipset downstream port's link is listed" "43f5 class 0x060400 link 8.0 GT/s x4" "$chain_text"
check "chipset case: B's own link" "8.0 4 32.0 16" "$(run "$r" link_of "$r/bus/pci/devices/$B")"
run "$r" choose_ab
check "chipset case: A is the display card" $A "$sel_a"
check "chipset case: B" $B "$sel_b"

# ---- two cards + an iGPU ---------------------------------------------------------------------------------------------------------
r=$tmp/two-igpu
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
igpu "$r" $((2 * GIB)) 1
connector "$r" card1 $B DP-1 connected
check "two cards + iGPU: count (the iGPU does not count)" 2 "$(run "$r" count_amd_gpus)"
run "$r" choose_ab
check "two cards + iGPU: A is the display card, not boot_vga (the iGPU)" $B "$sel_a"
check "two cards + iGPU: B is the other card, never the iGPU" $A "$sel_b"
contains "two cards + iGPU as boot_vga: the compositor is not on A" "THE COMPOSITOR IS PROBABLY NOT ON CARD A: boot_vga is 0000:0e:00.0" "$sel_warn"
check "two cards + iGPU as boot_vga: recorded" no "$sel_kwin_ok"
sel_warn=""; KWIN_DRM_DEVICES="/dev/dri/by-path/pci-$B-card:/dev/dri/by-path/pci-0000:0e:00.0-card" run "$r" choose_ab
check "two cards + iGPU, KWIN_DRM_DEVICES names A first: no warnings" "" "$sel_warn"
check "two cards + iGPU, KWIN_DRM_DEVICES names A first: compositor on A" yes "$sel_kwin_ok"
r=$tmp/two-bootb
gpu "$r" $A $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
connector "$r" card2 $B DP-1 connected
run "$r" choose_ab
check "display on the second card, boot_vga on the first: A is the display card" $B "$sel_a"
contains "display on the second card, boot_vga on the first: warned" "boot_vga is $A" "$sel_warn"
r=$tmp/two-igpu
run "$r" pci_chain_scan 0000:0e:00.0
check "iGPU: lanes cpu (behind the GPP bridge)" cpu "$chain_lanes"
r=$tmp/two-igpu-disp
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
igpu "$r" $((2 * GIB)) 1
connector "$r" card0 0000:0e:00.0 DP-1 connected
run "$r" choose_ab
check "display on the iGPU: A is a discrete card" $A "$sel_a"
contains "display on the iGPU: warning" "connected to the iGPU" "$sel_warn"

# ---- three discrete cards -----------------------------------------------------------------------------------------------------------
r=$tmp/three
gpu "$r" $A $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
gpu "$r" $B $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 2 04 05)" > /dev/null
gpu "$r" $C $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 3 0c 0d)" > /dev/null
run "$r" choose_ab
check "three cards: A boot_vga, B the lowest of the others" "$A $B" "$sel_a $sel_b"
contains "three cards: warning" "3 discrete GPUs found" "$sel_warn"

# ---- stage 0-2's A (kit_gpus.sh gpu_a_bdf) is run_stage3.sh's A on every tree with two or more identical cards ---------------------
for t in two two-nodisp two-nodisp2 chipset two-igpu two-bootb two-igpu-disp three two-nv; do
  r=$tmp/$t
  run "$r" choose_ab
  check "gpu_a_bdf = choose_ab's A ($t)" "$sel_a" "$(run "$r" gpu_a_bdf)"
done

# ---- no sysfs at all ----------------------------------------------------------------------------------------------------------------
r=$tmp/empty; mkdir -p "$r"
run "$r" choose_ab
check "no GPU: no A" "" "$sel_a"
check "no GPU: count" 0 "$(run "$r" count_amd_gpus)"

# ---- norm_bdf -------------------------------------------------------------------------------------------------------------------------
check "norm_bdf adds the domain" 0000:03:00.0 "$(norm_bdf 03:00.0)"
check "norm_bdf lower-cases" 0000:0a:00.0 "$(norm_bdf 0000:0A:00.0)"

# ---- p2p_bench routes: MB/s and ms per frame ------------------------------------------------------------------------------------------
cat > "$tmp/p2p.txt" <<'EOT'
p2p_rgba8_bytes=14745600
p2p_rgba8_mb=14.7
p2p_rgba8_a_placement=vram
p2p_rgba8_a_gbps=24.00
p2p_rgba8_b_placement=vram
p2p_rgba8_b_gbps=12.00
p2p_rgba8_c_bounce_serial_gbps=6.00
p2p_rgba8_c_placement=gtt
p2p_rgba8_c_gbps=6.00
p2p_rgba16f_bytes=29491200
p2p_rgba16f_a_placement=vram
p2p_rgba16f_a_gbps=24.00
p2p_ref_rgba8_bytes=29491200
p2p_ref_rgba8_a_placement=vram
p2p_ref_rgba8_a_gbps=0.00
p2p_rgba8_a_unknown_placement_gbps=1.00
EOT
routes=$(p2p_routes "$tmp/p2p.txt")
check "p2p routes: rgba8 route a" "rgba8 a vram 24.00 24000 0.61 14745600" "$(printf '%s\n' "$routes" | sed -n 1p)"
check "p2p routes: rgba8 route b" "rgba8 b vram 12.00 12000 1.23 14745600" "$(printf '%s\n' "$routes" | sed -n 2p)"
check "p2p routes: rgba8 route c is the bounce, the serial key is not a route" "rgba8 c gtt 6.00 6000 2.46 14745600" "$(printf '%s\n' "$routes" | sed -n 3p)"
check "p2p routes: rgba16f at twice the bytes, same speed, twice the time" "rgba16f a vram 24.00 24000 1.23 29491200" "$(printf '%s\n' "$routes" | sed -n 4p)"
check "p2p routes: a zero rate gives 0 ms, not a division error" "ref_rgba8 a vram 0.00 0 0.00 29491200" "$(printf '%s\n' "$routes" | sed -n 5p)"
check "p2p routes: five routes" 5 "$(printf '%s\n' "$routes" | grep -c .)"

# ---- MangoHud statistics ----------------------------------------------------------------------------------------------------------------
{
  echo 'os,cpu,gpu,ram,kernel,driver,cpuscheduler'
  echo 'Arch,x,y,1,7.2,radv,sched'
  echo 'fps,frametime,cpu_load,gpu_load,cpu_mhz'
  for i in $(seq 1 99); do echo '100,10.0,10,90,4000'; done
  echo '20,50.0,10,90,4000'
} > "$tmp/mh.csv"
check "MangoHud: average, 1% low, worst frametime" "avg_fps=99.2 low1_fps=100.0 max_frametime_ms=50.0 samples=100" "$(mh_stats "$tmp/mh.csv")"
# 98 x 10 ms, 2 x 50 ms: the 99th percentile is 50 ms
{ echo 'fps,frametime'; for i in $(seq 1 98); do echo '100,10'; done; echo '20,50'; echo '20,50'; } > "$tmp/mh2.csv"
check "MangoHud: two slow frames of a hundred set the 1% low" "avg_fps=98.4 low1_fps=20.0 max_frametime_ms=50.0 samples=100" "$(mh_stats "$tmp/mh2.csv")"
echo 'garbage' > "$tmp/mh3.csv"
check "MangoHud: no samples" "no samples" "$(mh_stats "$tmp/mh3.csv")"

# ---- utilisation summary from canned samples ------------------------------------------------------------------------------------------
d=$tmp/util; mkdir -p "$d"
rundir=$tmp/run; mkdir -p "$rundir"; gpu_a=$A; gpu_b=$B; mode=dual
{
  echo 't_unix,card,pci,gpu_busy_pct,vram_used_b,gtt_used_b,sclk_hz,power_uw,temp_mc'
  for t in 1 2 3 4; do
    echo "$t,card1,$A,100,$((2 * GIB)),0,2900000000,300000000,70000"
    echo "$t,card2,$B,$((t * 10)),$GIB,0,1000000000,100000000,50000"
  done
} > "$d/gpu_sysfs.csv"
{
  echo 't,pid,comm,pdev,client,gfx_ns,vram_kib'
  echo "10.0,77,wdb_smoke,$A,5,0,1048576"
  echo "12.0,77,wdb_smoke,$A,5,1000000000,2097152"
  echo "10.0,77,wdb_smoke,$B,6,0,1024"
  echo "12.0,77,wdb_smoke,$B,6,500000000,1024"
} > "$d/fdinfo.csv"
{ echo "1,A,$A,32.0,8"; echo "2,A,$A,2.5,8"; echo "1,B,$B,32.0,4"; echo "2,B,$B,32.0,8"; } > "$d/links.csv"
out=$(util_summary "$d" t1)
contains "util: A is the busy card" "A $A n=4 busy_avg=100 busy_max=100 busy_ge50_samples=4 power_avg_w=300 power_max_w=300 vram_max_mib=2048 sclk_max_mhz=2900 temp_max_c=70" "$out"
contains "util: B averages 25 %" "B $B n=4 busy_avg=25 busy_max=40 busy_ge50_samples=0 power_avg_w=100" "$out"
contains "util: fdinfo, A client busy 50 % of the second (1e9 ns over 2 s)" "client=5 samples_s=2 gfx_busy_pct=50.0" "$out"
contains "util: fdinfo, B client 25 %" "client=6 samples_s=2 gfx_busy_pct=25.0" "$out"
contains "util: the highest link seen under load, with its width" "B $B: 32 GT/s width x8" "$out"
contains "util: loaded link of A is the best sample" "A $A: 32 GT/s width x8" "$out"
contains "util: link spread of A, not only its peak" "A speeds 32GT/s=50% 2.5GT/s=50% median=2.5 n=2 suspended=0" "$out"
# 2026-11-23, two RX 9070 XT: card B's power1_average read 4 W in every sample while it went from idle to 100 % busy at 3141 MHz
d2=$tmp/util-stuck; mkdir -p "$d2"
{
  echo 't_unix,card,pci,gpu_busy_pct,vram_used_b,gtt_used_b,sclk_hz,power_uw,temp_mc'
  echo "1,card1,$A,3,$GIB,0,68000000,262000000,30000"; echo "1,card0,$B,0,$GIB,0,0,4000000,24000"
  echo "2,card1,$A,97,$GIB,0,3100000000,385000000,32000"; echo "2,card0,$B,11,$GIB,0,0,4000000,24000"
  echo "3,card1,$A,96,$GIB,0,3150000000,300000000,32000"; echo "3,card0,$B,100,$GIB,0,3141000000,4000000,25000"
  echo "4,card1,$A,95,$GIB,0,3150000000,310000000,32000"; echo "4,card0,$B,100,$GIB,0,3125000000,4000000,28000"
} > "$d2/gpu_sysfs.csv"
out=$(util_summary "$d2" t2)
contains "util: a power reading stuck while B is busy is 'sensor not reporting', not 4 W" "B $B n=4 busy_avg=53 busy_max=100 busy_ge50_samples=2 power_avg_w=- power_max_w=- power=sensor_not_reporting(constant_4_W_while_busy_0-100%)" "$out"
contains "util: A's moving power reading is shown" "A $A n=4 busy_avg=73 busy_max=97 busy_ge50_samples=3 power_avg_w=314 power_max_w=385" "$out"
# a card busy all the time with a steady reading is not called broken (the canned A above: 300 W in all four samples)
contains "util: steady power on a steadily busy card is kept" "power_avg_w=300 power_max_w=300" "$(util_summary "$d" t1)"

# ---- the full-size gate and the legs line read the afr_fullsize process (2026-11-23, kit 2616904: they took the worst process of
# smoke_afr_big_owner, afr_gpuload p50 8192 / p99 10842 us, and the legs line mixed processes). Real logs, trimmed:
# wdb/tests/tools/fixtures/kit_twocard_2616904 (README.txt there).
(
  . "$root/scripts/kit_afr_steps.sh"
  { for f in afr_stats_line afr_max afr_fact_max fullsize_handover_text; do fn "$f"; done; } > "$tmp/fn_fs.sh"
  # shellcheck disable=SC1091
  . "$tmp/fn_fs.sh"
  rundir=$root/tests/tools/fixtures/kit_twocard_2616904/stage3-tester-pc-20261122-201138
  bo=$rundir/smoke-afr-big-owner
  check "scenario map: one log per scenario in start order, the parent left out" \
    "afr_fullsize layer-wdb_smoke-28479.log afr_gpuload layer-wdb_smoke-28832.log afr_gamelike layer-wdb_smoke-28959.log" \
    "$(kit_scen_logs "$bo" | while read -r a b; do printf '%s %s ' "$a" "$(basename "$b")"; done | sed 's/ $//')"
  check "scenario map: afr_fullsize's log" "$bo/layer-wdb_smoke-28479.log" "$(kit_scen_log "$bo" afr_fullsize)"
  t=$(fullsize_handover_text afr-big-owner)
  contains "full-size text: afr_fullsize's own p50 / p99" "afr_fullsize (wdb_smoke-28479): p50=870 us p99=870 us;" "$t"
  contains "full-size text: the others under their names" "not judged (B renders its own frame first): afr_gpuload p50=8192 p99=10842, afr_gamelike p50=829 p99=829 us;" "$t"
  l=$(kit_premortem_lines "" $(kit_logs "$bo"))
  contains "legs: afr_fullsize's own line (TWO_CARD_DAY row 11)" "handover legs avg us (afr_fullsize): total=752 queued=5 b_render=164 b_copyout=545 after_b=35 copyin=611 xfer=1193 (handover_split=60 handover_ts=60)" "$l"
  contains "legs: afr_gpuload's line is its own" "handover legs avg us (afr_gpuload): total=5042 queued=2450 b_render=2027 " "$l"
  case $l in *"worst process)"*) echo "FAIL legs: a line still mixes processes"; exit 1 ;; *) echo "ok   legs: no line mixes processes" ;; esac
  # a log of a process that cannot be matched (one scenario more than logs): no names, the worst process said as such
  d=$tmp/fs-unmatched; mkdir -p "$d/smoke-afr-big-owner"; cp "$bo"/layer-*.log "$d/smoke-afr-big-owner/"
  { cat "$bo/stdout.txt"; echo "SMOKE scenario=afr_extra result=pass reason=- dur_ms=1 val_errors=0"; } > "$d/smoke-afr-big-owner/stdout.txt"
  rundir=$d
  contains "full-size text: not identified is said" "afr_fullsize process not identified" "$(fullsize_handover_text afr-big-owner)"
  contains "legs: unmatched processes are named by their log" "handover legs avg us (process wdb_smoke-28832)" "$(kit_premortem_lines "" $(kit_logs "$d/smoke-afr-big-owner"))"
  exit "$fail"
) || fail=1

# ---- the kernel gate's source (2026-11-23: dmesg not permitted, "amdgpu lines: 0" meant unreadable; the journal was the evidence) -------
kd2=$tmp/ksrc; mkdir -p "$kd2/kernel"
printf '%s\n' "[auto] dmesg: not permitted (dmesg_restrict and no passwordless sudo), whole boot buffer; amdgpu lines: unreadable; pcie/iommu lines: unreadable; from journalctl -k instead (session window): amdgpu lines: 0; pcie/iommu lines: 0" \
  "[auto] journal: readable" "[auto] journalctl -k since Sun Nov 22 20:11:38 MST 2026: 1 lines" > "$kd2/kernel/README.txt"
check "kernel source: dmesg not permitted, journal readable" "journalctl -k (dmesg not permitted)" "$(kernel_sources "$kd2")"
printf '%s\n' "[auto] dmesg: not permitted (dmesg_restrict and no passwordless sudo), whole boot buffer; amdgpu lines: unreadable; pcie/iommu lines: unreadable" \
  "[auto] journal: UNREADABLE (no kernel line of this boot visible to x; add the user to systemd-journal or adm)" "[auto] journalctl -k since @1: 1 lines" > "$kd2/kernel/README.txt"
check "kernel source: neither readable" "none" "$(kernel_sources "$kd2")"
printf '%s\n' "[auto] dmesg: sudo -n, session window from x; amdgpu lines: 3; pcie/iommu lines: 0" "[auto] journal: readable" "[auto] journalctl -k since @1: 9 lines" > "$kd2/kernel/README.txt"
check "kernel source: both" "dmesg + journalctl -k" "$(kernel_sources "$kd2")"
printf '%s\n' "[auto] dmesg: unprivileged, whole boot buffer; amdgpu lines: 0; pcie/iommu lines: 0" "[auto] journalctl: not available" > "$kd2/kernel/README.txt"
check "kernel source: dmesg only" "dmesg" "$(kernel_sources "$kd2")"

{ echo "1,B,$B,2.5,8,suspended,D3hot"; echo "2,B,$B,2.5,8,suspended,D3hot"; echo "3,B,$B,32.0,8,active,D0"; } > "$tmp/links-pm.csv"
check "link_dist: a runtime-suspended B is counted" "speeds 32GT/s=33% 2.5GT/s=67% median=2.5 n=3 suspended=2" "$(link_dist "$tmp/links-pm.csv" B)"
check "util: facts recorded for A" "n=4 busy_avg=100 busy_max=100 busy_ge50_samples=4 power_avg_w=300 power_max_w=300 vram_max_mib=2048 sclk_max_mhz=2900 temp_max_c=70" "$(getfact util_t1_A)"

# ---- the slot link is the port above the card's switch, not the endpoint ------------------------------------------------------
r=$tmp/slotx4
rp=$(node "$r" - 0000:00:01.1 0x1022 0x060400 0x14ab 16.0 4 32.0 8)
up=$(node "$r" "$rp" 0000:01:00.0 0x1002 0x060400 0x1478 16.0 4 32.0 16)
dn=$(node "$r" "$up" 0000:02:00.0 0x1002 0x060400 0x1479 16.0 16 32.0 16)
gpu "$r" $A $((16 * GIB)) 1 32.0 16 16384 "$dn" > /dev/null
run "$r" pci_chain_scan $A
check "slot: the endpoint reads x16" "32.0 16 32.0 16" "$(run "$r" link_of "$r/bus/pci/devices/$A")"
check "slot: chain_slot is the CPU root port, not the card's switch" 0000:00:01.1 "$chain_slot"
check "slot: its link is x4 at 16 GT/s" "16.0 4 32.0 8" "$(run "$r" link_of "$r/bus/pci/devices/$chain_slot")"
run "$tmp/chipset" pci_chain_scan $B
check "chipset case: the slot is the chipset's downstream port" 0000:05:08.0 "$chain_slot"

# ---- kernel_trouble: boot-time noise is not trouble --------------------------------------------------------------------------
kd=$tmp/kern; mkdir -p "$kd/kernel"
{ echo "pcieport 0000:00:01.1: AER: enabled with IRQ 26"; echo "amdgpu 0000:03:00.0: [drm] *ERROR* ring gfx timeout"; } > "$kd/kernel/dmesg-pci-auto.txt"
check "kernel_trouble: AER enable line ignored, ring timeout caught" 1 "$(kernel_trouble "$kd" | wc -l | tr -d ' ')"
echo "pcieport 0000:00:01.1: AER: Corrected error message received from 0000:03:00.0" > "$kd/kernel/dmesg-pci-auto.txt"
check "kernel_trouble: a corrected AER error is caught" 1 "$(kernel_trouble "$kd" | wc -l | tr -d ' ')"

# ---- judge_topology on two cards: a Vulkan 1.0 app (real vkcube layer lines) and a replay problem ----------------------------------
{ for f in want_topology judge_topology; do fn "$f"; done; echo 'note() { :; }'; } > "$tmp/fn2.sh"
# shellcheck disable=SC1091
. "$tmp/fn2.sh"
fx=$root/tests/tools/fixtures/kit_twocard
rundir=$tmp/jt; mkdir -p "$rundir"; mode=dual; step_name=vkcube_afr; bda_strict=0
out=$(judge_topology "$fx/vkcube-api10-twocard.log"); rc=$?
check "topology: vkcube (API 1.0, replay=skipped) on two cards passes" 0 "$rc"
contains "topology: says replay was not probed" "bda replay not probed" "$out"
bda_strict=1; step_name=vkcheck_mirror
judge_topology "$fx/vkcube-api10-twocard.log" > /dev/null; rc=$?
check "topology: replay=skipped passes even in a bda step (the probe never ran)" 0 "$rc"
sed 's/bda_replay_b=unknown/bda_replay_b=no/; s#replay=skipped/VK_SUCCESS#replay=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS#' "$fx/vkcube-api10-twocard.log" > "$tmp/replay-no.log"
judge_topology "$tmp/replay-no.log" > /dev/null; rc=$?
check "topology: a failed replay probe FAILs a bda step" 1 "$rc"
bda_strict=0; step_name=smoke_afr_owner_b
out=$(judge_topology "$tmp/replay-no.log"); rc=$?
check "topology: a failed replay probe does not FAIL an AFR step" 0 "$rc"
contains "topology: ... but is noted" "NOTE: bda_replay_b=no" "$out"
judge_topology "$fx/vkcube-api10-rehearse.log" > /dev/null; rc=$?
check "topology: SameShared on two cards still FAILs" 1 "$rc"
mode=rehearse
judge_topology "$fx/vkcube-api10-rehearse.log" > /dev/null; rc=$?
check "topology: the real one-card line passes a rehearsal" 0 "$rc"

# ---- decision table: the transfer gate reports the LAYER's route (c), not p2p_bench's best -------------------------------------
{ for f in gate step_status worst died has_two loaded_link afr_fact afr_fact_max afr_sum afr_max afr_stats_line afr_alive_verdict decision_table; do fn "$f"; done; } > "$tmp/fn3.sh"
# shellcheck disable=SC1091
. "$tmp/fn3.sh"
rundir=$tmp/dt; mkdir -p "$rundir/vkcheck-afr"; mode=dual; version=test; summary=$rundir/summary.txt
printf '%-24s %-8s %-5s %-6s %s\n' step status exit secs note probe_p2p ok 0 30 "" > "$summary"
{ echo p2p_verdict=p2p; echo p2p_rgba8_best_path=a; echo p2p_rgba16f_best_path=a; echo p2p_rgba8_fps_ceiling=1640; echo hostshare_gbps=20; } > "$rundir/facts.txt"
printf '%s\n' "rgba8 a vram 24.00 24000 0.61 14745600" "rgba8 c gtt 6.00 6000 2.46 14745600" "rgba16f a vram 24.00 24000 1.23 29491200" "rgba16f c gtt 6.00 6000 4.92 29491200" > "$rundir/p2p-routes.txt"
echo "1 T1/vkcheck INFO AFR_XFER dev=D0 rung=dmabuf basis=dmabuf_selftest cap=auto handle=dma_buf export_mem=cached foreign=1" > "$rundir/vkcheck-afr/layer-vkcheck-1.log"
out=$(decision_table 2>&1 | grep '^transfer route and speed')
contains "transfer gate: names the layer's route c" "LAYER route: c (system-memory bounce; AFR_XFER rung=dmabuf export_mem=cached): rgba8 6000 MB/s, 2.46 ms/frame" "$out"
contains "transfer gate: ceiling from route c, not route a" "fps ceiling from route c rgba8 407" "$out"
contains "transfer gate: best P2P route only as available" "available, NOT used by the layer: best route rgba8=a" "$out"
case $out in *"fps ceiling rgba8 1640"*) echo "FAIL transfer gate: still quotes route a's ceiling"; fail=1 ;; *) echo "ok   transfer gate: route a's ceiling is gone" ;; esac
out=$(decision_table 2>&1 | grep '^AFR alive on two cards')
contains "first-check gate: NOT RUN without its steps" "NOT RUN" "$out"

# ======================================================================================================================================
# --chaos-pair: the rehearsal on a mismatched pair (a discrete card + the integrated GPU). Pure helpers, the judges and the decision table.
# ======================================================================================================================================
{
  for f in chaos_known_degrade chaos_driver_of chaos_pair_driver chaos_degrade_judge chaos_no_replay chaos_choose chaos_ladder_of chaos_ladder_verdict chaos_skip_reason \
    chaos_gate chaos_unavailable decision_table_chaos; do fn "$f"; done
  echo 'chaos_degraded=0 chaos_rows=0 chaos_exercised=0'
  echo 'kit_kstr() { echo -; }; kit_logs() { :; }'
} > "$tmp/fn4.sh"
# shellcheck disable=SC1091
. "$tmp/fn4.sh"

# the known limits of a pair are the ones that make a degrade a WARN
for rsn in chaos_b_budget chaos_linear_layout chaos_memtype_unmapped chaos_reqs_unmapped chaos_queue_unmapped chaos_shared_queue_wait chaos_unsupported_format chaos_b_format; do
  chaos_known_degrade "$rsn"; check "chaos: $rsn is a known limit" 0 "$?"
done
for rsn in chaos_b_error chaos_create chaos_action chaos_app_external chaos_b_lag_timeout b_error device_lost; do
  chaos_known_degrade "$rsn"; check "chaos: $rsn is a layer problem, not a known limit" 1 "$?"
done

# the pair of GPUs: the owner's (RTX 5080 + iGPU, two drivers) and the tester's (RX 9070 XT + iGPU, one driver)
NVA=0000:01:00.0
drv() { mkdir -p "$1/drivers/$3"; ln -sfn "$1/drivers/$3" "$1/bus/pci/devices/$2/driver"; }   # drv <root> <bdf> <driver>
r=$tmp/chaos-owner
nvgpu "$r" $NVA 0 "$(node "$r" - 0000:00:01.1 0x1022 0x060400 0x14ab 32.0 16 32.0 16)"
igpu "$r" $((2 * GIB)) 1
drv "$r" $NVA nvidia; drv "$r" 0000:0e:00.0 amdgpu
connector "$r" card1 $NVA DP-1 connected
check "chaos: pair driver of the owner's pair is cross" cross "$(run "$r" chaos_pair_driver $NVA 0000:0e:00.0)"
check "chaos: the driver of A is read from sysfs" nvidia "$(run "$r" chaos_driver_of $NVA)"
check "chaos: an unreadable driver is -" - "$(run "$r" chaos_driver_of 0000:99:00.0)"
run "$r" chaos_choose
check "chaos: A is the discrete card that drives the display" $NVA "$sel_a"
check "chaos: B is the integrated GPU" 0000:0e:00.0 "$sel_b"
contains "chaos: why B" "the integrated GPU" "$sel_why_b"
export WDB_GPU_A=01:00.0 WDB_GPU_B=0e:00.0; run "$r" chaos_choose; unset WDB_GPU_A WDB_GPU_B
check "chaos: WDB_GPU_A names A (short form, normalised)" $NVA "$sel_a"
check "chaos: WDB_GPU_B names B" 0000:0e:00.0 "$sel_b"
contains "chaos: B named by the user" "WDB_GPU_B" "$sel_why_b"
case $sel_warn in *"not a discrete GPU"*) echo "FAIL chaos: an iGPU named as B must not warn about discreteness: $sel_warn"; fail=1 ;; *) echo "ok   chaos: an iGPU named as B is not warned about" ;; esac
r=$tmp/chaos-tester
gpu "$r" $A $((16 * GIB)) 0 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
igpu "$r" $((2 * GIB)) 1
connector "$r" card1 $A DP-1 connected
drv "$r" $A amdgpu; drv "$r" 0000:0e:00.0 amdgpu
check "chaos: pair driver of the tester's pair is same" same "$(run "$r" chaos_pair_driver $A 0000:0e:00.0)"
run "$r" chaos_choose
check "chaos: tester's pair: A" $A "$sel_a"
check "chaos: tester's pair: B is the iGPU" 0000:0e:00.0 "$sel_b"
rm -f "$r/bus/pci/devices/$A/driver" "$r/bus/pci/devices/0000:0e:00.0/driver"
check "chaos: no driver links: the same vendor is the same driver" same "$(run "$r" chaos_pair_driver $A 0000:0e:00.0)"
r=$tmp/chaos-nov; nvgpu "$r" $NVA 0 "$(node "$r" - 0000:00:01.1 0x1022 0x060400 0x14ab 32.0 16 32.0 16)"; igpu "$r" $((2 * GIB)) 1
check "chaos: no driver links, two vendors: cross" cross "$(run "$r" chaos_pair_driver $NVA 0000:0e:00.0)"
r=$tmp/chaos-noig; gpu "$r" $A $((16 * GIB)) 1 32.0 8 16384 "$(cpu_path "$r" 1 01 02)" > /dev/null
run "$r" chaos_choose
check "chaos: no iGPU: no B" "" "$sel_b"
contains "chaos: no iGPU: said once" "no integrated GPU found" "$sel_warn"

# the mode is never automatic: only the flag sets it
check "chaos: mode=chaos is assigned in one place (the --chaos-pair branch)" 1 "$(grep -c '^    mode=chaos ;;' "$kit")"
check "chaos: --chaos-pair is the only way in" 1 "$(grep -c -- '--chaos-pair) gpu_mode_flag=chaos' "$kit")"

# degrade judge: a known limit of the pair is a WARN in the chaos mode, anything else, and any degrade outside it, a FAIL
note() { echo "$*" >> "$tmp/notes.txt"; }
rundir=$tmp/dj; mkdir -p "$rundir"; step_name=smoke_afr_both
printf '1 T1/x ERROR MIRROR_B_DEGRADED reason=chaos_b_budget what=vkAllocateMemory object=0x1 vk=-2 b_lag_ms=0\n' > "$tmp/deg-budget.log"
printf '1 T1/x ERROR MIRROR_B_DEGRADED reason=chaos_b_error what=vkQueueSubmit object=0x1 vk=-4 b_lag_ms=0\n' > "$tmp/deg-error.log"
printf '1 T1/x ERROR MIRROR_B_LOST reason=chaos_b_budget what=x\n' > "$tmp/lost.log"
: > "$tmp/clean.log"
mode=chaos; chaos_degraded=0; : > "$tmp/notes.txt"
out=$(chaos_degrade_judge "$tmp/deg-budget.log"); rc=$?
check "chaos degrade: chaos_b_budget is not a failure" 0 "$rc"
contains "chaos degrade: it is a WARN with the reason" "WARN: B degraded, a known limit of this pair: MIRROR_B_DEGRADED reason=chaos_b_budget" "$out"
chaos_degrade_judge "$tmp/deg-budget.log" > /dev/null; check "chaos degrade: flag set (in this shell)" 1 "$chaos_degraded"
check "chaos degrade: recorded as a fact with its reason" "chaos_degrade_smoke_afr_both=chaos_b_budget" "$(grep chaos_degrade_ "$rundir/facts.txt" | head -1)"
chaos_degrade_judge "$tmp/deg-error.log" > /dev/null; check "chaos degrade: chaos_b_error is a FAIL" 1 "$?"
chaos_degrade_judge "$tmp/lost.log" > /dev/null; check "chaos degrade: MIRROR_B_LOST is a FAIL whatever the reason" 1 "$?"
chaos_degrade_judge "$tmp/clean.log" > /dev/null; check "chaos degrade: no line, no failure" 0 "$?"
mode=dual
chaos_degrade_judge "$tmp/deg-budget.log" > /dev/null; check "chaos degrade: outside the chaos mode the same line is a FAIL" 1 "$?"
rm -f "$rundir/facts.txt"

# judge_topology on a chaos pair
{ for f in want_topology judge_topology; do fn "$f"; done; } > "$tmp/fn5.sh"
# shellcheck disable=SC1091
. "$tmp/fn5.sh"
topo_line() { echo "1 T1/x INFO MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=$1 vm_isolated=yes replay=$2 app_bda=1 b_exec=$3 b_exec_forced=auto host_rung=hostptr hetero=$4 pair_driver=cross b_icd=other ${5:-}"; }
mode=chaos; bda_strict=1; step_name=vkcheck_mirror
topo_line unknown no full 1 > "$tmp/t-ok.log"
judge_topology "$tmp/t-ok.log" > /dev/null; check "chaos topology: TwoCard hetero=1 b_exec=full passes (bda_replay_b is not judged)" 0 "$?"
topo_line unknown no record_only 1 "b_exec_reason=chaos_bda_unreplayed" > "$tmp/t-rec.log"
out=$(judge_topology "$tmp/t-rec.log"); rc=$?
check "chaos topology: record_only for chaos_bda_unreplayed is accepted" 0 "$rc"
contains "chaos topology: ... and says rung 7 is unavailable on this pair" "rung 7 unavailable on this pair" "$out"
topo_line unknown no record_only 1 "b_exec_reason=b_error" > "$tmp/t-bad.log"
judge_topology "$tmp/t-bad.log" > /dev/null; check "chaos topology: any other record_only is a FAIL" 1 "$?"
topo_line unknown no full 0 > "$tmp/t-nohet.log"
out=$(judge_topology "$tmp/t-nohet.log"); rc=$?
check "chaos topology: hetero=0 is a FAIL (the layer did not run chaos exec)" 1 "$rc"
contains "chaos topology: ... with the reason" "did not treat this pair as a chaos pair" "$out"
mode=dual
topo_line yes ok full 0 > "$tmp/t-dual.log"
judge_topology "$tmp/t-dual.log" > /dev/null; check "chaos topology: a dual (identical cards) run still does not need hetero" 0 "$?"

# skip reasons: what only makes sense on identical cards is skipped with a reason, what the pair can do is not
for st in probe_p2p probe_bda shadow smoke_afr_big_both smoke_afr_deferred_d2 smoke_afr_xfer smoke_afr_pq_own probe_hostshare smoke_afr_owner_b smoke_afr_owner_a; do
  [ -n "$(chaos_skip_reason $st)" ]; check "chaos: $st is skipped with a reason" 0 "$?"
done
for st in afr_alive vkcheck_afr smoke_afr_tp_dmabuf kernel; do
  check "chaos: $st is not skipped" "" "$(chaos_skip_reason $st)"
done
# the steps run_chaos.sh's ladder owns are skipped by the kit and named after their ladder step
for st in smoke_afr_both:c5_afr_both smoke_afr_both_aaab:c5_afr_both smoke_afr_owner_ab:c6_afr_owner smoke_afr_owner_aaab:c6_afr_owner smoke_afr_big_owner:c6_afr_owner vkcheck_mirror:c1_bringup smoke_mirror:c2_mirror; do
  check "chaos: ${st%%:*} is the ladder's (${st##*:})" "${st##*:}" "$(chaos_ladder_of "${st%%:*}")"
  case $(chaos_skip_reason "${st%%:*}") in "owned by run_chaos.sh (step chaos_ladder: ${st##*:} "*) echo "ok   chaos: ${st%%:*} is skipped as owned by the ladder" ;; *) echo "FAIL chaos: ${st%%:*} skip reason: $(chaos_skip_reason "${st%%:*}")"; fail=1 ;; esac
done

# the decision table of a rehearsal: second column set, exercised count, SKIPPED and UNAVAILABLE rows, WARN for a degrade
{ for f in gate step_status worst died has_two afr_fact afr_fact_max afr_sum afr_max afr_stats_line afr_alive_verdict getfact fact field fv kernel_trouble chaos_ladder_of chaos_ladder_verdict chaos_ladder_gate; do fn "$f"; done; } > "$tmp/fn6.sh"
# shellcheck disable=SC1091
. "$tmp/fn6.sh"
ct() { # ct <cross|same> [degrade]: a chaos run directory with canned rows, logs and facts; the table goes to $tmp/ct.txt
  rundir=$tmp/ct-$1${2:-}; rm -rf "$rundir"; mkdir -p "$rundir/kernel" "$rundir/smoke-afr-both" "$rundir/smoke-afr-alive"
  mode=chaos; version=test; summary=$rundir/summary.txt; gpu_a=$NVA; gpu_b=0000:0e:00.0; chaos_off=""
  {
    printf '%-24s %-8s %-5s %-6s %s\n' step status exit secs note
    for st in vkcheck_afr afr_alive smoke_afr_both smoke_afr_both_aaab smoke_afr_present_both smoke_afr_owner_ab smoke_afr_owner_aaab smoke_afr_present_owner \
      smoke_afr_big_owner vkcheck_mirror smoke_mirror smoke_mirror_win vkcube_mirror vkcube_afr kernel; do printf '%-24s %-8s %-5s %-6s %s\n' $st ok 0 5 ""; done
    printf '%-24s %-8s %-5s %-6s %s\n' smoke_afr_tp_dmabuf SKIPPED 77 3 "the dmabuf rung is unavailable on this pair: the transport ran on another rung"
    printf '%-24s %-8s %-5s %-6s %s\n' smoke_afr_tp_hostptr ok 0 3 ""
    printf '%-24s %-8s %-5s %-6s %s\n' smoke_afr_tp_memcpy ok 0 3 ""
    printf '%-24s %-8s %-5s %-6s %s\n' probe_p2p SKIPPED 77 0 "link-speed and peer-DMA gates for B"
  } > "$summary"
  echo "SKIP: the dmabuf rung is unavailable on this pair: x" > "$rundir/step-smoke_afr_tp_dmabuf.log"
  { echo "chaos_pair_driver=$1"; echo chaos_a_driver=nvidia; echo chaos_b_driver=amdgpu
    # the ladder's verdicts (step chaos_ladder runs run_chaos.sh): rungs 1-7 of the table read them
    for c in c1_bringup c2_mirror c3_memory c4_present c5_afr_both c6_afr_owner; do echo "chaos_ladder_$c=yes"; done
    if [ "$1" = same ]; then echo chaos_ladder_c7_bda=yes; else echo chaos_ladder_c1_no_b=yes; echo chaos_ladder_c7_bda=n/a; fi; } > "$rundir/facts.txt"
  [ -z "${2:-}" ] || echo "chaos_degrade_smoke_afr_both=$2" >> "$rundir/facts.txt"
  echo "1 T1/x INFO AFR_STATS why=destroy frames=120 frames_b=60 handovers=60 handover_fail=0 verify_ok=60 verify_mismatch=0" > "$rundir/smoke-afr-both/layer-1.log"
  echo "1 T1/x INFO AFR_STATS why=destroy frames=300 frames_b=300 handovers=300 handover_fail=0" > "$rundir/smoke-afr-alive/layer-1.log"
  echo "[auto] dmesg: readable" > "$rundir/kernel/README.txt"
  decision_table_chaos > "$tmp/ct.txt" 2>&1
}
ct cross
t=$(cat "$tmp/ct.txt")
contains "chaos table: header with the mode" "mode chaos) ===" "$t"
contains "chaos table: says it is a rehearsal on a mismatched pair" "REHEARSAL ON A MISMATCHED PAIR: A $NVA (nvidia), B 0000:0e:00.0 (amdgpu), pair_driver=cross" "$t"
contains "chaos table: AFR alive is exercised" "r:PASS" "$(grep '^AFR alive on the pair' "$tmp/ct.txt")"
contains "chaos table: address replay on a cross pair is SKIPPED with its reason" "SKIPPED  cross-driver pair" "$(grep '^address replay' "$tmp/ct.txt" | head -1)"
contains "chaos table: the speed gate is SKIPPED" "SKIPPED" "$(grep '^speed-up and handover timing' "$tmp/ct.txt")"
contains "chaos table: the slot link gate is SKIPPED" "SKIPPED" "$(grep "^cards on CPU lanes" "$tmp/ct.txt")"
l=$(grep '^transport, each rung' "$tmp/ct.txt")
contains "chaos table: a rung the pair cannot do is not a FAIL (one rung unavailable, two ok: WARN)" "r:WARN" "$l"
contains "chaos table: the rung says unavailable on this pair" "dmabuf=unavailable on this pair hostptr=ok memcpy=ok" "$l"
contains "chaos table: no degrade -> PASS" "r:PASS" "$(grep '^B degrade recorded' "$tmp/ct.txt")"
contains "chaos table: the second column set is there" "On two identical cards (the second column set" "$t"
contains "chaos table: ... with what identical cards need" "verification is EXACT (tolerance 0)" "$t"
contains "chaos table: exercised count" "chaos gates exercised: 9 of 12" "$t"
check "chaos table: every gate row has the second column set row" "$(grep -c '^[A-Za-z].* r:\|^[A-Za-z].* SKIPPED \|^[A-Za-z].* UNAVAILABLE \|^[A-Za-z].* NOT RUN ' "$tmp/ct.txt" | tr -d ' ')" "$(awk '/^On two identical cards/ {on = 1; next} on && /^gate / {next} on && /^chaos gates/ {exit} on && NF {n++} END {print n + 0}' "$tmp/ct.txt")"
ct same
contains "chaos table: address replay on a same-driver pair is judged (r:PASS)" "r:PASS" "$(grep '^address replay' "$tmp/ct.txt")"
ct cross chaos_b_budget
t=$(cat "$tmp/ct.txt")
contains "chaos table: a known-limit degrade is WARN, with its reason" "r:WARN" "$(grep '^B degrade recorded' "$tmp/ct.txt")"
contains "chaos table: ... reason in the detail" "chaos_degrade_smoke_afr_both=chaos_b_budget" "$t"
# kit-f 2026-11-18: in --chaos-pair smoke_afr_both is skipped (the ladder owns it), so the live rung was always read as "-"; and the
# ladder's one expected degrade (c2, chaos_shared_queue_wait) was reported as "B never degraded".
ct cross
kit_logs() { echo "$1"; }
kit_kstr() { case $2 in */smoke-afr-both) echo - ;; */vkcheck-afr) echo hostptr ;; *) echo - ;; esac; }
echo "chaos_ladder_expected_degrades_c2_mirror=2" >> "$rundir/facts.txt"
decision_table_chaos > "$tmp/ct.txt" 2>&1
l=$(grep '^transport, each rung' "$tmp/ct.txt")
contains "chaos table: the live rung is read from a step that ran (vkcheck-afr), not from the skipped afr-both" "live rung (chosen): hostptr in vkcheck-afr" "$l"
case $l in *"afr-both: -"*) echo "FAIL chaos table: still reads the live rung from afr-both"; fail=1 ;; *) echo "ok   chaos table: no 'afr-both: -'" ;; esac
l=$(grep '^B degrade recorded' "$tmp/ct.txt")
contains "chaos table: the ladder's expected degrade is said" "B degraded 2 time(s) in the ladder's c2_mirror with the one documented reason (chaos_shared_queue_wait" "$l"
contains "chaos table: ... and it stays a PASS" "r:PASS" "$l"
case $l in *"never degraded"*) echo "FAIL chaos table: says 'B never degraded' after the expected degrade"; fail=1 ;; *) echo "ok   chaos table: no 'B never degraded' after the expected degrade" ;; esac
kit_kstr() { echo -; }; kit_logs() { :; }
ct cross
decision_table_chaos > "$tmp/ct.txt" 2>&1
contains "chaos table: no step with the rung: says not read" "live rung (chosen): not read" "$(grep '^transport, each rung' "$tmp/ct.txt")"
mode=chaos; chaos_off="the layer does not know chaos exec"
printf 'chaos_mode: SKIPPED (the layer does not know chaos exec)\n' >> "$summary"
decision_table_chaos > "$tmp/ct.txt" 2>&1
contains "chaos table: a skipped mode says so, with the reason" "CHAOS MODE SKIPPED: the layer does not know chaos exec" "$(cat "$tmp/ct.txt")"
mode=dual

[ "$fail" -eq 0 ] && echo "test-kit-twocard: PASS" || echo "test-kit-twocard: FAIL"
exit "$fail"
