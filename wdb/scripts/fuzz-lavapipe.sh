#!/usr/bin/env bash
# Fuzz the parsers the layer runs inside the game process (tests/fuzz): libFuzzer + AddressSanitizer + UBSan, built with clang
# in a Debian trixie container (the lavapipe benches' base image plus clang; no GPU or Vulkan driver is involved).
#   1. builds the harnesses (-DWDB_BUILD_FUZZERS=ON, build dir build-fuzz) and wdb_unit_tests with the same sanitizers;
#   2. replays every saved reproducer in tests/fuzz/regress/<harness>/ (each was a crash once; must all pass now) and runs
#      wdb_unit_tests under ASan + UBSan (some regression cases, e.g. the template blob's empty entry, are undefined
#      behaviour with no other visible effect: only a sanitizer build catches them coming back);
#   3. fuzzes each harness for --time seconds (default 600), --jobs at a time (default 2), corpus kept in
#      build-fuzz/corpus/<harness> across runs, seeded from tests/fuzz/seeds/<harness> (and for fuzz_spirv every SPIR-V
#      module the project ships: tools/common/shaders/*.spv.h, src/layer/hud/shaders/*.spv.h);
#   4. prints a table (runs, coverage, corpus, crashes); a crash leaves its input in build-fuzz/artifacts/<harness>/.
# Exit status 0 only when no reproducer fails and no harness found anything.
# Wall time: about 5 minutes for the image (first run only) and the build, then ceil(7 / jobs) * time: 7 harnesses at the
# defaults (600 s, 2 jobs) take about 45 minutes; --time 60 is a quick check of about 10 minutes; --regress-only (steps 1
# and 2) about 5 minutes from a cold build directory, under a minute warm. Measured on an arm64 Mac (linux/arm64, native).
# Platform: the host's own architecture (linux/amd64 on x86_64, linux/arm64 on arm64/aarch64): ASan and libFuzzer under
# QEMU user emulation are very slow and ASan's shadow mapping can fail there, so do not force the other one.
# Usage: scripts/fuzz-lavapipe.sh [--time SECONDS] [--jobs N] [--only fuzz_spirv,fuzz_pci] [--regress-only] [--rebuild-image]
# Env: WDB_FUZZ_PLATFORM (default: the host's architecture), WDB_FUZZ_BASE (debian:trixie), WDB_FUZZ_BUILD (build-fuzz),
#      WDB_FUZZ_TIMEOUT (hard limit for the whole container in seconds; default derived from --time).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
case $(uname -m) in
  x86_64|amd64) host_platform=linux/amd64 ;;
  *) host_platform=linux/arm64 ;;
esac
platform=${WDB_FUZZ_PLATFORM:-$host_platform}
base=${WDB_FUZZ_BASE:-debian:trixie}
build_dir=${WDB_FUZZ_BUILD:-build-fuzz}
all="fuzz_spirv fuzz_config fuzz_hud_parse fuzz_pci fuzz_process_filter fuzz_afr_logic fuzz_template_blob"

secs=600 jobs=2 only="" regress_only=0 rebuild=0 inner=0
while [ $# -gt 0 ]; do
  case $1 in
    --inner) inner=1 ;;
    --time) secs=$2; shift ;;
    --jobs) jobs=$2; shift ;;
    --only) only=$2; shift ;;
    --regress-only) regress_only=1 ;;
    --rebuild-image) rebuild=1 ;;
    -h|--help) sed -n '2,23p' "$0"; exit 0 ;;
    *) echo "fuzz-lavapipe: unknown argument $1" >&2; exit 2 ;;
  esac
  shift
