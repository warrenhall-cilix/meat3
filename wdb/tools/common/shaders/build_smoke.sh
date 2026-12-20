#!/usr/bin/env bash
# Compile tools/common/shaders/smoke_*.{comp,vert,frag} (the wdb_smoke shaders) to SPIR-V as C headers
# <name>.<stage>.spv.h (stages comp, vert, frag, and since pair mode stage 0 rgen, rmiss, rchit) defining `const uint32_t <name>_<stage>_spv[]`, and validate them with spirv-val.
# build.sh handles only *.comp; this one adds the graphics stages. When glslangValidator or spirv-val is not on
# PATH it re-runs itself in a Debian container (docker, apt install glslang-tools spirv-tools).
# Usage: build_smoke.sh [output-dir]   (default: this directory; commit the results)
# Env:   WDB_SHADER_IMAGE (default debian:trixie), WDB_SHADER_TIMEOUT seconds (default 300)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)

if [ "${1:-}" = "--inner" ]; then
  # Inside the container: $2 = output dir (under /shaders), $3 = host uid:gid to chown the results to.
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends glslang-tools spirv-tools >/dev/null
  rc=0
  /shaders/build_smoke.sh "$2" || rc=$?
  chown -R "$3" /shaders || true
  exit "$rc"
fi

out=${1:-$here}
if ! command -v glslangValidator >/dev/null 2>&1 || ! command -v spirv-val >/dev/null 2>&1; then
  command -v docker >/dev/null 2>&1 || { echo "build_smoke.sh: need glslangValidator+spirv-val, or docker" >&2; exit 1; }
  case $out in "$here"|"$here"/*) ;; *) echo "build_smoke.sh: with docker the output dir must be under $here" >&2; exit 1;; esac
  rel=/shaders${out#"$here"}
  docker run --rm -v "$here:/shaders" "${WDB_SHADER_IMAGE:-debian:trixie}" \
    timeout "${WDB_SHADER_TIMEOUT:-300}" bash /shaders/build_smoke.sh --inner "$rel" "$(id -u):$(id -g)"
  exit 0
fi

mkdir -p "$out"
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for src in "$here"/smoke_*.comp "$here"/smoke_*.vert "$here"/smoke_*.frag "$here"/smoke_*.rgen "$here"/smoke_*.rmiss "$here"/smoke_*.rchit; do
  [ -f "$src" ] || continue
  file=$(basename "$src")           # smoke_rect.vert
  stage=${file##*.}                 # vert
  name=${file%.*}                   # smoke_rect
  glslangValidator -V --target-env vulkan1.2 -S "$stage" --vn "${name}_${stage}_spv" -o "$out/$file.spv.h" "$src"
  glslangValidator -V --target-env vulkan1.2 -S "$stage" -o "$tmp" "$src" >/dev/null
  spirv-val --target-env vulkan1.2 "$tmp"
  echo "built $out/$file.spv.h"
done
