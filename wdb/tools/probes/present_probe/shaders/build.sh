#!/usr/bin/env bash
# Compile present_probe's shaders to SPIR-V C headers <name>.<stage>.spv.h defining `const uint32_t <name>_<stage>_spv[]`,
# validated with spirv-val. Needs glslangValidator and spirv-val (Debian glslang-tools spirv-tools, Homebrew glslang
# spirv-tools). Usage: build.sh   (writes next to the sources; commit the results)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
command -v glslangValidator >/dev/null 2>&1 || { echo "build.sh: glslangValidator not found" >&2; exit 1; }
command -v spirv-val >/dev/null 2>&1 || { echo "build.sh: spirv-val not found" >&2; exit 1; }
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for src in "$here"/*.vert "$here"/*.frag; do
  file=$(basename "$src")
  stage=${file##*.}
  name=${file%.*}
  glslangValidator -V --target-env vulkan1.2 -S "$stage" --vn "${name}_${stage}_spv" -o "$here/$file.spv.h" "$src"
  glslangValidator -V --target-env vulkan1.2 -S "$stage" -o "$tmp" "$src" >/dev/null
  spirv-val --target-env vulkan1.2 "$tmp"
  echo "built $here/$file.spv.h"
done
