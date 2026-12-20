#!/usr/bin/env bash
# vkd3d-proton bench on lavapipe: every target game is a D3D12 title translated by vkd3d-proton, so this runs vkd3d-proton's
# own native Linux build (its demos and a selection of its D3D12 tests) under the WDB layer before a real game does.
# Builds the layer + tools and vkd3d-proton (pinned tag, from its public source) in an arm64 Debian trixie container. Run on the
# dev host:
#   scripts/test-vkd3d-lavapipe.sh [--steps 1,2,3] [--configs plain,recon,mirror,strict,afr,report,afr_report,bexec,hide]
#                                  [--programs gears,test_query_occlusion]
#                                  [--rebuild-image]
#
#   Step 1  build the layer (cmake) and vkd3d-proton (meson, -Denable_tests=true -Denable_extras=true: the demos are extras); install the layer manifest
#   Step 2  every program under every configuration (one process per program and configuration):
#             plain   no layer (the reference: it must pass, or the program is not usable as a probe)
#             recon   WDB_ENABLE=1 WDB_MODE=recon
#             mirror  WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 (vkd3d-proton enables buffer device addresses, so on one device B is
#                     record-only: the configuration of the first real game on one card)
#             strict  the same with WDB_MIRROR_STRICT=1 (anything the layer strips or hides is an error)
#             afr     WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 (expected: AFR_OFF reason=record_only, otherwise mirror behaviour)
#             report  mirror with the dependency recon on (WDB_AFR_REPORT=2, Stage 2b P5): the program's result must not change
#             afr_report  afr with the recon on (the recon observes a record-only B in afr mode too)
#             bexec   mirror with WDB_TEST_B_EXEC=full (ruling 61: B executes, so every vkQueueBindSparse is carried out on B too).
#                     FOR THE LAYER'S LINES, NOT FOR THE RESULTS: vkd3d-proton uses buffer device addresses, and on one device B's
#                     shaders write through A's addresses into A's memory (why one card is record-only, D2), so a test that
#                     reads back what a shader wrote through a root UAV can fail here (test_update_tile_mappings did, 49 of 311
#                     checks, 2026-11-19). Not compared with plain; asserted: no crash or timeout, b_exec=full, b_state=healthy,
#                     and for a test that bound pages sparse_binds_b = sparse_binds_a with no refusal or B failure
#             hide    mirror with WDB_SPARSE=hide (the behaviour before ruling 61): INFORMATION ONLY, never compared with plain and
#                     never failed except on a crash or a timeout; step 3 lists its executed / skipped counts next to mirror's (the
#                     tiled-resource tests skip with sparse hidden: that is the "before" of ruling 61)
#           Programs: the demos gears and triangle (windowed under Xvfb for WDB_VKD3D_SECONDS, default 8, then closed with an
#           Escape key press; they must exit 0 within 20 s), and the D3D12 tests in $tests below (VKD3D_TEST_MATCH, one test per
#           process; "0 failures" and more checks executed than the start-up's one required; every name must be declared
#           in vkd3d-proton's tests/d3d12_tests.h, checked before the runs).
#           Assertions per run: the program's result equals the plain run's (exit code; the tests' executed, failure, skipped
#           and todo counts); no crash, no timeout; never 0 or 1 checks executed (the binary exits 0 when it cannot create a
#           device or runs nothing). With the layer: a layer log exists. mirror / strict / afr: MIRROR_TOPOLOGY, the final
#           MIRROR_STATS shows
#           b_exec=record_only and b_state=healthy, no MIRROR_ASSERT, MIRROR_BAD_MAGIC, MIRROR_LEAK or MIRROR_FALLBACK. afr: an
#           AFR_INIT / AFR_OFF line with reason=record_only. Mirror-class runs use WDB_LOG_LEVEL=debug (MIRROR_PROC_NULL records).
#           report / afr_report: as mirror / afr, plus AFR_DEP_INIT state=on and an AFR_DEP_TOTAL why=destroy per device.
#   Step 3  facts (never fails): per configuration, every MIRROR_EXT_DROPPED, MIRROR_PNEXT_STRIPPED, MIRROR_PROC_NULL
#           why=unmirrored name, the non-zero drop counters of the final MIRROR_STATS, and tools/log2summary.py over the recon
#           logs; written to <logs>/facts.txt and <logs>/recon-summary.md (docs/stage2b/background/vkd3d-on-wdb.md reads them).
#           report / afr_report: each program's AFR_DEP_TOTAL / AFR_DEP_TOP / AFR_DEP_FEND lines and log2summary over the report
#           logs (<logs>/dep-summary.md).
#
# vkd3d-proton: tag v3.1 (commit 4522cc1a8b13, 2026-10-28), cloned with its submodules (dxil-spirv, Vulkan-Headers, SPIRV-Headers) into
# <build>/vkd3d-proton/src and built natively for linux/arm64 with its own documented native meson build (widl from
# mingw-w64-tools through its build-widl.txt, glslang); rebuilt only when the pinned commit changes. Needs network access from
# the container on the first build. Override with WDB_VKD3D_TAG / WDB_VKD3D_COMMIT.
# Docker rules as in the mirror script: always --rm, a hard timeout on every in-container command, a named container that is
# killed on timeout/interrupt, never left behind.
# Env: WDB_LAVAPIPE_PLATFORM (linux/arm64), WDB_LAVAPIPE_BASE (debian:trixie), WDB_VKD3D_BUILD (build-vkd3d),
#      WDB_LAVAPIPE_TIMEOUT (total seconds, 3600), WDB_VKD3D_RUN_TIMEOUT (seconds per program run, 300),
#      WDB_VKD3D_SECONDS (demo run time, 8), WDB_LAVAPIPE_DOCKER_ARGS (extra `docker run` arguments), WDB_BENCH_EXTRA_ENV
#      ("VAR=val ..." added to every run, e.g. WDB_AFR_DEPSYNC_WAIT=gpu).
# Logs land in <build>/vkd3d-logs/<config>/<program>/ on the host.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
platform=${WDB_LAVAPIPE_PLATFORM:-linux/arm64}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_VKD3D_BUILD:-build-vkd3d}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}
run_timeout=${WDB_VKD3D_RUN_TIMEOUT:-300}
demo_secs=${WDB_VKD3D_SECONDS:-8}
vkd3d_tag=${WDB_VKD3D_TAG:-v3.1}
vkd3d_commit=${WDB_VKD3D_COMMIT:-4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1}
vkd3d_url=https://github.com/HansKristian-Work/vkd3d-proton.git

