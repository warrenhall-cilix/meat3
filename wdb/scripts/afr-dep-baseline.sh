#!/usr/bin/env bash
# Baseline of the AFR dependency scenarios (tools/wdb_smoke/sc_afr_dep.cpp) on lavapipe, informational: runs each scenario
#   none     no layer                                    (must pass)
#   mirror   WDB_MODE=mirror, b_exec=full               (must pass)
#   vvl      no layer, Khronos validation + synchronisation validation (must pass with DIAG vvl_loaded=1 and val_errors=0; a run
#            without the layer loaded fails the script, so a bad image cannot pass vacuously)
#   both     WDB_MODE=afr WDB_AFR_EXEC=both, the mirror oracle's environment (informational)
#   both_shadow  the same with WDB_TEST_MEM=shadow_cached (the afr bench's environment; host readbacks read zeros there)
#   owner_nomem  WDB_MODE=afr WDB_AFR_EXEC=owner pattern ab, without WDB_TEST_MEM
#   owner    the same with WDB_TEST_MEM=shadow_cached, as scripts/test-afr-lavapipe.sh step 5
#   both_nochk / owner_nochk / owner_nomem_nochk  the same three with WDB_SMOKE_SELFCHECK=0: no host readback in the frame's command
#            buffer, so under exec=owner the frame is render work for its owner only (docs/AFR.md A6); the layer's AFR_FRAME px0 / pxc
#            against AFR_EXPECT is then the only check (the LAYER-PIXELS column). This is the table later packages must turn green.
# and prints one table row per run: the scenario's own result, its self-check tally (AFR_SELFCHECK bad / first_bad) and, from the
# layer log, how many handed-over B frames (AFR_FRAME owner=b) differ from AFR_EXPECT. Exit 0 unless a "none", "mirror" or "vvl" run
# fails. The SELF-CHECK column reads "off" when the application's own check was disabled (WDB_SMOKE_SELFCHECK=0, frames=0): it is not a
# pass. A scenario that prints SMOKE result=pass under a _nochk condition says nothing about the dependency: read LAYER-PIXELS.
# The accumulation scenarios are compared with one count of tolerance per channel in LAYER-PIXELS, the same rule as their own
# self-check (an 8-bit UNORM blend may round differently on other hardware); the steps are two or more apart, so a stale frame still shows.
# Strict mode: WDB_DEP_REQUIRE=<cond>:<scenario>[,<cond>:<scenario>...] additionally exits non-zero unless each named run has
# LAYER-PIXELS checked>0, bad=0 and, for a condition with owner in its name, a_skip>0 (work was really split). A later package gates on
# it once its scenarios are green, e.g. WDB_DEP_REQUIRE=owner_nochk:afr_dep_accum,owner_nochk:afr_dep_pingpong.
#   scripts/afr-dep-baseline.sh [--rebuild-image]
# Env: WDB_DEP_SCENARIOS (default: all eight), WDB_DEP_REQUIRE (strict mode, above), WDB_DEP_CONDS (default: none,mirror,vvl,both,both_shadow,owner_nomem,owner,
#      both_nochk,owner_nochk,owner_nomem_nochk), WDB_AFR_FRAMES (30),
#      WDB_DEP_EXTRA (extra layer environment for the afr runs, e.g. "WDB_AFR_PATTERN=b"), WDB_LAVAPIPE_PLATFORM (linux/arm64),
#      WDB_LAVAPIPE_BASE (debian:trixie), WDB_LAVAPIPE_BUILD (build-lavapipe), WDB_LAVAPIPE_TIMEOUT (3600),
#      WDB_SMOKE_STEP_TIMEOUT (300 per run).
# Same image and build directory as scripts/test-afr-lavapipe.sh; logs land in <build>/lavapipe-logs-afr-dep/.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_LAVAPIPE_BUILD:-build-lavapipe}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-300}
frames=${WDB_AFR_FRAMES:-30}
scenarios=${WDB_DEP_SCENARIOS:-afr_dep_accum,afr_dep_pingpong,afr_dep_accum_rp,afr_dep_mixed,afr_dep_occlusion,afr_dep_occlusion_copy,afr_dep_readback,afr_dep_timestamps}
conds=${WDB_DEP_CONDS:-none,mirror,vvl,both,both_shadow,owner_nomem,owner,both_nochk,owner_nochk,owner_nomem_nochk}

