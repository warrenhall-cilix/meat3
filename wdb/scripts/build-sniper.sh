#!/usr/bin/env bash
# Build the release layer inside the Steam Linux Runtime sniper SDK (linux/amd64),
# verify its ABI (layer and tools) and package it. Run on the dev host: scripts/build-sniper.sh
# Env: WDB_SNIPER_IMAGE, WDB_GLIBC_CEILING (default 2.31), WDB_VERSION, WDB_BUILD_TIMEOUT (seconds, default 3000).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
image=${WDB_SNIPER_IMAGE:-registry.gitlab.steamos.cloud/steamrt/sniper/sdk}
export WDB_GLIBC_CEILING=${WDB_GLIBC_CEILING:-2.31}

if [ "${1:-}" = "--inner" ]; then
  # Runs inside the container, in /src.
  cd /src
  gen=()
  command -v ninja >/dev/null 2>&1 && gen=(-G Ninja)
  cmake -S . -B build-sniper "${gen[@]}" -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_TESTS=OFF
  cmake --build build-sniper --parallel
  scripts/check-abi.sh build-sniper/libVkLayer_wdb_afr.so \
    build-sniper/tools/vkcheck/vkcheck \
    build-sniper/tools/p2p_bench/p2p_bench \
    build-sniper/tools/probes/bda_probe/bda_probe \
    build-sniper/tools/probes/hostshare/hostshare \
    build-sniper/tools/probes/isync_probe/isync_probe \
    build-sniper/tools/probes/present_probe/present_probe \
    build-sniper/tools/probes/uffd_probe/uffd_probe \
    build-sniper/tools/probes/xfer_probe/xfer_probe \
    build-sniper/tools/probes/xreplay_probe/xreplay_probe \
    build-sniper/tools/wdb_smoke/wdb_smoke \
    build-sniper/icd_bringup \
    build-sniper/mem_shadow
  scripts/package.sh build-sniper   # also runs scripts/check-kit-includes.sh on the kit translate/ tree before the tarball is written
  exit 0
fi

# Version is computed on the host, where git metadata is trustworthy (the container only sees wdb/, not the repository).
# WDB is the wdb/ subdirectory of the meat3 repository: the short commit hash, "-dirty" for uncommitted changes under wdb/;
# the repository's own release tags are not WDB's, so tags are ignored.
if [ -z "${WDB_VERSION:-}" ]; then
  if WDB_VERSION=$(git -C "$root" rev-parse --short=7 HEAD 2>/dev/null); then
    git -C "$root" diff-index --quiet HEAD -- . 2>/dev/null || WDB_VERSION=$WDB_VERSION-dirty
  else
    WDB_VERSION=$(date -u +%Y%m%d)
  fi
fi
version=$WDB_VERSION

# A failed pull (offline) is not fatal when the image is already present.
docker pull --platform linux/amd64 "$image" || echo "build-sniper: docker pull failed; using the local image" >&2
docker run --rm --platform linux/amd64 \
  --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -e WDB_GLIBC_CEILING -e "WDB_VERSION=$version" \
  -v "$root:/src" -w /src \
  "$image" timeout "${WDB_BUILD_TIMEOUT:-3000}" bash scripts/build-sniper.sh --inner
