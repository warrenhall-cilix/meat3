#!/usr/bin/env bash
# WDB hardware/software inventory for Stage 0. Never needs root (sudo -n is used opportunistically).
# Usage: collect_recon.sh [OUTDIR]     writes OUTDIR/recon.txt and OUTDIR/lspci-vvv.txt (default $PWD)
#        collect_recon.sh --steam-common-dirs   prints every steamapps/common directory found, one per line
# Every command has a timeout and its failure never stops the collection.
set -u

# ---- Steam library discovery ------------------------------------------------------------------
steam_common_dirs() {
  local seen="" d vdf p
  local -a roots=("$HOME/.steam/steam" "$HOME/.steam/root" "$HOME/.local/share/Steam"
                  "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam")
  local -a libs=()
  for d in "${roots[@]}"; do
    [ -d "$d/steamapps" ] && libs+=("$d")
    vdf=$d/steamapps/libraryfolders.vdf
    if [ -f "$vdf" ]; then
      while IFS= read -r p; do
        [ -n "$p" ] && libs+=("$p")
      done < <(sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$vdf")
    fi
  done
  for d in "${libs[@]}"; do
    d=$(cd "$d/steamapps/common" 2>/dev/null && pwd -P) || continue
    case ":$seen:" in *":$d:"*) continue ;; esac
    seen=$seen:$d
    printf '%s\n' "$d"
  done
}

if [ "${1:-}" = "--steam-common-dirs" ]; then
  steam_common_dirs
  exit 0
fi

out=${1:-$PWD}
mkdir -p "$out" 2>/dev/null || { echo "collect_recon: cannot create $out" >&2; exit 1; }
rec=$out/recon.txt
: > "$rec"

emit() { printf '%s\n' "$*" >> "$rec"; }
section() { emit ""; emit "===== $* ====="; }

# run <timeout-seconds> <cmd...>: logs the command line, its output and exit status.
run() {
  local t=$1
  shift
  emit "\$ $*"
  if ! command -v "$1" >/dev/null 2>&1; then
    emit "[not available: $1]"
    return 0
  fi
  timeout "$t" "$@" >> "$rec" 2>&1
  local rc=$?
  [ "$rc" -eq 0 ] || emit "[exit status $rc]"
  return 0
}

catf() {  # catf <file>: print a file if readable
  if [ -r "$1" ]; then
    emit "--- $1"
    timeout 10 cat "$1" >> "$rec" 2>&1
  else
    emit "--- $1 [not readable or absent]"
  fi
}

can_sudo=no
if command -v sudo >/dev/null 2>&1 && timeout 5 sudo -n true >/dev/null 2>&1; then can_sudo=yes; fi

section "collect_recon"
emit "date_utc: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
emit "user: $(id -un) uid=$(id -u) groups: $(id -Gn)"
emit "passwordless_sudo: $can_sudo"

section "system"
run 10 uname -a
catf /etc/os-release
catf /proc/cmdline
emit "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-} XDG_CURRENT_DESKTOP=${XDG_CURRENT_DESKTOP:-} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-} DISPLAY=${DISPLAY:-}"

section "board"
for f in board_vendor board_name board_version bios_vendor bios_version bios_date sys_vendor product_name; do
  if [ -r "/sys/class/dmi/id/$f" ]; then emit "$f: $(cat "/sys/class/dmi/id/$f" 2>/dev/null)"; else emit "$f: [unreadable]"; fi
done

section "cpu"
run 10 lscpu

section "memory"
run 10 free -h
emit "--- /proc/meminfo (head)"
head -3 /proc/meminfo >> "$rec" 2>&1

section "gpus (lspci -nnk)"
run 20 lspci -nn
emit "--- display controllers with drivers"
if command -v lspci >/dev/null 2>&1; then
  timeout 20 lspci -nnk 2>&1 | awk 'BEGIN{RS="";ORS="\n\n"} /VGA|Display|3D controller/' >> "$rec"
fi
run 20 lspci -tv

