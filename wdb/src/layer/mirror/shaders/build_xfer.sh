#!/usr/bin/env bash
# Compile the packed transfer's compute shaders (ruling 58: xfer_pack.comp, xfer_unpack.comp) to SPIR-V as C headers
# <name>.comp.spv.h defining `const uint32_t <name>_comp_spv[]`, and validate them with spirv-val (--target-env vulkan1.0).
# Modelled on src/layer/hud/shaders/build_hud.sh: when glslangValidator or spirv-val is not on PATH it re-runs itself in a
# Debian container (docker, apt install glslang-tools spirv-tools). Commit the headers.
# Usage: build_xfer.sh
# Env:   WDB_SHADER_IMAGE (default debian:trixie), WDB_SHADER_TIMEOUT seconds (default 300)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)

if [ "${1:-}" = "--inner" ]; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends glslang-tools spirv-tools >/dev/null
  rc=0
  /shaders/build_xfer.sh || rc=$?
  chown -R "$2" /shaders || true
  exit "$rc"
fi

if ! command -v glslangValidator >/dev/null 2>&1 || ! command -v spirv-val >/dev/null 2>&1; then
  command -v docker >/dev/null 2>&1 || { echo "build_xfer.sh: need glslangValidator+spirv-val, or docker" >&2; exit 1; }
  docker run --rm -v "$here:/shaders" "${WDB_SHADER_IMAGE:-debian:trixie}" \
    timeout "${WDB_SHADER_TIMEOUT:-300}" bash /shaders/build_xfer.sh --inner "$(id -u):$(id -g)"
  exit 0
fi

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for name in xfer_pack xfer_unpack; do
  src=$here/$name.comp
  glslangValidator -V --target-env vulkan1.0 -S comp --vn "${name}_comp_spv" -o "$here/$name.comp.spv.h" "$src"
  glslangValidator -V --target-env vulkan1.0 -S comp -o "$tmp" "$src" >/dev/null
  spirv-val --target-env vulkan1.0 "$tmp"
  echo "built $here/$name.comp.spv.h"
done
