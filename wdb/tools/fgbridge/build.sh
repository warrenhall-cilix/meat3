#!/usr/bin/env bash
# Builds fgbridge on the rig (g++ or clang++, libvulkan). Usage: tools/fgbridge/build.sh [outdir]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
cxx=${CXX:-$(command -v g++ || command -v clang++)}
mkdir -p "$out"
"$cxx" -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$here" -I"$here/../../src" -I"$here/../../third_party/Vulkan-Headers/include" "$here/main.cpp" -o "$out/fgbridge" -lvulkan
echo "built $out/fgbridge"
