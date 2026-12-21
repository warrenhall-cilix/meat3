#!/usr/bin/env bash
# Builds fgbridge and xpass (g++ or clang++, cc, libvulkan, X11). Usage: tools/fgbridge/build.sh [outdir]   Env: CXX, CC, LDFLAGS
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
cxx=${CXX:-$(command -v g++ || command -v clang++)}
mkdir -p "$out"
# shellcheck disable=SC2086   # LDFLAGS is a list
"$cxx" -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$here" -I"$here/../../src" -I"$here/../../third_party/Vulkan-Headers/include" "$here/main.cpp" -o "$out/fgbridge" -lvulkan ${LDFLAGS:-}
"${CC:-cc}" -O2 -D_GNU_SOURCE "$here/xpass.c" -o "$out/xpass" -lX11 -lXext -lXrandr
echo "built $out/fgbridge $out/xpass"