section "lspci -vvv (full dump in lspci-vvv.txt)"
# Link capability/status and the Resizable BAR capability may be hidden without root.
if [ "$can_sudo" = yes ] && command -v lspci >/dev/null 2>&1; then
  timeout 30 sudo -n lspci -vvv > "$out/lspci-vvv.txt" 2>&1
  emit "lspci_vvv_privileged: yes (sudo -n)"
else
  timeout 30 lspci -vvv > "$out/lspci-vvv.txt" 2>&1
  emit "lspci_vvv_privileged: no (unprivileged: LnkCap/LnkSta, ACS and Resizable BAR sections may be missing)"
fi
emit "lspci-vvv.txt lines: $(wc -l < "$out/lspci-vvv.txt" 2>/dev/null)"
emit "--- GPU link and Resizable BAR lines"
awk 'BEGIN{RS="";ORS="\n\n"} /VGA|Display|3D controller/' "$out/lspci-vvv.txt" 2>/dev/null |
  grep -E '^[0-9a-f]+:|LnkCap:|LnkSta:|Resizable BAR|BAR [0-9]+:|Region [0-9]+|Capabilities: \[[0-9a-f]+\] Physical Resizable' >> "$rec" 2>&1
emit "--- ACS (ACSCap/ACSCtl) lines in the whole dump"
grep -E '^[0-9a-f]+:[0-9a-f.:]+ |ACSCap|ACSCtl' "$out/lspci-vvv.txt" 2>/dev/null | grep -B1 -E 'ACSCap|ACSCtl' >> "$rec" 2>&1

section "sysfs PCI display devices and their upstream bridges"
for dev in /sys/bus/pci/devices/*; do
  [ -r "$dev/class" ] || continue
  case "$(cat "$dev/class")" in 0x03*) ;; *) continue ;; esac
  bdf=${dev##*/}
  emit "--- $bdf  vendor=$(cat "$dev/vendor" 2>/dev/null) device=$(cat "$dev/device" 2>/dev/null) class=$(cat "$dev/class" 2>/dev/null)"
  for f in boot_vga current_link_speed max_link_speed current_link_width max_link_width numa_node iommu_group/type d3cold_allowed; do
    [ -r "$dev/$f" ] && emit "  $f: $(cat "$dev/$f" 2>/dev/null)"
  done
  emit "  driver: $(basename "$(readlink -f "$dev/driver" 2>/dev/null)" 2>/dev/null)"
  emit "  iommu_group: $(basename "$(readlink -f "$dev/iommu_group" 2>/dev/null)" 2>/dev/null)"
  emit "  path: $(readlink -f "$dev")"
  # Resource sizes: start end flags per line; skip empty entries.
  while read -r s e fl; do
    [ "$((s))" -eq 0 ] && [ "$((e))" -eq 0 ] && continue
    emit "  resource: start=$s end=$e size=$(( (e - s + 1) / 1048576 ))MiB flags=$fl"
  done < "$dev/resource" 2>/dev/null
  emit "  upstream chain (bridge: link speed/width current/max):"
  path=$(readlink -f "$dev")
  hops=0
  while [ "$path" != "/sys/devices" ] && [ "$path" != / ] && [ -n "$path" ] && [ "$hops" -lt 32 ]; do
    hops=$((hops + 1))
    path=$(dirname "$path")
    b=${path##*/}
    case "$b" in
      ????:??:??.?)
        emit "    $b  class=$(cat "$path/class" 2>/dev/null) $(cat "$path/current_link_speed" 2>/dev/null) x$(cat "$path/current_link_width" 2>/dev/null) / $(cat "$path/max_link_speed" 2>/dev/null) x$(cat "$path/max_link_width" 2>/dev/null)" ;;
    esac
  done
done

section "IOMMU groups"
if compgen -G '/sys/kernel/iommu_groups/*' >/dev/null; then
  for g in /sys/kernel/iommu_groups/*; do
    emit "group ${g##*/}:"
    for d in "$g"/devices/*; do
      b=${d##*/}
      emit "  $b $(timeout 5 lspci -nns "$b" 2>/dev/null | cut -d' ' -f2-)"
    done
  done
