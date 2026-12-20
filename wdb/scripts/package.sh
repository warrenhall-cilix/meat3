#!/usr/bin/env bash
# Build dist/wdb-<version>-x86_64.tar.gz from a built tree.
# Usage: package.sh [build-dir]   (default: build-sniper)
# Env:   WDB_VERSION overrides the version string (default: the short commit hash of the enclosing repository, "-dirty" when
#        files under wdb/ have uncommitted changes; else the date). WDB lives in the wdb/ subdirectory of the meat3 repository,
#        whose release tags are not WDB's, so tags are ignored.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build-sniper}
so=$build/libVkLayer_wdb_afr.so

# Tool binaries: name -> path in the build tree.
tools=(
  "vkcheck:$build/tools/vkcheck/vkcheck"
  "p2p_bench:$build/tools/p2p_bench/p2p_bench"
  "bda_probe:$build/tools/probes/bda_probe/bda_probe"
  "hostshare:$build/tools/probes/hostshare/hostshare"
  "isync_probe:$build/tools/probes/isync_probe/isync_probe"  # ruling 50: does a copy through shared memory wait for the other device
  "present_probe:$build/tools/probes/present_probe/present_probe"
  "uffd_probe:$build/tools/probes/uffd_probe/uffd_probe"
  "xfer_probe:$build/tools/probes/xfer_probe/xfer_probe"
  "xreplay_probe:$build/tools/probes/xreplay_probe/xreplay_probe"  # ruling 42 (docs/CHAOS_EXEC.md 14.2)
  "wdb_smoke:$build/tools/wdb_smoke/wdb_smoke"
  "icd_bringup:$build/icd_bringup"
  "mem_shadow:$build/mem_shadow"
)

