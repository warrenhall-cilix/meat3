#!/usr/bin/env bash
# Builds twviewer (g++, glslc, vulkan headers, SDL2). Usage: tools/twviewer/build.sh [outdir]
# Env: CXX, LDFLAGS; TW_SPV_DIR=<dir with the *.inc files> uses shaders compiled elsewhere (packaging/build-fgkit.sh: no glslc in
# the Steam Runtime SDK); TW_SHADERS_ONLY=1 stops after the shaders.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
mkdir -p "$out"
if [[ -n "${TW_SPV_DIR:-}" ]]; then cp "$TW_SPV_DIR"/*.inc "$out/"
else
  glslc -mfmt=c "$here/tw.vert" -o "$out/tw.vert.inc"
  glslc -mfmt=c "$here/tw.frag" -o "$out/tw.frag.inc"
  for s in luma me median warp refine mv; do glslc -mfmt=c "$here/fg_$s.comp" -o "$out/fg_$s.comp.inc"; done
fi
[[ "${TW_SHADERS_ONLY:-0}" != 1 ]] || exit 0
# shellcheck disable=SC2046,SC2086   # flag lists
"${CXX:-g++}" -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$out" -I"$here/../../src" $(pkg-config --cflags sdl2 x11 xext) "$here/main.cpp" -o "$out/twviewer" \
  $(pkg-config --libs sdl2) -lXext -lX11 -lvulkan -pthread ${LDFLAGS:-}
echo "built $out/twviewer"