else
  emit "no /sys/kernel/iommu_groups entries (IOMMU disabled or not exposed)"
fi
emit "--- IOMMU kernel messages"
if [ "$can_sudo" = yes ]; then
  timeout 10 sudo -n dmesg 2>/dev/null | grep -iE 'iommu|DMAR|AMD-Vi|ACS' | head -40 >> "$rec"
else
  timeout 10 dmesg 2>/dev/null | grep -iE 'iommu|DMAR|AMD-Vi|ACS' | head -40 >> "$rec" || emit "[dmesg not readable without root]"
fi

section "DRM memory info"
for c in /sys/class/drm/card[0-9]*; do
  [ -d "$c/device" ] || continue
  case "$c" in *-*) continue ;; esac
  emit "--- ${c##*/} ($(basename "$(readlink -f "$c/device")"))"
  for f in mem_info_vram_total mem_info_vram_used mem_info_gtt_total mem_info_gtt_used mem_info_vis_vram_total gpu_busy_percent; do
    [ -r "$c/device/$f" ] && emit "  $f: $(cat "$c/device/$f" 2>/dev/null)"
  done
done
run 5 ls -l /dev/dri
emit "--- amdgpu module parameters (selected)"
for p in ppfeaturemask runpm dc exp_hw_support vm_fragment_size noretry; do
  [ -r "/sys/module/amdgpu/parameters/$p" ] && emit "  $p: $(cat "/sys/module/amdgpu/parameters/$p" 2>/dev/null)"
done

section "display: mode, refresh, VRR"
# Every query is optional (timeout, absence recorded). Under Wayland, xrandr talks to XWayland and its modes/refresh
# can differ from the real output; kscreen-doctor (KDE), wlr-randr (wlroots) or gdctl/gnome-randr (GNOME) are authoritative.
dsum=$out/display-summary.txt
: > "$dsum"
dsay() { printf '%s\n' "$*" >> "$dsum"; }
strip_ansi() { sed 's/\x1b\[[0-9;]*[A-Za-z]//g'; }
# dquery <name> <timeout> <cmd...>: full output into recon.txt, plain output into $dout ("" when absent or failed).
dquery() {
  local name=$1 t=$2
  shift 2
  dout=""
  if ! command -v "$1" >/dev/null 2>&1; then
    emit "\$ $*"
    emit "[not available: $1]"
    dsay "$name: [not available]"
    return 0
  fi
  local rc=0
  dout=$(timeout "$t" "$@" 2>&1) || rc=$?
  dout=$(printf '%s\n' "$dout" | strip_ansi)
  emit "\$ $*"
  emit "$dout"
  [ "$rc" -eq 0 ] || emit "[exit status $rc]"
  if [ "$rc" -ne 0 ]; then dsay "$name: [exit status $rc]"; dout=""; fi
  return 0
}
dsay "session: XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-[unset]} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-[unset]} DISPLAY=${DISPLAY:-[unset]} XDG_CURRENT_DESKTOP=${XDG_CURRENT_DESKTOP:-[unset]}"
emit "session: XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-} DISPLAY=${DISPLAY:-}"

dquery xrandr 10 xrandr --verbose
if [ -n "$dout" ]; then
  # Connected outputs: the mode line marked "*current", then its "v:" line ends in "clock <refresh>Hz".
  printf '%s\n' "$dout" | awk '/ connected/{o=$1; m=""} / disconnected/{o=""} o!="" && /\*current/{m=$1}
    o!="" && m!="" && /^[ \t]+v:/{print "xrandr current: " o " " m " " $NF; m=""}' >> "$dsum"
fi
dquery "xrandr --prop" 10 xrandr --prop
if [ -n "$dout" ]; then
  printf '%s\n' "$dout" | awk '/^[^ \t].* (dis)?connected/{o=$1} tolower($0) ~ /vrr|variable refresh|freesync|adaptive/{gsub(/^[ \t]+/,""); print "xrandr prop: " o " " $0}' >> "$dsum"