# D3D12 tests run one per process: presentation is covered by the demos (the native test suite has no swapchain tests);
# these cover queries (occlusion, timestamp, statistics, resolve in another list, CPU resolve), readback and maps, heaps and
# placed resources, fences and queue threads, indirect execution (vkd3d's fallback without device-generated commands), bundles;
# and (ruling 61) vkd3d-proton's tiled / reserved resource tests, which skip while the layer hides sparse. On lavapipe vkd3d-proton
# grants TiledResourcesTier 1 (no shaderResourceMinLod, no residencyNonResidentStrict), so the tests that need tier 2 skip in
# every configuration, plain included. test_get_resource_tiling is left out: it fails without the layer on lavapipe (176 of 1759
# checks, 2026-11-19), so it cannot probe the layer.
sparse_tests="test_create_reserved_resource test_update_tile_mappings test_update_tile_mappings_remap_vmem
test_update_tile_mappings_remap_smem test_copy_tiles test_reserved_resource_mapping test_sparse_buffer_memory_lifetime
test_sparse_default_mapping test_sparse_depth_stencil_rendering"
tests="test_query_occlusion test_query_timestamp test_query_pipeline_statistics test_resolve_query_data_in_different_command_list
test_query_heap_cpu_resolve_occlusion test_map_resource test_map_placed_resources test_copy_buffer_texture test_write_buffer_immediate
test_create_heap test_create_placed_resource test_gpu_signal_fence test_multithread_command_queue_exec test_draw_instanced
test_execute_indirect test_bundle_state_inheritance
$sparse_tests"
demos="gears triangle"

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps="1,2,3"; configs="plain recon mirror strict afr report afr_report bexec hide"; programs=""
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
      --configs) shift; configs=${1//,/ } ;;
      --programs) shift; programs=${1//,/ } ;;
    esac
    shift
  done
  [ -n "$programs" ] || programs="$demos $(echo $tests)"
  cd /src
  B=/src/$build_dir
  logs=$B/vkd3d-logs
  vsrc=$B/vkd3d-proton/src
  vbuild=$B/vkd3d-proton/build
  export HOME=/root
  failed=0
  rows=()

  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; run_ok=0; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  # Clean environment for every run so a stray variable cannot change what is tested. vkd3d-proton's disk pipeline cache is
  # off so every configuration compiles the same way and nothing is written into the tree.
  cenv=(env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1 VKD3D_SHADER_CACHE_PATH=0)
  # WDB_BENCH_EXTRA_ENV="VAR=val ...": added to every run (e.g. WDB_AFR_DEPSYNC_WAIT=gpu: ruling 57's one run with the overlapped copy)
  read -r -a bench_extra <<<"${WDB_BENCH_EXTRA_ENV:-}"
  cenv+=(${bench_extra[@]+"${bench_extra[@]}"})
  [ ${#bench_extra[@]} -gt 0 ] && echo "test-vkd3d-lavapipe: every run with ${bench_extra[*]}"
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  config_env() {  # the WDB environment of a configuration
    case $1 in
      plain) ;;
      recon) echo "WDB_ENABLE=1 WDB_MODE=recon" ;;
      mirror) echo "WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug" ;;
      strict) echo "WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_MIRROR_STRICT=1 WDB_LOG_LEVEL=debug" ;;
      afr) echo "WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug" ;;
      report) echo "WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug WDB_AFR_REPORT=2 WDB_AFR_REPORT_PERIOD_S=0" ;;
      afr_report) echo "WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug WDB_AFR_REPORT=2 WDB_AFR_REPORT_PERIOD_S=0" ;;
      bexec) echo "WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug" ;;
      hide) echo "WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_SPARSE=hide WDB_LOG_LEVEL=debug" ;;
      *) echo "unknown configuration $1" >&2; return 1 ;;
    esac
  }

  build_wdb() {
    say "configure + build the layer ($build_dir)"
    to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; return 1; }
    to 3000 cmake --build "$B" >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; bad "layer build failed"; return 1; }
    [ -f "$B/libVkLayer_wdb_afr.so" ] || { bad "the layer was not built"; return 1; }
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
    echo "built the layer"
  }

  build_vkd3d() {
    local stamp=$B/vkd3d-proton/stamp want="$vkd3d_tag $vkd3d_commit"
    if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$want" ] && [ -x "$vbuild/demos/gears" ] && [ -x "$vbuild/tests/d3d12" ]; then
      echo "vkd3d-proton $want: already built"
      return 0
    fi
    say "vkd3d-proton $vkd3d_tag: clone (with submodules) + native meson build"
    rm -rf "$B/vkd3d-proton"; mkdir -p "$B/vkd3d-proton"
    to 900 git clone -q --branch "$vkd3d_tag" --depth 1 --recurse-submodules --shallow-submodules "$vkd3d_url" "$vsrc" 2>/tmp/clone.log \
      || { tail -20 /tmp/clone.log; bad "vkd3d-proton clone failed (network?)"; return 1; }
    local got; got=$(git -C "$vsrc" rev-parse HEAD)
    [ "$got" = "$vkd3d_commit" ] || { bad "vkd3d-proton $vkd3d_tag is commit $got, expected $vkd3d_commit (the tag moved?)"; return 1; }
    git -C "$vsrc" submodule status | sed 's/^/  submodule /'
    # Native build as its README describes; build-widl.txt points meson at mingw-w64-tools' widl (Debian has no plain widl).
    to 1500 meson setup "$vbuild" "$vsrc" --buildtype release --native-file "$vsrc/build-widl.txt" -Denable_tests=true -Denable_extras=true >/tmp/meson.log 2>&1 \
      || { tail -40 /tmp/meson.log; bad "vkd3d-proton meson setup failed"; return 1; }
    to 3000 ninja -C "$vbuild" >/tmp/ninja.log 2>&1 || { grep -E 'error|FAILED' -A6 /tmp/ninja.log | head -60; bad "vkd3d-proton build failed"; return 1; }
    echo "$want" >"$stamp"
    echo "built vkd3d-proton $want"
  }

  step1() { build_wdb && build_vkd3d; }

  # run_program <config> <program>: one run; writes <dir>/stdout.txt, stderr.txt, rc.txt and layer-*.log.
  run_program() {
    local cfg=$1 prog=$2 dir=$logs/$1/$2 envs rc=0
    rm -rf "$dir"; mkdir -p "$dir"
    read -r -a envs <<<"$(config_env "$cfg")"
    case $prog in
      gears|triangle)
        # The demo runs until its window gets an Escape key press; xdotool sends it after $demo_secs seconds.
        (cd "$dir" && to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" ${envs[@]+"${envs[@]}"} \
          xvfb-run -a -s "-screen 0 1280x720x24" bash /src/scripts/test-vkd3d-lavapipe.sh --demo "$vbuild/demos/$prog" "$demo_secs") \
          >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$? ;;
      *)
        (cd "$dir" && to "$run_timeout" "${cenv[@]}" WDB_LOG_DIR="$dir" ${envs[@]+"${envs[@]}"} VKD3D_TEST_MATCH="$prog" "$vbuild/tests/d3d12") \
          >"$dir/stdout.txt" 2>"$dir/stderr.txt" || rc=$? ;;
    esac
    echo "$rc" >"$dir/rc.txt"
  }

  # result_of <dir>: "rc=<n> <detail>" where detail is the demo's exit or the tests' summary counts.
  result_of() {
    local dir=$1 rc s
    rc=$(cat "$dir/rc.txt")
    if s=$(grep -oE 'DEMO_EXIT [a-z]+=[0-9a-z]+' "$dir/stdout.txt" | tail -1); then echo "rc=$rc ${s#DEMO_EXIT }"; return; fi
    # The whole summary, "N tests executed (F failures, S successful todo, K skipped, T todo, B bugs)", so a layer run
    # must match plain on skips and todos too: a feature the layer hides can turn a failure into a skip.
    s=$(grep -oE '[0-9]+ tests executed \([^)]*\)' "$dir/stdout.txt" | tail -1 | sed -E 's/ tests executed \(/ tests, /; s/\)$//')
    echo "rc=$rc ${s:-no summary}"
  }

  # assert_run <config> <program>
  assert_run() {
    local cfg=$1 prog=$2 dir=$logs/$1/$2 ref=$logs/plain/$2 res last f n
    res=$(result_of "$dir")
    if [ "$cfg" = plain ]; then
      case $res in
        "rc=0 exit=0"|rc=0\ *" 0 failures,"*) ;;
        *) bad "$prog: the plain run itself fails ($res): not usable as a probe" ;;
      esac
    elif [ "$cfg" = hide ] || [ "$cfg" = bexec ]; then
      :  # hide: information only (the "before" of ruling 61); bexec: the layer's lines only (see config_env): compared with nothing
    else
      if [ -f "$ref/rc.txt" ]; then
        [ "$res" = "$(result_of "$ref")" ] || bad "$cfg/$prog: $res, the plain run gave $(result_of "$ref")"
      else
        case $res in "rc=0 exit=0"|rc=0\ *" 0 failures,"*) ;; *) bad "$cfg/$prog: $res (no plain run to compare)" ;; esac
      fi
      ls "$dir"/layer-*.log >/dev/null 2>&1 || bad "$cfg/$prog: no layer log"
    fi
    case $res in *rc=124*|*rc=137*|*"no summary"*) bad "$cfg/$prog: crashed or timed out ($res)" ;; esac
    # The d3d12 binary exits 0 whatever it ran. Its start-up (init_adapter_info) counts 1 check when it creates a device and
    # 0 when it cannot; a name that matches nothing adds none. So 0 or 1 executed means no selected test ran: never a pass,
    # for plain least of all (every layer run would then equal it).
    [ "$cfg" = hide ] || [ "$cfg" = bexec ] || case $res in "rc="*" 0 tests,"*|"rc="*" 1 tests,"*) bad "$cfg/$prog: no selected test executed ($res)" ;; esac
    case $cfg in
      mirror|strict|afr|report|afr_report|bexec)
        for f in "$dir"/layer-*.log; do
          [ -f "$f" ] || continue
          grep -q 'MIRROR_TOPOLOGY ' "$f" || bad "$cfg/$prog: no MIRROR_TOPOLOGY in ${f##*/}"
          for n in MIRROR_ASSERT MIRROR_BAD_MAGIC MIRROR_LEAK MIRROR_FALLBACK; do
            if grep -q "$n " "$f"; then grep -h "$n " "$f" | head -3 | cut -c1-250; bad "$cfg/$prog: $n in ${f##*/}"; fi
          done
          last=$(grep 'MIRROR_STATS ' "$f" | tail -1 || true)
          [ -n "$last" ] || { bad "$cfg/$prog: no MIRROR_STATS in ${f##*/}"; continue; }
          local want_ex=record_only; [ "$cfg" = bexec ] && want_ex=full
          [ "$(field "$last" b_exec)" = "$want_ex" ] || bad "$cfg/$prog: final MIRROR_STATS b_exec=$(field "$last" b_exec), expected $want_ex"
          # Ruling 61: sparse is shown on one device (same_device), and a tiled-resource test that bound pages did so on A; on B
          # too when B executes (bexec), skipped as record-only otherwise. Never a refusal or a failure.
          [ "$(field "$last" sparse)" = shown ] || bad "$cfg/$prog: final MIRROR_STATS sparse=$(field "$last" sparse), expected shown"
          local sa sb sr k
          sa=$(field "$last" sparse_binds_a); sb=$(field "$last" sparse_binds_b); sr=$(field "$last" sparse_skipped_record_only)
          if [ "${sa:-0}" -gt 0 ]; then
            if [ "$cfg" = bexec ]; then [ "$sb" = "$sa" ] || bad "$cfg/$prog: sparse_binds_b=$sb, sparse_binds_a=$sa"
            else [ "${sb:-0}" = 0 ] && [ "${sr:-0}" -gt 0 ] || bad "$cfg/$prog: record-only B: sparse_binds_b=$sb sparse_skipped_record_only=$sr"; fi
          fi
          for k in sparse_refused_shared_memory sparse_refused_queue_family sparse_missing_on_b sparse_b_failures sparse_reqs_differ; do
            [ "$(field "$last" $k)" = 0 ] || bad "$cfg/$prog: $k=$(field "$last" $k)"
          done
          [ "$(field "$last" b_state)" = healthy ] || bad "$cfg/$prog: final MIRROR_STATS b_state=$(field "$last" b_state)"
          if [ "$cfg" = afr ] || [ "$cfg" = afr_report ]; then
            grep -qE 'AFR_(INIT|OFF) .*reason=record_only' "$f" || bad "$cfg/$prog: no AFR_INIT / AFR_OFF reason=record_only in ${f##*/}"
          fi
          if [ "$cfg" = report ] || [ "$cfg" = afr_report ]; then  # the recon observed this device to the end (Stage 2b P5)
            grep -q 'AFR_DEP_INIT .*state=on ' "$f" || bad "$cfg/$prog: no AFR_DEP_INIT state=on in ${f##*/}"
            grep -q 'AFR_DEP_TOTAL .*why=destroy ' "$f" || bad "$cfg/$prog: no AFR_DEP_TOTAL why=destroy in ${f##*/}"
          fi
        done ;;
    esac
    run_note="$res"
  }

  step2() {
    local cfg prog
    # A mistyped or renamed test matches nothing and runs 0 tests; catch it by name before the runs.
    for prog in $programs; do
      case $prog in gears|triangle) continue ;; esac
      grep -qE "decl_test\($prog\);" "$vsrc/tests/d3d12_tests.h" || { echo "FAIL: $prog is not a test of vkd3d-proton $vkd3d_tag"; failed=1; }
    done
    for cfg in $configs; do
      for prog in $programs; do
        run_ok=1; run_note=""
        printf '%-7s %-52s ' "$cfg" "$prog"
        run_program "$cfg" "$prog"
        assert_run "$cfg" "$prog" >"$logs/$cfg/$prog/assert.txt"
        if [ "$run_ok" -eq 1 ]; then echo "PASS $run_note"; rows+=("$cfg|$prog|PASS|$run_note")
        else echo "FAIL $run_note"; sed 's/^/    /' "$logs/$cfg/$prog/assert.txt"; rows+=("$cfg|$prog|FAIL|$run_note"); failed=1; fi
      done
    done
  }

  # Step 3: facts for docs/stage2b/background/vkd3d-on-wdb.md (never fails).
  step3() {
    local out=$logs/facts.txt cfg
    : >"$out"
    for cfg in $configs; do
      [ -d "$logs/$cfg" ] || continue
      [ "$cfg" = plain ] && continue
      {
        echo "### $cfg"
        echo "-- MIRROR_EXT_DROPPED (extension, programs)"
        grep -h 'MIRROR_EXT_DROPPED ' "$logs/$cfg"/*/layer-*.log 2>/dev/null | grep -oE 'ext=[^ ]+' | sort | uniq -c || true
        echo "-- MIRROR_PNEXT_STRIPPED (sType in command, logs)"
        grep -h 'MIRROR_PNEXT_STRIPPED ' "$logs/$cfg"/*/layer-*.log 2>/dev/null | grep -oE 'stype=[^ ]+ in=[^ ]+' | sort | uniq -c || true
        # The loader resolves every device command it knows through the layer too; only the names in vkd3d-proton's own
        # list (libs/vkd3d/vulkan_procs.h) are its requests.
        echo "-- MIRROR_PROC_NULL why=unmirrored, commands vkd3d-proton asks for (command, logs)"
        grep -oE 'VK_DEVICE_(EXT_)?PFN\([A-Za-z0-9]+\)' "$vsrc/libs/vkd3d/vulkan_procs.h" | sed -E 's/.*\(//; s/\)//' | sort -u >/tmp/vkd3d_procs.txt
        grep -h 'MIRROR_PROC_NULL .*why=unmirrored' "$logs/$cfg"/*/layer-*.log 2>/dev/null | grep -oE 'name=[^ ]+' | sed 's/^name=//' \
          | grep -xFf /tmp/vkd3d_procs.txt | sort | uniq -c || true
        echo "-- final MIRROR_STATS, non-zero drop counters (program: counters)"
        for d in "$logs/$cfg"/*/; do
          local l; l=$(grep -h 'MIRROR_STATS ' "$d"layer-*.log 2>/dev/null | tail -1 || true)
          [ -n "$l" ] || continue
          echo "$(basename "$d"): $(printf '%s\n' "$l" | grep -oE '(drop_[a-z_A-Z]+|drops_total|b_cmdbufs_dropped|pnext_stripped|b_waits_elided)=[1-9][0-9]*' | tr '\n' ' ')"
        done
        echo "-- MIRROR_DROPS at device destroy (program: command:reason=n)"
        for d in "$logs/$cfg"/*/; do
          local dl; dl=$(grep -h 'MIRROR_DROPS why=destroy ' "$d"layer-*.log 2>/dev/null | grep -oE ' [A-Za-z0-9]+:[A-Za-z_]+=[0-9]+' | sed 's/^ //' | sort | uniq | tr '\n' ';' || true)
          [ -z "$dl" ] || echo "$(basename "$d"): $dl"
        done
        echo "-- AFR_INIT / AFR_OFF"
        grep -h -oE 'AFR_(INIT|OFF) .*' "$logs/$cfg"/*/layer-*.log 2>/dev/null | cut -c1-160 | sort | uniq -c || true
        if [ "$cfg" = report ] || [ "$cfg" = afr_report ]; then
          echo "-- dependency recon (program: AFR_DEP_TOTAL why=destroy, AFR_DEP_TOP rows, AFR_DEP_FEND)"
          for d in "$logs/$cfg"/*/; do
            grep -h -oE 'AFR_DEP_(TOTAL|TOP) dev=D[0-9]+ why=destroy .*|AFR_DEP_FEND .*' "$d"layer-*.log 2>/dev/null | sed "s|^|$(basename "$d"): |" || true
          done
        fi
        echo
      } >>"$out"
    done
    # Ruling 61: the tiled-resource tests per configuration (executed / skipped from the summary line; the binds from the final
    # MIRROR_STATS). hide is the behaviour before ruling 61.
    {
      echo "### sparse (ruling 61): tiled-resource tests per configuration"
      local p d rs ex sk fl last
      for cfg in $configs; do
        for p in $sparse_tests; do
          d=$logs/$cfg/$p
          [ -f "$d/rc.txt" ] || continue
          rs=$(grep -oE '[0-9]+ tests executed \([^)]*\)' "$d/stdout.txt" | tail -1)
          last=$(grep -h 'MIRROR_STATS ' "$d"/layer-*.log 2>/dev/null | grep ' sparse_bind_calls=' | sort -t= -k1 | tail -1 || true)
          printf '%-11s %-40s %s binds_a=%s binds_b=%s skipped_record_only=%s\n' "$cfg" "$p" "${rs:-no summary}" \
            "$(field "$last" sparse_binds_a)" "$(field "$last" sparse_binds_b)" "$(field "$last" sparse_skipped_record_only)"
        done
      done
      echo
    } >>"$out"
    cat "$out"
    if [ -d "$logs/report" ]; then
      python3 tools/log2summary.py -o "$logs/dep-summary.md" "$logs/report" >/dev/null 2>&1 || echo "log2summary.py (report) failed (non-fatal)"
      [ -f "$logs/dep-summary.md" ] && echo "dependency recon summary: $build_dir/vkd3d-logs/dep-summary.md"
    fi
    if [ -d "$logs/recon" ]; then
      python3 tools/log2summary.py -o "$logs/recon-summary.md" "$logs/recon" >/dev/null 2>&1 || echo "log2summary.py failed (non-fatal)"
      [ -f "$logs/recon-summary.md" ] && echo "recon summary: $build_dir/vkd3d-logs/recon-summary.md"
    fi
  }

  mkdir -p "$logs"
  case ",$steps," in *,1,*) step1 || { echo "test-vkd3d-lavapipe: FAIL (build)"; exit 1; } ;; esac
  case ",$steps," in *,2,*) say "STEP 2: programs x configurations"; step2 ;; esac
  case ",$steps," in *,3,*) say "STEP 3: facts"; step3 ;; esac

  say "summary"
  printf '%-7s %-52s %-5s %s\n' CONFIG PROGRAM RESULT DETAIL
  for r in ${rows[@]+"${rows[@]}"}; do
    IFS='|' read -r a b c d <<<"$r"
    printf '%-7s %-52s %-5s %s\n' "$a" "$b" "$c" "$d"
  done
  if [ "$failed" -eq 0 ]; then echo "test-vkd3d-lavapipe: PASS"; exit 0; fi
  echo "test-vkd3d-lavapipe: FAIL"
  exit 1
fi

# --demo <binary> <seconds>: run inside xvfb-run; the demo is closed with an Escape key press (its own quit key).
if [ "${1:-}" = "--demo" ]; then
  prog=$2 secs=$3
  "$prog" & pid=$!
  sleep "$secs"
  # The first matching window is the demo's; Escape goes to it directly (XSendEvent), no window manager needed.
  if kill -0 "$pid" 2>/dev/null; then
    win=$(xdotool search --name 'Vkd3d' 2>/dev/null | head -1 || true)
    [ -n "$win" ] && xdotool key --window "$win" Escape 2>/dev/null || true
    for _ in $(seq 1 40); do kill -0 "$pid" 2>/dev/null || break; sleep 0.5; done
    if kill -0 "$pid" 2>/dev/null; then echo "DEMO_EXIT hung=1"; kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; exit 1; fi
  fi
  rc=0; wait "$pid" || rc=$?
  echo "DEMO_EXIT exit=$rc"
  exit "$rc"
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: build the (cached) image, then run this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-vkd3d-lavapipe: docker not found" >&2; exit 2; }

# The mirror bench's packages plus vkd3d-proton's native build dependencies (meson, glslang, widl from mingw-w64-tools, the
# xcb headers its demos use) and xdotool to close the demos.
dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
      git meson pkg-config glslang-tools mingw-w64-tools libxcb1-dev libxcb-keysyms1-dev libxcb-util-dev libxcb-icccm4-dev xdotool \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-vkd3d-lavapipe:$sum

host_timeout() {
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
    -h|--help) sed -n '2,40p' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-vkd3d-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-vkd3d-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-vkd3d-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && kill "$watcher" 2>/dev/null || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-vkd3d-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-vkd3d-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_VKD3D_BUILD=$build_dir" -e "WDB_VKD3D_RUN_TIMEOUT=$run_timeout" -e "WDB_VKD3D_SECONDS=$demo_secs" \
  -e "WDB_VKD3D_TAG=$vkd3d_tag" -e "WDB_VKD3D_COMMIT=$vkd3d_commit" \
  -e "WDB_BENCH_EXTRA_ENV=${WDB_BENCH_EXTRA_ENV:-}" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-vkd3d-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
