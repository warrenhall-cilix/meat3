#!/usr/bin/env bash
# WP12 isolation bench on lavapipe. lavapipe is not RADV, so the driver has no amdgpu_device_initialize GOT slot:
# WDB_TEST_ISOLATE=got must fall back cleanly, and nothing else must change. Builds the layer + tools in an arm64 Debian
# trixie container and asserts, with WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_ISOLATE=got:
#   * every wdb_smoke scenario passes (fall-back path is transparent);
#   * the layer logs MIRROR_ISOLATE mode=got result=fallback reason=no_slot;
#   * the final MIRROR_STATS has b_exec=record_only (isolation failed -> record_only, the direct_a rung);
#   * no MIRROR_LEAK; a MIRROR_TOPOLOGY line exists; the unit tests (incl. test_got) pass.
# This does NOT touch scripts/test-mirror-lavapipe.sh. Run on the dev host: scripts/test-isolate-lavapipe.sh [--rebuild-image]
# Env: WDB_ISO_PLATFORM (linux/arm64), WDB_ISO_BASE (debian:trixie), WDB_ISO_BUILD (build-isolate),
#      WDB_ISO_TIMEOUT (total seconds, 2400), WDB_SMOKE_STEP_TIMEOUT (seconds per wdb_smoke run, 900).
# Ruling 62 (2026-11-20): WDB_TEST_ISOLATE=got is never run on a real machine without --with-isolation. The cases of this bench that set
# it run only in a Docker container on lavapipe (a software renderer, no GPU device passed in): there the mode finds no
# amdgpu_device_initialize slot and falls back, or is a no-op on the twin ICD's two devices; no GPU is touched.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_ISO_PLATFORM:-linux/arm64}
base=${WDB_ISO_BASE:-debian:trixie}
build_dir=${WDB_ISO_BUILD:-build-isolate}
total_timeout=${WDB_ISO_TIMEOUT:-2400}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-900}

must_pass="compute render_dynamic render_renderpass timeline binary_chain fences queries descriptors secondary mt_record mt_submit churn hostmem upload_readback"
all_count=16