fi
dquery kscreen-doctor 10 kscreen-doctor -o
if [ -n "$dout" ]; then
  # One "Output:" block per connector; keep the name, the current mode (marked '*') and the Vrr line.
  printf '%s\n' "$dout" | tr '\n' ' ' | sed 's/Output:/\nOutput:/g' | awk 'NF{
    name=$3; cur="-"; vrr="-"; en="disabled";
    for(i=1;i<=NF;i++){ if($i ~ /\*/) cur=$i; if($i=="Vrr:") vrr=$(i+1); if($i=="enabled") en="enabled" }
    print "kscreen-doctor: " name " " en " current=" cur " vrr=" vrr }' >> "$dsum"
fi
dquery wlr-randr 10 wlr-randr
if [ -n "$dout" ]; then
  printf '%s\n' "$dout" | awk '/^[^ ]/{o=$1} /current/{gsub(/^[ \t]+/,""); print "wlr-randr: " o " " $0} tolower($0) ~ /adaptive sync/{gsub(/^[ \t]+/,""); print "wlr-randr: " o " " $0}' >> "$dsum"
fi
dquery gdctl 10 gdctl show
[ -n "$dout" ] && printf '%s\n' "$dout" | grep -iE 'monitor|current|refresh|vrr|variable' | head -20 | sed 's/^[[:space:]]*/gdctl: /' >> "$dsum"
dquery gnome-randr 10 gnome-randr query
[ -n "$dout" ] && printf '%s\n' "$dout" | grep -E '\*|vrr|VRR' | head -20 | sed 's/^[[:space:]]*/gnome-randr: /' >> "$dsum"

emit "--- DRM connectors (sysfs)"
nconn=0
for c in /sys/class/drm/card*-*; do
  [ -d "$c" ] || continue
  nconn=$((nconn + 1))
  st=$(cat "$c/status" 2>/dev/null || echo '[unreadable]')
  en=$(cat "$c/enabled" 2>/dev/null || echo '[unreadable]')
  modes=$(timeout 5 cat "$c/modes" 2>/dev/null | tr '\n' ' ')
  emit "${c##*/}: status=$st enabled=$en modes=${modes:-[none]}"
  # The first mode listed is the preferred one; sysfs does not expose the refresh rate or VRR state.
  [ "$st" = connected ] && dsay "drm: ${c##*/} status=$st enabled=$en preferred_mode=$(printf '%s' "$modes" | cut -d' ' -f1)"
done
[ "$nconn" -gt 0 ] || { emit "[no /sys/class/drm/card*-* connectors]"; dsay "drm: [no /sys/class/drm/card*-* connectors]"; }
if [ -r /sys/module/amdgpu/parameters/freesync_video ]; then
  fv=$(cat /sys/module/amdgpu/parameters/freesync_video 2>/dev/null)
  emit "amdgpu freesync_video: $fv"
  dsay "amdgpu freesync_video: $fv"
else
  emit "amdgpu freesync_video: [not readable or absent]"
  dsay "amdgpu freesync_video: [not readable or absent]"
fi
emit "--- display summary (also in display-summary.txt)"
cat "$dsum" >> "$rec"

section "packages"
run 15 pacman -Q mesa vulkan-radeon lib32-vulkan-radeon vulkan-icd-loader lib32-vulkan-icd-loader linux-firmware-amdgpu linux-firmware steam mangohud lib32-mangohud amdgpu_top vulkan-tools nvidia-open nvidia-open-dkms nvidia-dkms nvidia-utils lib32-nvidia-utils nvidia-settings
run 5 uname -r
run 15 pacman -Qi mesa vulkan-radeon
# CachyOS names its open modules per kernel (linux-cachyos-nvidia-open): list everything with nvidia in its name or description
run 15 pacman -Qs nvidia

