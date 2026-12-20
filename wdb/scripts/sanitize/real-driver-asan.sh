#!/bin/bash
# One ASan + UBSan wdb_smoke scenario on a real driver (docs/SANITIZE.md section 7): --no-fork, one scenario per process,
# the slow unwinder and the nodlclose shim so driver stacks are whole, reports classified by classify.py (appended to
# <outdir>/reports.txt, full layer reports to <outdir>/findings.txt; then run alloc_site.py on that file).
#
#   real-driver-asan.sh <build-asan dir> <outdir> <label> <scenario> [ENV=VAL...] [-- wdb_smoke args...]
#
# The layer is loaded from a private manifest named by VK_IMPLICIT_LAYER_PATH (an installed WDB of the same name is not
# seen). The caller sets the display and GPU environment (DISPLAY / WAYLAND_DISPLAY, WDB_GPU_A, ...). Set WDB_GPU_LOCK to a
# file to run the process under flock on it (a shared machine). Prints one line:
#   RUN <label> rc=<exit> [state=<AFR state>] | run=... reports=<n> layer=<n> suppressed=<n> other=<n> | <SMOKE line>
# Exit 86 is the sanitizer's (a report, leaks included), as in the lavapipe bench.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
B=$(cd "$1" && pwd) out=$2 label=$3 scen=$4
shift 4
envs=()
while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
[ $# -gt 0 ] && shift
mkdir -p "$out"; out=$(cd "$out" && pwd)
d=$out/$label; rm -rf "$d"; mkdir -p "$d" "$B/manifest-private"
sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" "$src/layer/VkLayer_wdb_afr.json.in" >"$B/manifest-private/VkLayer_wdb_afr.json"
[ -f "$B/nodlclose.so" ] || cc -shared -fPIC -O2 -o "$B/nodlclose.so" "$here/nodlclose.c" || exit 1
runtime=$(ldd "$B/libVkLayer_wdb_afr.so" | awk '/libasan/ {print $3; exit}')
[ -n "$runtime" ] || { echo "RUN $label: $B is not an address sanitizer build"; exit 1; }
fmt='    #%n %p %F %L {%m}'
lock=()
[ -n "${WDB_GPU_LOCK:-}" ] && lock=(flock "$WDB_GPU_LOCK")
rc=0
${lock[@]+"${lock[@]}"} timeout -k 5 "${WDB_SAN_TIMEOUT:-120}" env \
  VK_IMPLICIT_LAYER_PATH="$B/manifest-private" WDB_LOG_DIR="$d" WDB_LOG_LEVEL="${WDB_LOG_LEVEL:-debug}" \
  ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:exitcode=86:detect_odr_violation=2:check_initialization_order=1:fast_unwind_on_malloc=0:malloc_context_size=64:log_path=$d/san:stack_trace_format='$fmt'" \
  LSAN_OPTIONS="suppressions=$here/lsan.supp:print_suppressions=1" \
  UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=86:log_path=$d/san:stack_trace_format='$fmt'" \
  LD_PRELOAD="$runtime:$B/nodlclose.so" ${envs[@]+"${envs[@]}"} \
  "$B/tools/wdb_smoke/wdb_smoke" --no-fork --out "$d" --scenario "$scen" "$@" >"$d/stdout.txt" 2>"$d/stderr.txt" || rc=$?
files=()
for f in "$d"/san.*; do [ -f "$f" ] && files+=("$f"); done
sum=$(python3 "$here/classify.py" --run "$label" --layer libVkLayer_wdb_afr.so --findings "$out/findings.txt" ${files[@]+"${files[@]}"} |
  tee -a "$out/reports.txt" | grep '^SAN_SUMMARY')
res=$(grep -E "^SMOKE scenario=$scen " "$d/stdout.txt" | tail -1 | cut -c1-160)
afr=$(grep -h ' AFR_INIT ' "$d"/layer-*.log 2>/dev/null | head -1 | grep -oE 'state=[a-z_]+' | head -1)
echo "RUN $label rc=$rc ${afr:-} | ${sum#SAN_SUMMARY } | ${res:-NO SMOKE LINE}"
