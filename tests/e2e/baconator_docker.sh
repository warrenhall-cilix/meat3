#!/usr/bin/env bash
# End-to-end test of meat3's Wendy's Double Baconator side on real Linux (docs/development.md, "End-to-end test on
# Linux"). In the arm64 Debian trixie container of wdb/scripts/test-afr-lavapipe.sh (same image: lavapipe, Xvfb,
# Python 3) it builds the layer and wdb_smoke from this tree, starts the real meat3d as root and real games as
# ordinary users, and checks what meat3-baconator and the daemon's socket report (tests/e2e/baconator_e2e.py).
#   tests/e2e/baconator_docker.sh [--skip-unit] [--rebuild-image]
#
# The container gets two capabilities beyond Docker's default set: CAP_SYS_PTRACE, which root has on a real machine
# and which reading another user's /proc/<pid>/environ, maps and fd needs (without it the scanner sees nothing), and
# CAP_SYS_ADMIN, for the pid-reuse check only (clone3 with set_tid). --init reaps orphans, so a pid is free again
# when the process at it has ended.
# Env: E2E_PLATFORM (linux/arm64), E2E_BUILD (build directory under wdb/, build-e2e), E2E_TIMEOUT (total seconds,
#      2400), E2E_DOCKER_ARGS (extra `docker run` arguments).
# Logs: wdb/<build>/baconator-e2e-logs/ on the host (daemon output, each game's stdout, every status reply, the
# unit-test output).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
platform=${E2E_PLATFORM:-linux/arm64}
build_dir=${E2E_BUILD:-build-e2e}
total_timeout=${E2E_TIMEOUT:-2400}

if [ "${1:-}" = "--inner" ]; then
  shift
  cd /src/wdb
  B=/src/wdb/$build_dir
  # root makes the build and the logs inside the developer's checkout: on the way out, whatever happened, give them
  # to the checkout's owner, or on a Linux host they could not be removed or rebuilt without sudo
  trap 'chown -R "$(stat -c %u:%g /src)" "$B" 2>/dev/null || true' EXIT
  echo "== build the layer and wdb_smoke ($build_dir)"
  timeout 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; exit 1; }
  timeout 3000 cmake --build "$B" --target layer wdb_smoke >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -A6 /tmp/build.log | head -60; exit 1; }
  logs=$B/baconator-e2e-logs
  rm -rf "$logs"
  mkdir -p "$logs"
  cd /
  rc=0
  python3 -B /src/tests/e2e/baconator_e2e.py --src /src --build "$B" --out "$logs" "$@" || rc=$?
  exit "$rc"
fi

# Host side. The image is the one wdb/scripts/test-afr-lavapipe.sh builds: keep this text identical to its
# dockerfile so both share the cached image.
command -v docker >/dev/null 2>&1 || { echo "baconator_docker: docker not found" >&2; exit 2; }
base=debian:trixie
dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-mirror-lavapipe:$sum

host_timeout() {   # macOS has no timeout(1)
  local secs=$1; shift
  if command -v timeout >/dev/null 2>&1; then timeout "$secs" "$@"; return; fi
  if command -v gtimeout >/dev/null 2>&1; then gtimeout "$secs" "$@"; return; fi
  "$@" & local pid=$!
  ( sleep "$secs"; kill -TERM "$pid" 2>/dev/null ) & local w=$!
  local rc=0; wait "$pid" || rc=$?
  kill "$w" 2>/dev/null || true; wait "$w" 2>/dev/null || true
  return "$rc"
}

rebuild=0
pass=()
for a in "$@"; do
  case $a in
    --rebuild-image) rebuild=1 ;;
    -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "baconator_docker: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/wdb/scripts" >/dev/null \
    || { echo "baconator_docker: image build failed" >&2; exit 1; }
fi

cname=meat3-baconator-e2e-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && { pkill -P "$watcher" 2>/dev/null; kill "$watcher" 2>/dev/null; } || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "baconator_docker: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "baconator_docker: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${E2E_DOCKER_ARGS:-}"
rc=0
docker run --rm --init --name "$cname" --platform "$platform" --cap-add SYS_PTRACE --cap-add SYS_ADMIN \
  -v "$root:/src" -w /src -e "E2E_BUILD=$build_dir" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash /src/tests/e2e/baconator_docker.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
