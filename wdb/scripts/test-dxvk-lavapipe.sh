#!/usr/bin/env bash
# DXVK bench on lavapipe (docs/stage2b/background/dxvk-on-wdb.md): can a Direct3D 11 game, through DXVK, run the layer's
# alternate frame rendering with B executing on ONE device? Builds the layer, DXVK native (Linux .so, SDL2 window system) at two
# pinned releases and tools/dxvk_tri (a small D3D11 program) in a Debian trixie container (native architecture), then runs dxvk_tri under Xvfb:
#   scripts/test-dxvk-lavapipe.sh [--steps 1,2,3,4,5,6,7,8] [--only 4.1,6.2] [--rebuild-image]
#
#   Step 1  build: the layer (build dir as below), DXVK v2.6.2 and v3.1.1 (meson, -j4, cached in <build>/dxvk-<tag>), dxvk_tri
#           against each
#   Step 2  no layer: dxvk_tri passes its own backbuffer readback check (2.1 DXVK 2.6.2, 2.2 DXVK 3.1.1, 2.3 2.6.2 with the
#           STAGING-texture upload path)
#   Step 3  WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 with NO b_exec override, i.e. what the layer decides by itself on one device:
#           3.1 DXVK 2.6.2 -> bda_app=0, b_exec=full; 3.2 the same under WDB_MIRROR_STRICT=1 (nothing stripped); 3.3 DXVK 3.1.1 ->
#           bda_app=1, b_exec=record_only (and the device is created at all: robustness2 visible). Every MIRROR_DROPS entry must be
#           one of the swapchain-only drops that plain mirror mode always has (the swapchain image has no B twin)
#   Step 4  WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 (+ WDB_TEST_MEM=shadow_cached, AFR.md addendum 1), DXVK 2.6.2:
#           AFR_INIT state=on, verify_ok > 0, verify_mismatch=0, every handed-over B frame's AFR_FRAME px0 / pxc equals dxvk_tri's
#           AFR_EXPECT; workloads: plain, 200 draws, STAGING uploads, a mid-frame upload after draws, occlusion queries
#   Step 5  WDB_AFR_EXEC=owner (real AFR: B renders every second frame alone), DXVK 2.6.2: the same pixel checks, frames_b > 0,
#           a_cbs_skipped > 0 (render work really went to one device); workloads: plain, 200 draws, UpdateSubresource constant
#           buffers, STAGING uploads, a mid-frame upload that DXVK hoists out of the frame, occlusion queries (cbs_both > 0), an
#           upload recorded after draws in the same command list (5.7: the non-owner runs the xfer variant, AFR.md 5.3;
#           a_cbs_xfer and b_cbs_xfer > 0)
#   Step 6  known limits, asserted to still fail in the documented way (KNOWN; CHANGED when the behaviour moves, which needs a
#           look): 6.1 with WDB_AFR_XFER=off (Stage 2a) an upload recorded after draws in the same command list is lost on the
#           non-owner (AFR.md "mixed command buffers"; 5.7 is the same case with the xfer variant); 6.2 without the memory token
#           every lavapipe host type is HOST_CACHED (readback class): DXVK writes constant buffers in place (DEFAULT ones updated
#           with UpdateSubresource too: direct map mode), B's stay stale and B frames miss the quad, while Stage 2b P10 copies the
#           STAGING uploads (cached_ranges >= frames; transfer sources only, ruling 27); 6.3 with
#           WDB_TEST_MEM=shadow_cached a D3D11 readback (Map READ of a STAGING texture) returned the shadow's stale bytes; since
#           ruling 60 (REALAPPS U3) that memory is reclassified and merged at completion points: 6.3 now checks that
#           (MIRROR_SHADOW_GPU_READBACK_TOTAL merges > 0) and allows at most 2 readback mismatches (polled completions; not a known limit any more)
#   Step 7  DXVK 3.1.1 under WDB_MODE=afr: AFR_INIT state=off reason=record_only, the program still passes on A
#   Step 8  Stage 2b P10 (CPU-written cached memory reaches B), NO WDB_TEST_MEM, STAGING uploads (Map WRITE + CopySubresourceRegion):
#           what P10 can show with DXVK on lavapipe, where the constant buffers are CPU-written in place (6.2): 8.1 mirror
#           (b_exec=full): MIRROR_MEM_TOTAL cached_ranges >= frames (every frame's STAGING upload range reached B's mapping); 8.2
#           exec=both + verify with the D3D11 readback: right without the token (6.3's failure is the token's); 8.3 exec=owner with
#           the readback (runs, counters; B frames miss the quad as in 6.2); 8.4 WDB_CACHED_SRC=off: cached_src=0, nothing
#           copied. Every run: cached_lost=0. The afr pixel acceptance of P10 is in scripts/test-afr-lavapipe.sh step 14
#
# DXVK sources are fetched inside the container (git, shallow, pinned tags) into <build>/dxvk-src-<tag> on first use: the FIRST run
# needs network access to github.com (and to the Debian mirror for the image); later runs reuse the clones. Every run uses
# LP_NUM_THREADS=2 and dxvk.numCompilerThreads=2 (the machine is shared). Assertions read dxvk_tri's stdout and the layer log.
# Docker rules as in test-mirror-lavapipe.sh: --rm, a hard timeout on every in-container command, a named container killed on
# timeout / interrupt.
# Env: WDB_LAVAPIPE_PLATFORM (the host's own architecture: linux/amd64 on an x86_64 host, linux/arm64 otherwise; a foreign
#      platform runs under QEMU emulation, many times slower, and the two DXVK builds alone can then exceed the default total
#      timeout), WDB_LAVAPIPE_BASE (debian:trixie), WDB_DXVK_BUILD (build-dxvk on arm64, build-dxvk-<arch> otherwise), WDB_LAVAPIPE_TIMEOUT
#      (total seconds, 3600), WDB_SMOKE_STEP_TIMEOUT (seconds per run, 600), WDB_LAVAPIPE_DOCKER_ARGS, WDB_DXVK_FRAMES (30),
#      WDB_DXVK_TAGS ("v2.6.2 v3.1.1": the first is the one without bufferDeviceAddress, the second the current release),
#      WDB_BENCH_EXTRA_ENV ("VAR=val ..." added to every layer run, e.g. WDB_AFR_DEPSYNC_WAIT=gpu).
# Logs land in <build>/dxvk-logs/<label>/ on the host (stdout.txt = dxvk_tri + DXVK's log, layer-*.log).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
case $(uname -m) in x86_64|amd64) native_platform=linux/amd64 ;; *) native_platform=linux/arm64 ;; esac
platform=${WDB_LAVAPIPE_PLATFORM:-$native_platform}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
# The DXVK builds are cached per tag, so a foreign platform gets its own build directory (build-dxvk-amd64, ...).
default_build=build-dxvk; [ "$platform" = linux/arm64 ] || default_build=build-dxvk-${platform#linux/}
build_dir=${WDB_DXVK_BUILD:-$default_build}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-3600}
run_timeout=${WDB_SMOKE_STEP_TIMEOUT:-600}
frames=${WDB_DXVK_FRAMES:-30}
tags=${WDB_DXVK_TAGS:-v2.6.2 v3.1.1}

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  steps="1,2,3,4,5,6,7,8"; only=""
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
      --only) shift; only=$1 ;;
    esac
    shift
  done
  cd /src
  B=/src/$build_dir
  logs=$B/dxvk-logs
  export HOME=/root
  read -r -a tag_list <<<"$tags"
  old=${tag_list[0]}; new=${tag_list[1]:-${tag_list[0]}}
  failed=0
  declare -A step_result
  rows=()
  sub_ok=1; sub_note=""; sub_known=0

  say() { printf '\n== %s\n' "$*"; }
  bad() { printf 'FAIL: %s\n' "$*"; failed=1; step_ok=0; sub_ok=0; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }

  run_step() {
    local n=$1 title=$2 fn=$3
    case ",$steps," in *",$n,"*) ;; *) return 0 ;; esac
    say "STEP $n: $title"
    step_ok=1
    local row=${#rows[@]}
    rows+=("")
    "$fn" || step_ok=0
    if [ "$step_ok" -eq 1 ]; then step_result[$n]="PASS"; else step_result[$n]="FAIL"; failed=1; fi
    rows[$row]="$n|${step_result[$n]}|$title|"
  }
  # run_sub <id> <title> <fn> [args...]. A function may set sub_note, and sub_known=1 for a known-limit check (its row reads
  # KNOWN when it failed the documented way and CHANGED, a failure, when it did not).
  run_sub() {
    local id=$1 title=$2; shift 2
    if [ -n "$only" ]; then case ",$only," in *",$id,"*) ;; *) return 0 ;; esac; fi
    say "$id: $title"
    sub_ok=1; sub_note=""; sub_known=0
    "$@" || sub_ok=0
    local res=PASS
    [ "$sub_ok" -eq 1 ] || { res=FAIL; failed=1; step_ok=0; }
    [ "$sub_known" -eq 1 ] && { [ "$sub_ok" -eq 1 ] && res=KNOWN || res=CHANGED; }
    rows+=("  $id|$res|$title|$sub_note")
  }

  # ---- build ---------------------------------------------------------------------------------------------------
  build_layer() {
    say "layer: configure + build ($build_dir)"
    to 1500 cmake -S . -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release >/tmp/cmake.log 2>&1 || { tail -30 /tmp/cmake.log; bad "cmake configure failed"; return 1; }
    to 3000 cmake --build "$B" --target layer -- -j4 >/tmp/build.log 2>&1 || { grep -E 'error|FAILED' -B2 -A6 /tmp/build.log | head -60; bad "layer build failed"; return 1; }
    [ -f "$B/libVkLayer_wdb_afr.so" ] || { bad "the layer was not built"; return 1; }
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
  }
  # build_dxvk <tag>: shallow clone (with submodules) and meson build, both cached under $B.
  build_dxvk() {
    local tag=$1 src=$B/dxvk-src-$1 pre=$B/dxvk-$1
    if [ -f "$pre/.built" ]; then echo "DXVK $tag: cached in $pre"; return 0; fi
    if [ ! -d "$src/.git" ]; then
      rm -rf "$src"
      say "DXVK $tag: git clone (shallow, submodules)"
      to 900 git -c advice.detachedHead=false clone -q --depth 1 --branch "$tag" --recurse-submodules --shallow-submodules \
        https://github.com/doitsujin/dxvk "$src" || { bad "DXVK $tag: clone failed (network?)"; return 1; }
    fi
    say "DXVK $tag: meson + ninja -j4"
    rm -rf "$B/dxvk-meson-$tag" "$pre"
    to 900 meson setup "$B/dxvk-meson-$tag" "$src" --buildtype release --prefix "$pre" --libdir lib -Dnative_sdl2=enabled -Dnative_glfw=disabled \
      -Dnative_sdl3=disabled -Denable_d3d8=false >"$B/dxvk-meson-$tag.log" 2>&1 || { tail -30 "$B/dxvk-meson-$tag.log"; bad "DXVK $tag: meson setup failed"; return 1; }
    to 3000 ninja -C "$B/dxvk-meson-$tag" -j4 >>"$B/dxvk-meson-$tag.log" 2>&1 || { grep -E 'error|FAILED' -A5 "$B/dxvk-meson-$tag.log" | head -40; bad "DXVK $tag: build failed"; return 1; }
    to 300 ninja -C "$B/dxvk-meson-$tag" install >/dev/null 2>&1 || { bad "DXVK $tag: install failed"; return 1; }
    rm -rf "$B/dxvk-meson-$tag"
    touch "$pre/.built"
  }
  build_tri() {  # <tag>
    local pre=$B/dxvk-$1
    to 600 g++ -std=c++17 -O1 -Wall -o "$B/dxvk_tri-$1" tools/dxvk_tri/dxvk_tri.cpp -Itools/dxvk_tri -I"$pre/include/dxvk" \
      $(pkg-config --cflags sdl2) -L"$pre/lib" -ldxvk_d3d11 -ldxvk_dxgi $(pkg-config --libs sdl2) || { bad "dxvk_tri ($1) did not compile"; return 1; }
  }
  step1() { run_sub 1.1 "layer, DXVK ${tag_list[*]}, dxvk_tri" step1_body; }
  step1_body() {
    build_layer || return 1
    local t
    for t in "${tag_list[@]}"; do build_dxvk "$t" || return 1; build_tri "$t" || return 1; done
    sub_note="DXVK ${tag_list[*]} in $build_dir"
  }

  # ---- one run -------------------------------------------------------------------------------------------------
  # tri <label> <tag> [ENV=VAL...] -- [dxvk_tri args]: dxvk_tri in a window under Xvfb; sets tri_rc. Logs in $logs/<label>/.
  tri() {
    local label=$1 tag=$2; shift 2
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local dir=$logs/$label; rm -rf "$dir"; mkdir -p "$dir"
    tri_rc=0
    say "$label: DXVK $tag ${envs[*]} dxvk_tri --frames $frames $*"
    to "$run_timeout" env -i "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LP_NUM_THREADS=2 "LD_LIBRARY_PATH=$B/dxvk-$tag/lib" \
      DXVK_LOG_PATH=none DXVK_LOG_LEVEL=info "DXVK_CONFIG=dxvk.numCompilerThreads = 2" DXVK_WSI_DRIVER=SDL2 WDB_LOG_DIR="$dir" "${envs[@]}" ${bench_extra[@]+"${bench_extra[@]}"} \
      xvfb-run -a -s "-screen 0 1280x720x24" "$B/dxvk_tri-$tag" --frames "$frames" "$@" >"$dir/stdout.txt" 2>&1 || tri_rc=$?
    grep -E '^DXVK_TRI (config|result)' "$dir/stdout.txt" | cut -c1-300 || true
    grep -hE 'MIRROR_ASSERT|MIRROR_LEAK|AFR_OFF' "$dir"/layer-*.log 2>/dev/null | cut -c1-240 | sort | uniq -c | head -5 || true
  }
  layer_log() { ls "$logs/$1"/layer-*.log 2>/dev/null | head -1 || true; }
  last_line() { local f; f=$(layer_log "$1"); [ -n "$f" ] && grep "$2 " "$f" | tail -1 || true; }
  assert_pass() {  # <label>: dxvk_tri exited 0 and printed result=pass
    [ "$tri_rc" -eq 0 ] || bad "$1: dxvk_tri exited $tri_rc"
    grep -q '^DXVK_TRI result=pass ' "$logs/$1/stdout.txt" || bad "$1: $(grep -E '^DXVK_TRI result' "$logs/$1/stdout.txt" || echo 'no DXVK_TRI result line')"
  }
  # assert_device <label> <bda_app 0|1> <b_exec>: the layer's own decision (MIRROR_DEVICE_CREATE / MIRROR_TOPOLOGY / final MIRROR_STATS).
  assert_device() {
    local label=$1 f dc tp ms
    f=$(layer_log "$label"); [ -n "$f" ] || { bad "$label: no layer log"; return; }
    dc=$(grep 'MIRROR_DEVICE_CREATE ' "$f" | head -1 || true); tp=$(grep 'MIRROR_TOPOLOGY ' "$f" | head -1 || true); ms=$(last_line "$label" MIRROR_STATS)
    [ "$(field "$dc" bda_app)" = "$2" ] || bad "$label: bda_app=$(field "$dc" bda_app), expected $2"
    [ "$(field "$tp" b_exec)" = "$3" ] || bad "$label: MIRROR_TOPOLOGY b_exec=$(field "$tp" b_exec), expected $3"
    [ "$(field "$tp" b_exec_forced)" = auto ] || bad "$label: b_exec_forced=$(field "$tp" b_exec_forced), expected auto"
    [ "$(field "$ms" b_state)" = healthy ] || bad "$label: final b_state=$(field "$ms" b_state)"
    [ "$(field "$ms" b_calls_after_degrade)" = 0 ] || bad "$label: b_calls_after_degrade=$(field "$ms" b_calls_after_degrade)"
    if grep -q 'MIRROR_LEAK ' "$f"; then bad "$label: MIRROR_LEAK"; fi
    sub_note="topology=$(field "$tp" topology) bda_app=$(field "$dc" bda_app) b_exec=$(field "$tp" b_exec) exts_app=$(field "$dc" exts_app)"
  }
  # assert_drops <label>: every MIRROR_DROPS pair is a swapchain-only drop (plain mirror: the swapchain image has no B twin).
  assert_drops() {
    local d p
    d=$(last_line "$1" MIRROR_DROPS)
    [ -n "$d" ] || return 0
    for p in $(printf '%s\n' "$d" | grep -oE '[A-Za-z0-9]+:[a-z_AB]+=[0-9]+'); do
      case ${p%%=*} in
        vkCreateImageView:missing_on_B|vkCmdBeginRendering:missing_on_B|vkCmdPipelineBarrier2:missing_on_B|vkCmdDraw:scope_suppressed|vkCmdEndRendering:scope_suppressed) ;;
        *) bad "$1: unexpected drop $p" ;;
      esac
    done
  }
  # assert_afr <label> <exec both|owner> <px: ok|bad>: AFR on, frames on both devices, the handover / verify counters, pixels.
  assert_afr() {
    local label=$1 exec=$2 want_px=$3 f init st res chk bd
    f=$(layer_log "$label"); [ -n "$f" ] || { bad "$label: no layer log"; return; }
    init=$(grep 'AFR_INIT ' "$f" | head -1 || true); st=$(last_line "$label" AFR_STATS)
    [ "$(field "$init" state)" = on ] || bad "$label: AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason)"
    [ "$(field "$st" state)" = on ] || bad "$label: final AFR_STATS state=$(field "$st" state) off_reason=$(field "$st" off_reason)"
    [ "$(field "$st" frames)" = "$frames" ] || bad "$label: frames=$(field "$st" frames), expected $frames"
    [ "${frames_b_min:-1}" -le "$(field "$st" frames_b)" ] || bad "$label: frames_b=$(field "$st" frames_b)"
    [ "$(field "$st" handover_fail)" = 0 ] || bad "$label: handover_fail=$(field "$st" handover_fail)"
    [ "$(field "$st" cbs_b_incomplete)" = 0 ] || bad "$label: cbs_b_incomplete=$(field "$st" cbs_b_incomplete)"
    if [ "$exec" = both ]; then
      [ "$(field "$st" verify_ok)" -gt 0 ] || bad "$label: verify_ok=$(field "$st" verify_ok)"
      [ "$(field "$st" verify_mismatch)" = 0 ] || bad "$label: verify_mismatch=$(field "$st" verify_mismatch)"
    else
      [ "$(field "$st" a_cbs_skipped)" -gt 0 ] || bad "$label: a_cbs_skipped=0: no render work went to B alone"
    fi
    res=$(px_check "$logs/$label/stdout.txt" "$f")
    chk=$(printf '%s\n' "$res" | grep -oE 'checked=[0-9]+' | cut -d= -f2 || true); bd=$(printf '%s\n' "$res" | grep -oE 'bad=[0-9]+' | cut -d= -f2 || true)
    printf '%s\n' "$res" | grep -v '^checked=' | head -4 || true
    [ "${chk:-0}" -gt 0 ] || bad "$label: no AFR_FRAME owner=b line was checked"
    if [ "$want_px" = ok ]; then [ "${bd:-1}" -eq 0 ] || bad "$label: $bd of $chk B frames differ from AFR_EXPECT"; fi
    px_bad=${bd:-0}
    sub_note="frames_a=$(field "$st" frames_a) frames_b=$(field "$st" frames_b) handovers=$(field "$st" handovers) cbs_both=$(field "$st" cbs_both) a_cbs_skipped=$(field "$st" a_cbs_skipped) verify_ok=$(field "$st" verify_ok) px_checked=$chk px_bad=$bd"
  }
  # px_check <dxvk_tri stdout> <layer log>: every "AFR_FRAME ... owner=b" against AFR_EXPECT of the same frame. dxvk_tri prints
  # R8G8B8A8 memory order; the swapchain is B8G8R8A8 and the layer may print a little-endian word: all four spellings match.
  px_check() {
    awk '
      function rev(h) { return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
      function bgra(h) { return substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) substr(h, 7, 2) }
      function norm(h) { h = tolower(h); sub(/^0x/, "", h); return h }
      function kv(line, key,   i, n, a) { n = split(line, a, " "); for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key) + 2); return "" }
      function same(got, want) { got = norm(got); return got == want || got == rev(want) || got == bgra(want) || got == rev(bgra(want)) }
      FNR == NR { if ($0 ~ /^AFR_EXPECT /) { f = kv($0, "frame") + 0; e0[f] = norm(kv($0, "px0")); ec[f] = norm(kv($0, "pxc")) } next }
      /AFR_FRAME / && kv($0, "owner") == "b" {
        f = kv($0, "frame") + 0; checked++
        if (!(f in e0)) { bad++; if (shown++ < 4) print "  px: frame " f ": no AFR_EXPECT"; next }
        why = ""
        if (!same(kv($0, "px0"), e0[f])) why = " px0=" kv($0, "px0") " want " e0[f]
        if (!same(kv($0, "pxc"), ec[f])) why = why " pxc=" kv($0, "pxc") " want " ec[f]
        if (why != "") { bad++; if (shown++ < 4) print "  px: frame " f ":" why }
      }
      END { printf "checked=%d bad=%d\n", checked, bad }' "$1" "$2"
  }

  # WDB_BENCH_EXTRA_ENV="VAR=val ...": added to every layer run (e.g. WDB_AFR_DEPSYNC_WAIT=gpu: ruling 57's one run with the overlapped copy)
  read -r -a bench_extra <<<"${WDB_BENCH_EXTRA_ENV:-}"
  [ ${#bench_extra[@]} -gt 0 ] && echo "test-dxvk-lavapipe: every run with ${bench_extra[*]}"
  m_env=(WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1)
  a_env=(WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_MEM=shadow_cached WDB_LOG_LEVEL=debug)

  # ---- steps ---------------------------------------------------------------------------------------------------
  step2() {
    run_sub 2.1 "no layer, DXVK $old, readback self-check" plain plain-old "$old" --readback
    run_sub 2.2 "no layer, DXVK $new, readback self-check" plain plain-new "$new" --readback
    run_sub 2.3 "no layer, DXVK $old, STAGING uploads + readback" plain plain-staging "$old" --staging --readback
  }
  plain() {  # <label> <tag> [args]
    local label=$1 t=$2; shift 2
    tri "$label" "$t" -- "$@"
    assert_pass "$label"
    sub_note=$(grep -oE 'fps=[0-9.]+' "$logs/$label/stdout.txt" | head -1 || true)
  }

  step3() {
    run_sub 3.1 "mirror, DXVK $old: the layer picks b_exec=full itself" mirror_case mirror-old "$old" 0 full
    run_sub 3.2 "mirror + WDB_MIRROR_STRICT=1, DXVK $old" mirror_case mirror-strict "$old" 0 full WDB_MIRROR_STRICT=1
    run_sub 3.3 "mirror, DXVK $new: bufferDeviceAddress -> record_only" mirror_case mirror-new "$new" 1 record_only
  }
  mirror_case() {  # <label> <tag> <bda_app> <b_exec> [ENV...]
    local label=$1 tag=$2 bda=$3 bx=$4; shift 4
    tri "$label" "$tag" "${m_env[@]}" "$@" --
    assert_pass "$label"
    assert_device "$label" "$bda" "$bx"
    assert_drops "$label"
    local ms; ms=$(last_line "$label" MIRROR_STATS)
    [ "$(field "$ms" pnext_stripped)" = 0 ] || bad "$label: pnext_stripped=$(field "$ms" pnext_stripped)"
    [ "$(field "$ms" drop_pnext_strict)" = 0 ] || bad "$label: drop_pnext_strict=$(field "$ms" drop_pnext_strict)"
    # DXVK's own list of enabled device extensions ("Enabled device extensions:" in 2.x, "Enabled extensions:" in 3.x).
    local n; n=$(awk '/info:  Enabled (device )?extensions:/ { on = 1; next } on && /^info:    VK_/ { c++; next } on { on = 0 } END { print c + 0 }' "$logs/$label/stdout.txt")
    sub_note="$sub_note dxvk_exts_enabled=$n"
  }

  step4() {
    run_sub 4.1 "afr both+verify: plain" afr_case both-plain both ok --
    run_sub 4.2 "afr both+verify: 200 draws" afr_case both-draws both ok -- --draws 200
    run_sub 4.3 "afr both+verify: STAGING uploads" afr_case both-staging both ok -- --staging
    run_sub 4.4 "afr both+verify: upload after draws" afr_case both-late both ok -- --late-upload 4 --draws 10
    run_sub 4.5 "afr both+verify: occlusion queries" afr_case both-query both ok -- --query
  }
  afr_case() {  # <label> <both|owner> <ok|bad> [ENV...] -- [args]
    local label=$1 exec=$2 px=$3; shift 3
    local envs=(); while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done; shift
    local ex=(WDB_AFR_EXEC="$exec"); [ "$exec" = both ] && ex+=(WDB_AFR_VERIFY=1)
    tri "$label" "$old" "${a_env[@]}" "${ex[@]}" "${envs[@]}" -- "$@"
    assert_pass "$label"
    assert_afr "$label" "$exec" "$px"
  }

  step5() {
    run_sub 5.1 "afr owner: plain" afr_case owner-plain owner ok --
    run_sub 5.2 "afr owner: 200 draws" afr_case owner-draws owner ok -- --draws 200
    run_sub 5.3 "afr owner: UpdateSubresource constant buffers" afr_case owner-cbupdate owner ok -- --cb update --draws 50
    run_sub 5.4 "afr owner: STAGING uploads" afr_case owner-staging owner ok -- --staging --draws 10
    run_sub 5.5 "afr owner: upload DXVK hoists out of the frame" afr_case owner-hoisted owner ok -- --late-upload 4
    run_sub 5.6 "afr owner: occlusion queries (forced onto both)" owner_query
    run_sub 5.7 "afr owner: upload after draws in one command list (xfer variant)" owner_mixed
  }
  owner_mixed() {
    afr_case owner-mixed owner ok -- --late-upload 4 --draws 10
    local st; st=$(last_line owner-mixed AFR_STATS)
    [ "$(field "$st" xfer)" = on ] || bad "owner-mixed: xfer=$(field "$st" xfer), expected on"
    [ "$(field "$st" a_cbs_xfer)" -gt 0 ] && [ "$(field "$st" b_cbs_xfer)" -gt 0 ] \
      || bad "owner-mixed: a_cbs_xfer=$(field "$st" a_cbs_xfer) b_cbs_xfer=$(field "$st" b_cbs_xfer): the non-owner never ran an xfer variant"
    sub_note="$sub_note a_cbs_xfer=$(field "$st" a_cbs_xfer) b_cbs_xfer=$(field "$st" b_cbs_xfer)"
  }
  owner_query() {
    afr_case owner-query owner ok -- --query
    local st; st=$(last_line owner-query AFR_STATS)
    [ "$(field "$st" cbs_both)" -gt 0 ] || bad "owner-query: cbs_both=0 with a query in every frame"
  }

  step6() {
    run_sub 6.1 "known: WDB_AFR_XFER=off: upload after draws in one command list is lost on the non-owner" known_mixed
    run_sub 6.2 "known: no memory token: constant buffers written in place, stale on B" known_notoken
    run_sub 6.3 "WDB_TEST_MEM=shadow_cached D3D11 readbacks: since ruling 60 (U3) merged at completion points (mismatches counted)" known_readback
  }
  known_mixed() {
    sub_known=1
    tri known-mixed "$old" "${a_env[@]}" WDB_AFR_EXEC=owner WDB_AFR_XFER=off -- --late-upload 4 --draws 10
    assert_pass known-mixed
    assert_afr known-mixed owner bad
    [ "$px_bad" -gt 0 ] || bad "known-mixed: every B frame is right: the mixed-command-buffer limit no longer shows with WDB_AFR_XFER=off (update the doc)"
  }
  known_notoken() {
    sub_known=1
    tri known-notoken "$old" WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug WDB_AFR_EXEC=owner -- --staging --cb update
    assert_pass known-notoken
    assert_afr known-notoken owner bad
    [ "$px_bad" -gt 0 ] || bad "known-notoken: B frames are right without the token (update the doc)"
    # Stage 2b P10 did copy the STAGING uploads (the limit left is the constant buffers written in place)
    local tot; tot=$(last_line known-notoken MIRROR_MEM_TOTAL)
    [ "$(field "$tot" cached_ranges)" -ge "$frames" ] || bad "known-notoken: cached_ranges=$(field "$tot" cached_ranges), expected >= $frames (P10)"
    sub_note="$sub_note cached_ranges=$(field "$tot" cached_ranges)"
  }
  # Since DECISIONS ruling 60 (REALAPPS U3) the GPU-written STAGING memory that shadow_cached shadows is reclassified
  # (MIRROR_SHADOW_GPU_READBACK) and merged from A at every completion point, so the readback is right in most frames: no longer a
  # known limit. Judged: the reclassification is active, merges were made, and at most 2 of the frames' readbacks are wrong (review
  # F5). Not 0: a completion the program only polls (vkGetSemaphoreCounterValue, not a wait or status call the layer sees) is not a
  # merge point (1 mismatch in one of two runs on 2026-11-19). A wrong merge (wrong range, device or time) is wrong in every frame.
  known_readback() {
    tri known-readback "$old" "${a_env[@]}" WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 -- --readback
    local mm tot; mm=$(grep -oE 'readback_mismatches=[0-9]+' "$logs/known-readback/stdout.txt" | cut -d= -f2 || true)
    tot=$(cat "$logs/known-readback"/layer-*.log 2>/dev/null | grep -oE 'MIRROR_SHADOW_GPU_READBACK_TOTAL .*' | tail -1 || true)
    sub_note="readback_mismatches=${mm:-?} $(printf '%s' "$tot" | grep -oE '(allocs|merges)=[0-9]+' | tr '\n' ' ')"
    [ -n "$tot" ] || bad "known-readback: no MIRROR_SHADOW_GPU_READBACK_TOTAL (the reclassification of the GPU-written STAGING memory did not happen)"
    [ "$(printf '%s' "$tot" | grep -oE 'merges=[0-9]+' | cut -d= -f2)" -gt 0 ] 2>/dev/null || bad "known-readback: no merge at a completion point ($tot)"
    [ -n "$mm" ] && [ "$mm" -le 2 ] || bad "known-readback: readback_mismatches=${mm:-missing} (at most 2 of $frames allowed: polled completions)"
  }

  # ---- Stage 2b P10 ----------------------------------------------------------------------------------------------------
  # On lavapipe DXVK's constant buffers are CPU-written in place (DEFAULT and DYNAMIC buffers ask for HOST_VISIBLE | HOST_COHERENT,
  # direct map mode; lavapipe's only such type is HOST_CACHED, readback class), which P10 does not cover (ruling 27): without
  # the token every B frame misses the quad (6.2), so the afr pixel checks cannot be the acceptance here. Step 8 checks what
  # P10 does with DXVK: the STAGING upload ranges reach B's mapping (counters), and the token-free D3D11 readback is right.
  step8() {
    run_sub 8.1 "mirror, no token: STAGING upload ranges copied to B" p10_mirror
    run_sub 8.2 "afr both+verify, no token: D3D11 readback is right" p10_readback p10-rb-both both
    run_sub 8.3 "afr owner, no token: readback run, ranges copied" p10_readback p10-rb-owner owner
    run_sub 8.4 "WDB_CACHED_SRC=off: nothing copied" p10_off
  }
  p0_env=(WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_LOG_LEVEL=debug)
  # cached_check <label> <min cached_ranges|0>: MIRROR_MEM_INIT cached_src=1 and MIRROR_MEM_TOTAL figures (min 0: cached_src=0,
  # nothing copied); never a lost range.
  cached_check() {
    local label=$1 min=$2 f ini tot
    f=$(layer_log "$label"); [ -n "$f" ] || { bad "$label: no layer log"; return; }
    ini=$(grep 'MIRROR_MEM_INIT ' "$f" | head -1 || true); tot=$(last_line "$label" MIRROR_MEM_TOTAL)
    if [ "$min" -gt 0 ]; then
      [ "$(field "$ini" cached_src)" = 1 ] || bad "$label: MIRROR_MEM_INIT cached_src=$(field "$ini" cached_src)"
      [ "$(field "$tot" cached_ranges)" -ge "$min" ] || bad "$label: cached_ranges=$(field "$tot" cached_ranges), expected >= $min"
    else
      [ "$(field "$ini" cached_src)" = 0 ] || bad "$label: MIRROR_MEM_INIT cached_src=$(field "$ini" cached_src), expected 0"
      [ "$(field "$tot" cached_ranges)" = 0 ] || bad "$label: cached_ranges=$(field "$tot" cached_ranges), expected 0"
    fi
    [ "$(field "$tot" cached_lost)" = 0 ] || bad "$label: cached_lost=$(field "$tot" cached_lost)"
    sub_note="$sub_note cached_cbs=$(field "$tot" cached_cbs) cached_ranges=$(field "$tot" cached_ranges) cached_bytes=$(field "$tot" cached_bytes) cached_overflows=$(field "$tot" cached_overflows)"
  }
  p10_mirror() {
    tri p10-mirror "$old" "${m_env[@]}" WDB_LOG_LEVEL=debug -- --staging --cb update --draws 10
    assert_pass p10-mirror
    assert_device p10-mirror 0 full
    cached_check p10-mirror "$frames"
  }
  # p10_readback <label> <both|owner>: dxvk_tri's own check of a Map READ of a STAGING copy of the backbuffer, without the token
  # (6.3 is the token's failure). The readback of a B-owned frame under exec=owner reads B's backbuffer, which misses the quad
  # (6.2), so there the readback is wrong by design: only exec=both is asserted right; owner asserts the run and the counters.
  p10_readback() {
    local label=$1 exec=$2 f init mm
    local ex=(WDB_AFR_EXEC="$exec"); [ "$exec" = both ] && ex+=(WDB_AFR_VERIFY=1)
    tri "$label" "$old" "${p0_env[@]}" "${ex[@]}" -- --staging --cb update --readback
    [ "$tri_rc" -eq 0 ] || [ "$exec" = owner ] || bad "$label: dxvk_tri exited $tri_rc"
    f=$(layer_log "$label"); init=$(grep 'AFR_INIT ' "$f" 2>/dev/null | head -1 || true)
    [ "$(field "$init" state)" = on ] || bad "$label: AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason)"
    mm=$(grep -oE 'readback_mismatches=[0-9]+' "$logs/$label/stdout.txt" | cut -d= -f2 || true)
    if [ "$exec" = both ]; then [ "${mm:-1}" = 0 ] || bad "$label: readback_mismatches=${mm:-?}"; fi
    sub_note="readback_mismatches=${mm:-?}"
    cached_check "$label" "$frames"
  }
  p10_off() {
    tri p10-off "$old" "${m_env[@]}" WDB_LOG_LEVEL=debug WDB_CACHED_SRC=off -- --staging --cb update --draws 10
    assert_pass p10-off
    cached_check p10-off 0
  }

  step7() { run_sub 7.1 "afr, DXVK $new: AFR off, reason record_only" afr_new; }
  afr_new() {
    tri afr-new "$new" "${a_env[@]}" WDB_AFR_EXEC=owner --
    assert_pass afr-new
    local init; init=$(grep -h 'AFR_INIT ' "$(layer_log afr-new)" 2>/dev/null | head -1 || true)
    [ "$(field "$init" state)" = off ] && [ "$(field "$init" reason)" = record_only ] || bad "afr-new: AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason)"
    sub_note="AFR_INIT state=$(field "$init" state) reason=$(field "$init" reason)"
  }

  mkdir -p "$logs"
  rm -rf "${logs:?}"/* 2>/dev/null || true
  step_ok=1
  run_step 1 "build" step1
  [ "${step_result[1]:-PASS}" = PASS ] || { echo "BUILD FAILED"; exit 1; }
  run_step 2 "dxvk_tri without the layer" step2
  run_step 3 "mirror: what the layer decides on one device" step3
  run_step 4 "afr exec=both + verify (DXVK $old)" step4
  run_step 5 "afr exec=owner (DXVK $old)" step5
  run_step 6 "known limits (expected to fail)" step6
  run_step 7 "afr with DXVK $new" step7
  run_step 8 "Stage 2b P10: CPU-written cached memory reaches B, no memory token (DXVK $old)" step8

  say "summary"
  printf '%-6s %-7s %-62s %s\n' STEP RESULT CHECK DETAIL
  for local_row in "${rows[@]}"; do
    IFS='|' read -r r_id r_res r_title r_note <<<"$local_row"
    printf '%-6s %-7s %-62s %s\n' "$r_id" "$r_res" "$r_title" "$r_note"
  done
  if [ "$failed" -eq 0 ]; then echo "test-dxvk-lavapipe: PASS"; exit 0; fi
  echo "test-dxvk-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: build the (cached) image, then run this script inside the container.
command -v docker >/dev/null 2>&1 || { echo "test-dxvk-lavapipe: docker not found" >&2; exit 2; }

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 vulkan-tools xvfb xauth libxcb1 ca-certificates \\
      meson pkg-config glslang-tools libsdl2-dev git \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-dxvk-lavapipe:$sum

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
  echo "test-dxvk-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-dxvk-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-dxvk-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && { pkill -P "$watcher" 2>/dev/null; kill "$watcher" 2>/dev/null; } || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-dxvk-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-dxvk-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_DXVK_BUILD=$build_dir" -e "WDB_SMOKE_STEP_TIMEOUT=$run_timeout" -e "WDB_DXVK_FRAMES=$frames" -e "WDB_DXVK_TAGS=$tags" \
  -e "WDB_BENCH_EXTRA_ENV=${WDB_BENCH_EXTRA_ENV:-}" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-dxvk-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