if [ "${1:-}" = "--inner" ]; then
  cd /src
  B=/src/$build_dir
  logs=$B/isolate-logs
  smoke=$B/tools/wdb_smoke/wdb_smoke
  export HOME=/root
  failed=0
  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1)
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  mkdir -p "$logs"; rm -rf "${logs:?}"/* 2>/dev/null || true

  say "configure + build ($build_dir)"
  to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 \
    || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; exit 1; }
  to 3000 cmake --build "$B" >/tmp/build.log 2>&1 \
    || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; tail -5 /tmp/build.log; bad "build failed"; exit 1; }
  [ -x "$smoke" ] || { bad "$smoke was not built"; exit 1; }

  say "unit tests (incl. test_got)"
  to 600 ctest --test-dir "$B" --output-on-failure || bad "ctest failed"

  # Install the layer manifest for the loader.
  mf=$HOME/.local/share/vulkan/implicit_layer.d
  mkdir -p "$mf"
  sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"

  menv=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_ISOLATE=got WDB_MIRROR_STRICT=1)

  say "wdb_smoke all, WDB_TEST_ISOLATE=got (must fall back to no_slot, scenarios pass)"
  dir=$logs/iso-got; mkdir -p "$dir"
  rc=0
  to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${menv[@]}" "$smoke" --scenario all --out "$dir" --timeout 240 \
    >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
  grep -E '^(SMOKE|FAIL|  mismatch|MIRROR_ISOLATE)' "$dir/stdout.txt" | cut -c1-300 || true
  [ "$rc" -eq 0 ] || bad "wdb_smoke exited $rc"
  grep -E '^SMOKE_RESULT ' "$dir/stdout.txt" | grep -q ' fail=0 ' || bad "$(grep -E '^SMOKE_RESULT ' "$dir/stdout.txt" | tail -1)"
  n=$(grep -cE '^SMOKE scenario=' "$dir/stdout.txt" || true)
  [ "$n" -eq "$all_count" ] || bad "expected $all_count SMOKE lines, found $n"
  for s in $must_pass; do
    grep -qE "^SMOKE scenario=$s result=pass " "$dir/stdout.txt" || bad "scenario '$s' did not pass"
  done

  # The layer logs: the GOT patch must fall back on lavapipe (no amdgpu slot), and B must end up record_only.
  nlog=0
  for f in "$dir"/layer-*.log; do
    [ -f "$f" ] || continue
    nlog=$((nlog + 1))
    grep -q 'MIRROR_TOPOLOGY ' "$f" || bad "${f##*/}: no MIRROR_TOPOLOGY"
    if grep -q 'MIRROR_LEAK ' "$f"; then grep -h 'MIRROR_LEAK ' "$f" | cut -c1-200; bad "${f##*/}: MIRROR_LEAK"; fi
    iso=$(grep -h 'MIRROR_ISOLATE ' "$f" | head -1 || true)
    [ -n "$iso" ] || { bad "${f##*/}: no MIRROR_ISOLATE line"; continue; }
    [ "$(field "$iso" result)" = fallback ] || bad "${f##*/}: MIRROR_ISOLATE result=$(field "$iso" result), expected fallback"
    [ "$(field "$iso" reason)" = no_slot ] || bad "${f##*/}: MIRROR_ISOLATE reason=$(field "$iso" reason), expected no_slot"
    last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
    [ -n "$last" ] || { bad "${f##*/}: no MIRROR_STATS"; continue; }
    [ "$(field "$last" b_exec)" = record_only ] || bad "${f##*/}: final b_exec=$(field "$last" b_exec), expected record_only"
  done
  [ "$nlog" -ge 1 ] || bad "no layer logs in $dir"

  say "icd_bringup with WDB_TEST_ISOLATE=got (lavapipe: result=fallback reason=no_slot)"
  if [ -x "$B/icd_bringup" ]; then
    bdir=$logs/icd-bringup; mkdir -p "$bdir"
    to 120 "${cenv[@]}" WDB_TEST_SAME_DEVICE=1 WDB_TEST_ISOLATE=got "$B/icd_bringup" >"$bdir/out.txt" 2>&1 || true
    grep -E '^ICD_BRINGUP' "$bdir/out.txt" | cut -c1-300 || true
    l=$(grep -m1 '^ICD_BRINGUP icd_path=' "$bdir/out.txt" || true)
    if [ -n "$l" ]; then
      [ "$(field "$l" isolate)" = got ] || bad "icd_bringup: isolate=$(field "$l" isolate), expected got"
      [ "$(field "$l" result)" = fallback ] || bad "icd_bringup: result=$(field "$l" result), expected fallback"
      [ "$(field "$l" reason)" = no_slot ] || bad "icd_bringup: reason=$(field "$l" reason), expected no_slot"
    else
      echo "note: icd_bringup produced no result line (ICD discovery can fail in a container); not fatal"
    fi
  else
    echo "note: icd_bringup not built; skipped"
  fi

  if [ "$failed" -eq 0 ]; then echo "test-isolate-lavapipe: PASS"; exit 0; fi
  echo "test-isolate-lavapipe: FAIL"; exit 1
fi

# ---- host side ------------------------------------------------------------------------------------
command -v docker >/dev/null 2>&1 || { echo "test-isolate-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools libxcb1 ca-certificates \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-isolate-lavapipe:$sum

rebuild=0
for a in "$@"; do
  case $a in
    --rebuild-image) rebuild=1 ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-isolate-lavapipe: building image $image"
  printf '%s' "$dockerfile" | docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-isolate-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-isolate-lavapipe-$$
watcher=""
# shellcheck disable=SC2329  # invoked by the EXIT trap below
cleanup() { [ -n "$watcher" ] && kill "$watcher" 2>/dev/null || true; docker rm -f "$cname" >/dev/null 2>&1 || true; }
trap cleanup EXIT
trap 'echo "test-isolate-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-isolate-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_ISO_BUILD=$build_dir" -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" \
  "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-isolate-lavapipe.sh --inner || rc=$?
exit "$rc"