# The translate/ tree of the kit (one copy list, also used alone by scripts/test-kit-package.sh through WDB_PACKAGE_TRANSLATE_ONLY).
# d3d11_tri.cpp and d3d12_tri.cpp include ../dxvk_tri/shaders.h: it is packaged at translate/tools/dxvk_tri/.
package_translate() {  # <kit dir>
  local p=$1
  mkdir -p "$p/translate/scripts" "$p/translate/tools/d3d_win" "$p/translate/tools/dxvk_tri" "$p/translate/layer"
  install -m 0755 "$root/scripts/run_translate_hw.sh" "$root/scripts/make-d3d-win.sh" "$p/translate/scripts/"
  install -m 0644 "$root"/tools/d3d_win/* "$p/translate/tools/d3d_win/"
  install -m 0644 "$root/tools/dxvk_tri/shaders.h" "$p/translate/tools/dxvk_tri/shaders.h"
  install -m 0644 "$root/layer/VkLayer_wdb_afr.json.in" "$p/translate/layer/VkLayer_wdb_afr.json.in"
}
# WDB_PACKAGE_TRANSLATE_ONLY=<dir>: assemble only the translate/ tree under <dir> (no build needed) and stop.
if [ -n "${WDB_PACKAGE_TRANSLATE_ONLY:-}" ]; then
  package_translate "$WDB_PACKAGE_TRANSLATE_ONLY"
  exit 0
fi

[ -f "$so" ] || { echo "package: $so not found" >&2; exit 1; }
for t in "${tools[@]}"; do
  [ -f "${t#*:}" ] || { echo "package: ${t#*:} not found" >&2; exit 1; }
done

version=${WDB_VERSION:-}
if [ -z "$version" ]; then
  version=$(git -C "$root" rev-parse --short=7 HEAD 2>/dev/null || true)
  if [ -n "$version" ] && ! git -C "$root" diff-index --quiet HEAD -- . 2>/dev/null; then version=$version-dirty; fi
fi
[ -n "$version" ] || version=$(date -u +%Y%m%d)

# Vulkan-Headers tag from the vendoring table.
vkh=$(sed -n 's/^| Vulkan-Headers | \([^ |]*\) |.*/\1/p' "$root/third_party/VERSIONS.md" | head -1)
[ -n "$vkh" ] || vkh=unknown

name=wdb-$version-x86_64
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
pkg=$stage/$name

mkdir -p "$pkg/lib" "$pkg/bin" "$root/dist"
install -m 0755 "$so" "$pkg/lib/libVkLayer_wdb_afr.so"
install -m 0644 "$root/layer/VkLayer_wdb_afr.json.in" "$pkg/VkLayer_wdb_afr.json.in"
install -m 0755 "$root/scripts/install.sh" "$root/scripts/uninstall.sh" \
  "$root/scripts/run_stage0.sh" "$root/scripts/run_stage1.sh" "$root/scripts/run_stage2.sh" "$root/scripts/collect_recon.sh" "$pkg/"
install -m 0755 "$root/scripts/run_stage3.sh" "$pkg/"
install -m 0755 "$root/scripts/run_chaos.sh" "$pkg/"  # chaos exec: a mismatched pair (docs/CHAOS_EXEC.md 3.12.2)
# sourced by run_stage2.sh and run_stage3.sh (the Stage 2b steps and their summary blocks); run_stage1.sh's --step is called by run_stage2.sh
install -m 0644 "$root/scripts/kit_afr_steps.sh" "$pkg/kit_afr_steps.sh"
# sourced by all four run_stage*.sh (card detection for AMD / NVIDIA / Intel, the driver fact, the NVIDIA kernel-log filter)
install -m 0644 "$root/scripts/kit_gpus.sh" "$pkg/kit_gpus.sh"
install -m 0755 "$root/scripts/gpu_log.sh" "$pkg/bin/gpu_log.sh"
install -m 0644 "$root/scripts/MangoHud-wdb.conf" "$pkg/bin/MangoHud-wdb.conf"
install -m 0755 "$root/tools/log2summary.py" "$pkg/log2summary.py"
install -m 0755 "$root/tools/dep_expect_check.py" "$pkg/dep_expect_check.py"  # run_stage2.sh dep_recon (Stage 2b P5)
# --finish turns the run directory into REPORT.md with this (python 3 standard library only; the tool reads archives, executes nothing)
install -m 0755 "$root/tools/kit_report.py" "$pkg/kit_report.py"
# on-screen smoothness of AFR on a pair (same device, a mismatched pair under chaos exec, or two identical cards): SMOOTH.md
install -m 0755 "$root/scripts/run_smooth_pair.sh" "$pkg/run_smooth_pair.sh"
install -m 0755 "$root/tools/smooth_report.py" "$pkg/smooth_report.py"
# WDB_AFR_TRUE_DONE=1 with WDB_LOG_LEVEL=debug: the per-frame time line of true completions (docs/AFR.md 19.4)
install -m 0755 "$root/tools/td_timeline.py" "$pkg/td_timeline.py"
# WDB_AFR_SCREEN=1 with WDB_LOG_LEVEL=debug: the judder per start-time definition and a per-frame time line (ruling 59, AFR.md 19.5)
install -m 0755 "$root/tools/judder_frames.py" "$pkg/judder_frames.py"
# the tuning harness (two cards at hand: one command, a recommended configuration in TUNE.md); tune_report.py is its reader
install -m 0755 "$root/scripts/run_tune.sh" "$pkg/run_tune.sh"
install -m 0755 "$root/tools/tune_report.py" "$pkg/tune_report.py"
# The Direct3D rows (Wine + DXVK / vkd3d-proton of an installed Proton, rulings 32 / 33, the --leak rows): run_translate_hw.sh
# builds tools/d3d_win's two programs with clang + lld-link (make-d3d-win.sh) and resolves everything from its own tree, so the
# kit carries that tree as translate/: translate/scripts/run_translate_hw.sh --layer lib/libVkLayer_wdb_afr.so --out <dir>
package_translate "$pkg"
for t in "${tools[@]}"; do
  install -m 0755 "${t#*:}" "$pkg/bin/${t%%:*}"
done
install -m 0644 "$root/README.md" "$root/LICENSE" "$root/NOTICE" "$pkg/"
install -m 0644 "$root/docs/RECON_RUNBOOK.md" "$pkg/RECON_RUNBOOK.md"
install -m 0644 "$root/docs/MIRROR_RUNBOOK.md" "$pkg/MIRROR_RUNBOOK.md"
install -m 0644 "$root/docs/AFR_RUNBOOK.md" "$pkg/AFR_RUNBOOK.md"
install -m 0644 "$root/docs/AFR.md" "$pkg/AFR.md"
install -m 0644 "$root/docs/TWOCARD_RUNBOOK.md" "$pkg/TWOCARD_RUNBOOK.md"
install -m 0644 "$root/docs/TWO_CARD_DAY.md" "$pkg/TWO_CARD_DAY.md"
install -m 0644 "$root/docs/NVIDIA_RUNBOOK.md" "$pkg/NVIDIA_RUNBOOK.md"
install -m 0644 "$root/docs/HUD.md" "$pkg/HUD.md"
install -m 0644 "$root/docs/KIT_REPORT.md" "$pkg/KIT_REPORT.md"
{
  echo "wdb $version"
  echo "built $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "vulkan-headers $vkh"
} > "$pkg/VERSION"

# the kit's own sources must not include anything the kit does not ship (the Direct3D programs failed on the tester's machine)
"$root/scripts/check-kit-includes.sh" "$pkg/translate" || { echo "package: the kit's translate/ tree is incomplete" >&2; exit 1; }

tar -C "$stage" --owner=0 --group=0 --numeric-owner -czf "$root/dist/$name.tar.gz" "$name"
echo "package: $root/dist/$name.tar.gz"
tar -tzf "$root/dist/$name.tar.gz"