section "Vulkan environment"
emit "$(env | grep -E '^(VK_|AMD_VULKAN|MESA_|RADV_|DRI_|LD_PRELOAD|LD_LIBRARY_PATH|STEAM_|PROTON_)' | sort)"
for d in /usr/share/vulkan/icd.d /usr/share/vulkan/implicit_layer.d /usr/share/vulkan/explicit_layer.d \
         /etc/vulkan/icd.d /etc/vulkan/implicit_layer.d "$HOME/.local/share/vulkan/icd.d" "$HOME/.local/share/vulkan/implicit_layer.d"; do
  if [ -d "$d" ]; then emit "--- $d"; ls -1 "$d" >> "$rec" 2>&1; else emit "--- $d [absent]"; fi
done
section "vulkaninfo --summary (AMD_VULKAN_ICD=RADV)"
if command -v vulkaninfo >/dev/null 2>&1; then
  emit "\$ DISABLE_MANGOHUD=1 AMD_VULKAN_ICD=RADV vulkaninfo --summary"
  DISABLE_MANGOHUD=1 AMD_VULKAN_ICD=RADV timeout 60 vulkaninfo --summary >> "$rec" 2>&1 || emit "[exit status $?]"
else
  emit "[vulkaninfo not installed]"
fi

section "driver and session (vendor-neutral)"
# Vulkan ICD manifests (the loader reads these; the library_path says which driver each one is), implicit layers, session, Steam flavour,
# and the NVIDIA driver's own words when it is loaded.
emit "--- ICD manifests: <file> library_path api_version"
for d in /usr/share/vulkan/icd.d /etc/vulkan/icd.d "$HOME/.local/share/vulkan/icd.d"; do
  [ -d "$d" ] || continue
  for f in "$d"/*.json; do
    [ -f "$f" ] || continue
    emit "$f $(sed -n 's/.*"library_path"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$f" | head -1) $(sed -n 's/.*"api_version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$f" | head -1)"
  done
done
emit "--- implicit layers: <file> name"
for d in /usr/share/vulkan/implicit_layer.d /etc/vulkan/implicit_layer.d "$HOME/.local/share/vulkan/implicit_layer.d"; do
  [ -d "$d" ] || continue
  for f in "$d"/*.json; do
    [ -f "$f" ] || continue
    emit "$f $(grep -o '"name"[[:space:]]*:[[:space:]]*"[^"]*"' "$f" | sed 's/.*:[[:space:]]*//' | tr '\n' ' ')"
  done
done
emit "--- session"
emit "session_type: ${XDG_SESSION_TYPE:-[unset]} desktop: ${XDG_CURRENT_DESKTOP:-[unset]} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-[unset]} DISPLAY=${DISPLAY:-[unset]}"
if command -v pgrep >/dev/null 2>&1; then
  emit "compositor / X server processes: $(pgrep -l -x 'kwin_wayland|kwin_x11|gnome-shell|mutter|sway|Hyprland|labwc|weston|Xorg|Xwayland' 2>/dev/null | tr '\n' ' ')"
else
  emit "compositor: [pgrep not available]"
fi
emit "--- Steam flavour"
if command -v steam >/dev/null 2>&1; then emit "steam on PATH: $(command -v steam)"; else emit "steam on PATH: [not found]"; fi
if command -v pacman >/dev/null 2>&1; then emit "pacman -Q steam: $(pacman -Q steam 2>&1 | head -1)"; fi
if command -v flatpak >/dev/null 2>&1; then emit "flatpak Steam: $(flatpak list --app 2>/dev/null | grep -i 'com.valvesoftware.Steam' | head -1 || true)"; fi
[ -d "$HOME/.var/app/com.valvesoftware.Steam" ] && emit "Flatpak Steam data present: $HOME/.var/app/com.valvesoftware.Steam"
[ -d "$HOME/.local/share/Steam" ] && emit "native Steam data present: $HOME/.local/share/Steam"
emit "--- NVIDIA (when loaded)"
if [ -r /proc/driver/nvidia/version ]; then
  emit "/proc/driver/nvidia/version:"
  head -5 /proc/driver/nvidia/version >> "$rec" 2>&1
  if grep -qi 'Open Kernel Module' /proc/driver/nvidia/version; then emit "open kernel modules: yes"; else emit "open kernel modules: no (or not stated)"; fi
  for m in modeset fbdev; do
    [ -r "/sys/module/nvidia_drm/parameters/$m" ] && emit "nvidia_drm.$m = $(cat "/sys/module/nvidia_drm/parameters/$m" 2>/dev/null)"
  done
  run 20 nvidia-smi --query-gpu=driver_version,name,vbios_version,pcie.link.gen.current,pcie.link.width.current,memory.total --format=csv
  run 20 nvidia-smi -L
