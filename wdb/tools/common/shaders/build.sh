#!/usr/bin/env bash
# Compile tools/common/shaders/*.comp to SPIR-V as C headers (<name>.spv.h defining `const uint32_t
# <name>_spv[]`). Needs glslangValidator (present in the sniper SDK / Debian glslang-tools).
# Usage: build.sh [output-dir]   (default: this directory; commit the results)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here}
mkdir -p "$out"
command -v glslangValidator >/dev/null 2>&1 || { echo "build.sh: glslangValidator not found" >&2; exit 1; }
for src in "$here"/*.comp; do
  name=$(basename "$src" .comp)
  glslangValidator -V --target-env vulkan1.2 -S comp --vn "${name}_spv" -o "$out/$name.spv.h" "$src"
  if command -v spirv-val >/dev/null 2>&1; then
    tmp=$(mktemp)
    glslangValidator -V --target-env vulkan1.2 -S comp -o "$tmp" "$src" >/dev/null
    spirv-val --target-env vulkan1.2 "$tmp"
    rm -f "$tmp"
  fi
  echo "built $out/$name.spv.h"
done