done
list=${only:+${only//,/ }}
list=${list:-$all}

if [ "$inner" -eq 1 ]; then
  cd /src
  B=/src/$build_dir
  failed=0
  say() { printf '\n== %s\n' "$*"; }
  mkdir -p "$B/logs"

  say "configure + build ($build_dir, clang, ASan + UBSan + libFuzzer)"
  if ! { cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
           -DWDB_BUILD_FUZZERS=ON -DWDB_BUILD_TESTS=ON >"$B/logs/cmake.log" 2>&1 &&
         cmake --build "$B" --target fuzz_all wdb_unit_tests -- -j"$jobs" >"$B/logs/build.log" 2>&1; }; then
    tail -40 "$B/logs/cmake.log" "$B/logs/build.log" 2>/dev/null || true
    echo "fuzz-lavapipe: BUILD FAILED"; exit 1
  fi

  # SPIR-V seeds: every module the project ships, as binary.
  mkdir -p "$B/seeds/fuzz_spirv"
  python3 - "$B/seeds/fuzz_spirv" tools/common/shaders/*.spv.h src/layer/hud/shaders/*.spv.h <<'PY'
import os, re, struct, sys
out = sys.argv[1]
for h in sys.argv[2:]:
    words = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{8})', open(h).read())]
    with open(os.path.join(out, os.path.basename(h).replace('.spv.h', '.spv')), 'wb') as f:
        f.write(struct.pack('<%dI' % len(words), *words))
PY

  say "replay tests/fuzz/regress"
  for f in $list; do
    d=tests/fuzz/regress/$f
    [ -d "$d" ] && [ -n "$(ls -A "$d" 2>/dev/null)" ] || continue
    if timeout 300 "$B/tests/fuzz/$f" -runs=0 "$d"/* >"$B/logs/$f.regress.log" 2>&1; then
      echo "regress $f: ok ($(ls "$d" | wc -l) input(s))"
    else
      echo "regress $f: FAIL"; tail -30 "$B/logs/$f.regress.log"; failed=1
    fi
  done
  say "wdb_unit_tests under ASan + UBSan"
  if ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
       timeout 600 "$B/wdb_unit_tests" >"$B/logs/unit.log" 2>&1 && ! grep -qE 'runtime error:|^==[0-9]+==ERROR' "$B/logs/unit.log"; then
    echo "unit tests: ok ($(grep -oE 'test cases: *[0-9]+' "$B/logs/unit.log" | tail -1 || true))"
  else
    echo "unit tests: FAIL"; tail -40 "$B/logs/unit.log"; failed=1
  fi

  if [ "$regress_only" -eq 1 ]; then
    [ "$failed" -eq 0 ] && { echo "fuzz-lavapipe: PASS (regress only)"; exit 0; }
    echo "fuzz-lavapipe: FAIL"; exit 1
  fi

  say "fuzz: $list ($secs s each, $jobs at a time)"
  run_one() {
    local f=$1 B=$2 secs=$3
    local corpus=$B/corpus/$f art=$B/artifacts/$f/ seeds=()
    mkdir -p "$corpus" "$art"
    [ -d "tests/fuzz/seeds/$f" ] && seeds+=("tests/fuzz/seeds/$f")
    [ -d "$B/seeds/$f" ] && seeds+=("$B/seeds/$f")
    local dict=()
    [ -f "tests/fuzz/$f.dict" ] && dict=(-dict="tests/fuzz/$f.dict")
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
      timeout --kill-after=30 $((secs + 300)) "$B/tests/fuzz/$f" "${dict[@]}" -max_total_time="$secs" -timeout=10 -rss_limit_mb=2048 \
      -max_len=65536 -print_final_stats=1 -artifact_prefix="$art" "$corpus" "${seeds[@]}" >"$B/logs/$f.log" 2>&1
    echo "$f rc=$?"
  }
  export -f run_one
  printf '%s\n' $list | xargs -P "$jobs" -I{} bash -c 'run_one "$@"' _ {} "$B" "$secs"

  say "summary"
  printf '%-22s %12s %8s %8s %8s %s\n' HARNESS RUNS COV FT CORPUS CRASHES
  for f in $list; do
    log=$B/logs/$f.log
    # (a crashed harness has no final stats: every lookup tolerates a miss)
    runs=$(grep -oE 'stat::number_of_executed_units: [0-9]+' "$log" 2>/dev/null | awk '{print $2}' | tail -1 || true)
    last=$(grep -E '#[0-9]+.*(cov|DONE)' "$log" 2>/dev/null | tail -1 || true)
    cov=$(printf '%s' "$last" | grep -oE 'cov: [0-9]+' | awk '{print $2}' || true)
    ft=$(printf '%s' "$last" | grep -oE 'ft: [0-9]+' | awk '{print $2}' || true)
    n=$(find "$B/corpus/$f" -type f 2>/dev/null | wc -l | tr -d ' ')
    crashes=$(find "$B/artifacts/$f" -type f 2>/dev/null | wc -l | tr -d ' ')
    printf '%-22s %12s %8s %8s %8s %s\n' "$f" "${runs:-?}" "${cov:-?}" "${ft:-?}" "$n" "$crashes"
    if [ "$crashes" -ne 0 ] || grep -qE '^==[0-9]+==ERROR|runtime error:|deadly signal' "$log"; then
      failed=1
      echo "  $f: see $build_dir/logs/$f.log and $build_dir/artifacts/$f/"
    fi
  done
  [ "$failed" -eq 0 ] && { echo "fuzz-lavapipe: PASS"; exit 0; }
  echo "fuzz-lavapipe: FAIL"; exit 1
fi

# ---- host side ------------------------------------------------------------------------------------
command -v docker >/dev/null 2>&1 || { echo "fuzz-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 clang libclang-rt-dev llvm ca-certificates \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-fuzz:$sum

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "fuzz-lavapipe: building image $image"
  printf '%s' "$dockerfile" | docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "fuzz-lavapipe: image build failed" >&2; exit 1; }
fi

n=$(printf '%s\n' $list | wc -l)
total_timeout=${WDB_FUZZ_TIMEOUT:-$(( 1800 + (n + jobs - 1) / jobs * (secs + 330) ))}
cname=wdb-fuzz-$$
watcher=""
# shellcheck disable=SC2329  # invoked by the EXIT trap below
cleanup() {
  if [ -n "$watcher" ]; then kill "$watcher" 2>/dev/null || true; wait "$watcher" 2>/dev/null || true; fi
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "fuzz-lavapipe: interrupted" >&2; exit 130' INT TERM
# The watcher's sleep is killed with it, and never holds this script's stdout / stderr: an orphaned sleep holding them made
# a reader of a pipe (fuzz-lavapipe.sh | tail) wait for the whole timeout after the script had finished.
(
  trap 'kill "$s" 2>/dev/null; exit 0' TERM
  sleep "$total_timeout" </dev/null >/dev/null 2>&1 &
  s=$!
  wait "$s"
  echo "fuzz-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2
  docker kill "$cname" >/dev/null 2>&1
) &
watcher=$!

args=(--time "$secs" --jobs "$jobs")
[ -n "$only" ] && args+=(--only "$only")
[ "$regress_only" -eq 1 ] && args+=(--regress-only)
rc=0
docker run --rm --name "$cname" --platform "$platform" --cpus "$jobs" \
  -v "$root:/src" -w /src -e "WDB_FUZZ_BUILD=$build_dir" \
  "$image" timeout --kill-after=30 "$total_timeout" bash scripts/fuzz-lavapipe.sh --inner "${args[@]}" || rc=$?
exit "$rc"