else
  emit "[/proc/driver/nvidia/version not readable: no NVIDIA kernel module loaded]"
fi

section "kernel config"
cfg=""
if [ -r /proc/config.gz ]; then cfg=/proc/config.gz
elif [ -r "/boot/config-$(uname -r)" ]; then cfg="/boot/config-$(uname -r)"; fi
if [ -n "$cfg" ]; then
  emit "source: $cfg"
  if [ "$cfg" = /proc/config.gz ]; then reader="zcat"; else reader="cat"; fi
  for k in CONFIG_PCI_P2PDMA CONFIG_HSA_AMD_P2P CONFIG_DMABUF_MOVE_NOTIFY CONFIG_USERFAULTFD CONFIG_MEM_SOFT_DIRTY CONFIG_PTE_MARKER_UFFD_WP CONFIG_HSA_AMD CONFIG_DRM_AMDGPU CONFIG_IOMMU_SUPPORT CONFIG_AMD_IOMMU; do
    line=$(timeout 10 $reader "$cfg" 2>/dev/null | grep -E "^(# )?$k([= ]|$)" | head -1)
    emit "${line:-$k: [absent from config]}"
  done
else
  emit "[no /proc/config.gz and no /boot/config-$(uname -r)]"
fi
emit "--- sysctl vm.unprivileged_userfaultfd"
if [ -r /proc/sys/vm/unprivileged_userfaultfd ]; then emit "vm.unprivileged_userfaultfd = $(cat /proc/sys/vm/unprivileged_userfaultfd)"; else emit "[sysctl absent]"; fi

section "Steam, Proton, runtime"
emit "--- steamapps/common directories"
steam_common_dirs >> "$rec"
while IFS= read -r c; do
  [ -n "$c" ] || continue
  emit "--- in $c"
  if [ -f "$c/SteamLinuxRuntime_sniper/VERSIONS.txt" ]; then
    emit "SteamLinuxRuntime_sniper/VERSIONS.txt:"
    head -20 "$c/SteamLinuxRuntime_sniper/VERSIONS.txt" >> "$rec"
  elif [ -d "$c/SteamLinuxRuntime_sniper" ]; then
    emit "SteamLinuxRuntime_sniper present, no VERSIONS.txt"
  fi
  for p in "$c"/Proton*; do
    [ -d "$p" ] || continue
    emit "${p##*/}: $(cat "$p/version" 2>/dev/null)"
  done
  [ -d "$c/Warhammer 40,000 DARKTIDE" ] && emit "Darktide install: $c/Warhammer 40,000 DARKTIDE"
  compat=$(dirname "$c")/compatdata/1361210
  [ -d "$compat" ] && emit "Darktide compatdata: $compat (version: $(cat "$compat/version" 2>/dev/null))"
done < <(steam_common_dirs)
for ct in "$HOME/.steam/steam/compatibilitytools.d" "$HOME/.local/share/Steam/compatibilitytools.d"; do
  [ -d "$ct" ] && { emit "--- $ct"; ls -1 "$ct" >> "$rec" 2>&1; }
done

section "tools"
for t in mangohud amdgpu_top nvidia-smi vulkaninfo vkcube lspci sudo pacman zcat timeout; do
  emit "$t: $(command -v "$t" 2>/dev/null || echo '[not found]')"
done
run 15 amdgpu_top --version
run 15 mangohud --version

section "done"
emit "collect_recon finished $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "collect_recon: wrote $rec"
exit 0
