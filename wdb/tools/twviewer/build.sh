#!/usr/bin/env bash
# Builds twviewer on the rig (Arch-like: g++, glslc, vulkan headers, SDL2). Usage: tools/twviewer/build.sh [outdir]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
mkdir -p "$out"
glslc -mfmt=c "$here/tw.vert" -o "$out/tw.vert.inc"
glslc -mfmt=c "$here/tw.frag" -o "$out/tw.frag.inc"
for s in luma me median warp refine mv; do glslc -mfmt=c "$here/fg_$s.comp" -o "$out/fg_$s.comp.inc"; done
g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$out" -I"$here/../../src" $(pkg-config --cflags sdl2 x11 xext) "$here/main.cpp" -o "$out/twviewer" \
  $(pkg-config --libs sdl2) -lXext -lX11 -lvulkan -pthread
echo "built $out/twviewer"