if [ "${1:-}" = "--inner" ]; then
  cd /src
  B=/src/$build_dir
  logs=$B/lavapipe-logs-afr-dep
  smoke=$B/tools/wdb_smoke/wdb_smoke
  export HOME=/root
  required_failed=0; vvl_missing=0; vvl_bad=0
  declare -A lpmap
  mkdir -p "$logs"; rm -rf "${logs:?}"/* 2>/dev/null || true
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1)

  echo "== configure + build ($build_dir)"
  timeout 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; exit 1; }
  timeout 3000 cmake --build "$B" >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; exit 1; }
  mf=$HOME/.local/share/vulkan/implicit_layer.d; mkdir -p "$mf"
  sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
  runner=(); command -v xvfb-run >/dev/null 2>&1 && runner=(xvfb-run -a -s "-screen 0 1280x720x24")

  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }
  # px_check <layer log> <stdout> <scenario> <tol>: "checked=<n> bad=<n>" for AFR_FRAME owner=b lines against AFR_EXPECT (px0, pxc; either byte order).
  px_check() {
    awk -v scen="$3" -v tol="$4" '
      function hx(c) { return index("0123456789abcdef", c) - 1 }
      function close8(a, b,   i, d) { for (i = 1; i <= 7; i += 2) { d = hx(substr(a, i, 1)) * 16 + hx(substr(a, i + 1, 1)) - hx(substr(b, i, 1)) * 16 - hx(substr(b, i + 1, 1)); if (d > tol || d < -tol) return 0 } return 1 }
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function same(got, want) { got = norm(got); return length(got) == 8 && (close8(got, want) || close8(got, rev(want))) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT / && kv($0, "scenario") == scen) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        f = kv($0, "frame") + 0; checked++
        if (!(f in e0) || !same(kv($0, "px0"), e0[f]) || !same(kv($0, "pxc"), ec[f])) { bad++; if (!first_bad_set) { first_bad = f; first_bad_set = 1 } }
      }
      END { printf "checked=%d bad=%d first_bad=%s\n", checked, bad, (first_bad_set ? first_bad : "-") }' "$2" "$1"
  }

  rows=()
  for scen in ${scenarios//,/ }; do
    for cond in ${conds//,/ }; do
      label=$scen-$cond; dir=$logs/$label; mkdir -p "$dir"
      case $cond in
        none) env_=() ;;
        vvl) env_=(VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT) ;;
        mirror) env_=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1) ;;
        both) env_=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        both_shadow) env_=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        owner_nomem) env_=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        both_nochk) env_=(WDB_SMOKE_SELFCHECK=0 WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_MIRROR_STRICT=1 WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        owner_nochk) env_=(WDB_SMOKE_SELFCHECK=0 WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        owner_nomem_nochk) env_=(WDB_SMOKE_SELFCHECK=0 WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        owner) env_=(WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug ${WDB_DEP_EXTRA:-}) ;;
        *) echo "unknown condition $cond" >&2; exit 2 ;;
      esac
      echo "== $label"
      rc=0
      timeout --kill-after=10 "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" "${env_[@]}" "${runner[@]}" "$smoke" --out "$dir" --timeout 120 --windowed \
        --scenario "$scen" --frames "$frames" >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$?
      line=$(grep -E "^SMOKE scenario=$scen " "$dir/stdout.txt" | head -1 || true)
      res=$(field "$line" result); res=${res:-none}
      [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] && res=TIMEOUT
      reason=$(printf '%s' "$line" | sed -n 's/.* reason=\("[^"]*"\|-\) .*/\1/p' | cut -c1-110)
      sc=$(grep -E "^AFR_SELFCHECK scenario=$scen " "$dir/stdout.txt" | head -1 || true)
      selfbad=$(field "$sc" bad); selffirst=$(field "$sc" first_bad)
      selftxt="self bad=${selfbad:--} first=${selffirst:--}"
      [ "$(field "$sc" frames)" = 0 ] && selftxt="self off"
      if [ "$cond" = vvl ]; then
        if ! grep -q '^DIAG vvl_loaded=1' "$dir/stdout.txt"; then selftxt="vvl NOT loaded"; vvl_missing=1
        else selftxt="vvl errors=$(field "$line" val_errors)"; [ "$(field "$line" val_errors)" = 0 ] || vvl_bad=1; fi
      fi
      lp="-"
      for f in "$dir"/layer-*.log; do
        [ -f "$f" ] || continue
        grep -q 'AFR_SWAPCHAIN ' "$f" || continue
        case $scen in afr_dep_accum|afr_dep_accum_rp|afr_dep_pingpong) tol=1 ;; *) tol=0 ;; esac
        lp=$(px_check "$f" "$dir/stdout.txt" "$scen" "$tol")
        st=$(grep 'AFR_STATS ' "$f" | tail -1 || true)
        lp="$lp frames_b=$(field "$st" frames_b) a_skip=$(field "$st" a_cbs_skipped) both=$(field "$st" cbs_both)"
      done
      printf '%s\n' "$line" | cut -c1-300
      rows+=("$scen|$cond|$res|$selftxt|layer $lp|$reason")
      lpmap[$cond:$scen]=$lp
      case $cond in none|mirror|vvl) [ "$res" = pass ] || [ "$res" = skip ] || required_failed=1 ;; esac
    done
  done
  echo
  printf '%-20s %-18s %-8s %-24s %-52s %s\n' SCENARIO COND RESULT SELF-CHECK LAYER-PIXELS REASON
  for r in "${rows[@]}"; do IFS='|' read -r a b c d e g <<<"$r"; printf '%-20s %-18s %-8s %-24s %-52s %s\n' "$a" "$b" "$c" "$d" "$e" "$g"; done
  [ "$vvl_missing" -eq 0 ] || { echo "afr-dep-baseline: the validation layer was not loaded in a vvl run (image without vulkan-validationlayers? drop vvl from WDB_DEP_CONDS)"; required_failed=1; }
  [ "$vvl_bad" -eq 0 ] || required_failed=1
  strict_failed=0
  for req in ${WDB_DEP_REQUIRE//,/ }; do
    v=${lpmap[$req]:-}
    ok=1
    case $v in *"checked="[1-9]*" bad=0 "*) ;; *) ok=0 ;; esac
    case $req in *owner*) case $v in *"a_skip="[1-9]*) ;; *) ok=0 ;; esac ;; esac
    if [ "$ok" -eq 1 ]; then echo "afr-dep-baseline: require $req: ok ($v)"; else echo "afr-dep-baseline: require $req: NOT MET (${v:-no run})"; strict_failed=1; fi
  done
  if [ "$required_failed" -eq 0 ] && [ "$strict_failed" -eq 0 ]; then echo "afr-dep-baseline: required runs PASS"; exit 0; fi
  echo "afr-dep-baseline: FAIL (a none/mirror/vvl run did not pass, or a WDB_DEP_REQUIRE entry is not met)"; exit 1
fi

command -v docker >/dev/null 2>&1 || { echo "afr-dep-baseline: docker not found" >&2; exit 2; }
dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-mirror-lavapipe:$sum
if [ "${1:-}" = "--rebuild-image" ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "afr-dep-baseline: building image $image"
  printf '%s' "$dockerfile" | docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null || { echo "image build failed" >&2; exit 1; }
fi
cname=wdb-afr-dep-$$
trap 'docker rm -f "$cname" >/dev/null 2>&1 || true' EXIT
trap 'echo "afr-dep-baseline: interrupted" >&2; exit 130' INT TERM
docker run --rm --name "$cname" --platform "$platform" -v "$root:/src" -w /src \
  -e "WDB_LAVAPIPE_BUILD=$build_dir" -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" -e "WDB_AFR_FRAMES=$frames" -e "WDB_DEP_SCENARIOS=$scenarios" \
  -e "WDB_DEP_CONDS=$conds" -e "WDB_DEP_REQUIRE=${WDB_DEP_REQUIRE:-}" -e "WDB_DEP_EXTRA=${WDB_DEP_EXTRA:-}" "$image" timeout --kill-after=30 "$total_timeout" bash scripts/afr-dep-baseline.sh --inner
