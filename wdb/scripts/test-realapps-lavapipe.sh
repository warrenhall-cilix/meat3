#!/usr/bin/env bash
# Real programs through the layer on lavapipe (docs/REALAPPS.md): third-party open-source Vulkan programs, fetched at pinned
# commits and built inside the bench image, run without the layer, in mirror mode and in alternate frame rendering on the
# two-device software ICD (tests/twin_icd: two lavapipe devices, so device B really executes):
#   scripts/test-realapps-lavapipe.sh [--steps 1,2,3,4,5,6] [--only <program>[,<program>...]] [--keep] [--rebuild-image]
#
#   Step 1  build: the layer and the twin ICD (build dir as below); fetch + build Sascha Willems' Vulkan examples (MIT) at a
#           pinned commit with its glm and asset submodules at pinned commits, vkmark (LGPL-2.1) at a pinned commit, and download
#           the Godot editor binary (MIT) at a pinned release with its SHA-512 plus one official demo project (godot-demo-projects,
#           MIT, pinned commit), imported once headless. Nothing third-party is kept in the repository: everything lands in
#           <build>/thirdparty and is deleted at the end unless --keep is given
#   Step 2  Sascha Willems' examples, each in benchmark mode (-b -bw 0 -bfs <frames>, -w 640 -h 360) under Xvfb, per example:
#             ref    no layer (the reference: it must reach the frame count and exit 0; one that does not is EXCLUDED and listed)
#             mirror WDB_MODE=mirror
#             both   WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_VERIFY_TOL=0 (every frame on both devices, every
#                    frame handed over from B compared bit for bit with A's own)
#             owner  WDB_MODE=afr WDB_AFR_EXEC=owner (the defaults: WDB_AFR_DEPSYNC=auto) WDB_AFR_AUDIT=10 WDB_AFR_REPORT=1
#             both-dl, owner-dl  both and owner with WDBTWIN_DEVLOCAL=1 and without shadow_cached: the twin ICD shows a
#                    discrete card's memory types (device-local only, upload, readback; lavapipe's own types are all
#                    HOST_CACHED, which the layer treats as read back by the CPU, so every command buffer writing a buffer would
#                    run on both devices); owner-dl's AFR_STATS cbs_both / b_cbs_skipped show which work runs on the owner only,
#                    as it would on the card
#           Programs that need an extension the layer hides (ray tracing, descriptor buffers, shader objects, ...) are run as
#           "hidden" probes: they must end the same way with the layer as without it (no crash, no hang)
#   Step 3  the Khronos validation layer (VK_INSTANCE_LAYERS, above the layer, as test-afr-lavapipe.sh 5.8) on a subset: ref,
#           mirror and both; a VUID the layer runs print and the reference run does not is counted (vvl_new=)
#   Step 4  vkmark, every scene of its default list for WDB_REALAPPS_VKMARK_S (2) seconds each, the same six cases
#   Step 5  Godot 4 (Forward+ on Vulkan), one demo project for <frames> frames, the same six cases
#   Step 6  the summary table (program x case) and the triage list; also written to <build>/realapps-logs/RESULTS.txt
#
# Every layer case except the -dl ones: WDB_TEST_MEM=shadow_cached (lavapipe's only host-visible type is HOST_CACHED; on a real card the per-frame
# uniform uploads land in write-combined or ReBAR memory, which the layer shadows: the AFR bench's setting, docs/AFR.md
# addendum 1). A layer case PASSes when: the exit status equals the reference's, no timeout, the final MIRROR_STATS present
# with b_state=healthy, no MIRROR_B_DEGRADED, no MIRROR_LEAK, no ERROR line in the layer log; under afr also AFR_INIT state=on, no
# AFR_OFF, the final AFR_STATS present with frames > 0, handover_fail=0; both: verify_ok > 0 and verify_mismatch=0; owner:
# AFR_AUDIT_STATS mismatch=0 with no AFR_AUDIT_FAIL (since ruling 60 the audit compares the written storage buffers too; the
# owner notes show audit_bufs=<compared>/<different> and AFR_BUFW's render=, owner_only=, bufw_both=, bufw_only=). A case that turns AFR off for a reason the docs name as a limit
# (record_only: the program enables bufferDeviceAddress, which a pair without address replay cannot execute on B) is KNOWN,
# not FAIL, when the program still ends as the reference did.
#
# The bench needs the network on its first run (GitHub, godotengine's release download, the Debian mirror for the image) and
# about 2.5 GB of disk in the build directory while it runs; it is not part of the standard loop list. Docker rules as in
# test-dxvk-lavapipe.sh: --rm, a hard timeout on every in-container command, a named container killed on timeout / interrupt.
# Env: WDB_LAVAPIPE_PLATFORM (the host's own architecture), WDB_LAVAPIPE_BASE (debian:trixie), WDB_REALAPPS_BUILD
#      (build-realapps), WDB_LAVAPIPE_TIMEOUT (total seconds, 14400), WDB_REALAPPS_RUN_TIMEOUT (seconds per run, 420),
#      WDB_REALAPPS_FRAMES (60), WDB_REALAPPS_JOBS (parallel runs, 3), WDB_REALAPPS_EXAMPLES (override the example list),
#      WDB_REALAPPS_VKMARK_S (seconds per vkmark scene, 2),
#      WDB_LAVAPIPE_DOCKER_ARGS.
# Logs land in <build>/realapps-logs/<program>/<case>/ (stdout.txt, rc, layer-*.log).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
case $(uname -m) in x86_64|amd64) native_platform=linux/amd64 ;; *) native_platform=linux/arm64 ;; esac
platform=${WDB_LAVAPIPE_PLATFORM:-$native_platform}
base=${WDB_LAVAPIPE_BASE:-debian:trixie}
build_dir=${WDB_REALAPPS_BUILD:-build-realapps}
total_timeout=${WDB_LAVAPIPE_TIMEOUT:-14400}
run_timeout=${WDB_REALAPPS_RUN_TIMEOUT:-420}
frames=${WDB_REALAPPS_FRAMES:-60}
jobs=${WDB_REALAPPS_JOBS:-3}

# ---- pinned third-party sources (commit ids / release checksums) ----------------------------------------------------
SASCHA_URL=https://github.com/SaschaWillems/Vulkan
SASCHA_COMMIT=6e1cc299c22eaf2b1771944b3adb7b8258f84ff9      # 2026-10-25
SASCHA_GLM_URL=https://github.com/g-truc/glm
SASCHA_GLM_COMMIT=1ad55c5016339b83b7eec98c31007e0aee57d2bf  # the submodule commit of SASCHA_COMMIT
SASCHA_ASSETS_URL=https://github.com/SaschaWillems/Vulkan-Assets
SASCHA_ASSETS_COMMIT=a27c0e584434d59b7c7a714e9180eefca6f0ec4b  # the submodule commit of SASCHA_COMMIT (about 500 MB)
VKMARK_URL=https://github.com/vkmark/vkmark
VKMARK_COMMIT=83a128d65b1adddfacb4fa2e555a7e90817a7266      # 2025-09-08
GODOT_TAG=4.7.2-stable
GODOT_DEMOS_URL=https://github.com/godotengine/godot-demo-projects
GODOT_DEMOS_COMMIT=b761b4cd5718a7118f2c95eb55f181d0a5f004f1  # 2026-10-08
GODOT_DEMO=3d/platformer
# SHA-512 of the release zips, from the release's own SHA512-SUMS.txt
GODOT_SHA512_arm64=dd59918da086bd49bde2f5450b5e567ff8650cbde9abbd7b8f4ca1197ff8c609baa38834666d032deafb47099078d7822279e2a0e06e5665745468f26533e7e2
GODOT_SHA512_x86_64=9aa00f7a605200940bce3027a567b782f49bd8e940dd06ae9e987bd65aee1b1467edd56ed84fcdcbdd44354bf613bdbb4e5d2913e925850368e150c59ed54c65

# Sascha Willems' examples run in every case: everything that renders with what the layer offers. Left out: the ray tracing
# examples (raytracing*, rayquery, computeraytracing: VK_KHR_acceleration_structure is hidden), descriptorheap* and
# descriptorbuffer (hidden), shaderobjects (not on the allow-list), debugprintf (needs the validation layer's printf) and
# hostimagecopy (hidden): those run as "hidden" probes below. texturesparseresidency runs in every case since ruling 61 (sparse
# is shown when A and B agree, as the twin's two lavapipe devices do, and its binds are carried out on both devices).
SASCHA_EXAMPLES="triangle trianglevulkan13 pipelines descriptorsets dynamicuniformbuffer pushconstants specializationconstants \
inlineuniformblocks pushdescriptors descriptorindexing texture texturearray texturecubemap texturecubemaparray texture3d \
texturemipmapgen gltfloading gltfskinning gltfscenerendering vertexattributes multisampling multisamplingalphatocoverage \
offscreen radialblur bloom hdr deferred deferredmultisampling deferredshadows shadowmapping shadowmappingcascade \
shadowmappingomni ssao subpasses inputattachments oit stencilbuffer computeshader computeparticles computenbody computecloth \
computecullandlod indirectdraw instancing occlusionquery pipelinestatistics conditionalrender multithreading dynamicrendering \
dynamicrenderingmultisampling dynamicrenderinglocalread dynamicrenderingsecondary dynamicstate timelinesemaphore tessellation \
terraintessellation geometryshader displacement parallaxmapping particlesystem sphericalenvmapping distancefieldfonts \
textoverlay imgui pbrbasic pbrtexture pbribl vulkanscene viewportarray multiview negativeviewportheight conservativeraster \
debugutils graphicspipelinelibrary fragmentshaderbarycentrics variablerateshading meshshader gears texturesparseresidency"
# Probes of the hiding: each must end the same way with the layer as without it. bufferdeviceaddress enables
# VK_KHR_device_group, which the layer hides, without checking that it is offered (docs/REALAPPS.md U1).
SASCHA_HIDDEN="bufferdeviceaddress raytracingbasic rayquery descriptorbuffer shaderobjects hostimagecopy descriptorheap"
# Audit false positives (judge): <program>:<image signature prefix> whose audit mismatches are KNOWN.
KNOWN_AUDIT="oit:2d:R32_UINT:"
known_audit() { local k; for k in $KNOWN_AUDIT; do [ "${k%%:*}" = "$1" ] && { printf '%s' "${k#*:}"; return; }; done; return 0; }
# Ruling 60 (docs/REALAPPS.md P1): buffers the audit reports by <program>:<size in bytes>, for a program whose own race makes two
# devices disagree on bytes nothing uses. computecullandlod's indirect draw buffers (5 242 880 bytes): its frame-1 culling pass
# reads a uniform buffer the CPU writes after the submit (P1), so the first culling may see zero frustum planes on one device and
# write the LOD fields of every record there; later passes write those fields only for visible objects, so records of objects
# that are not drawn (instanceCount 0 on both devices) keep different indexCount / firstIndex for good.
KNOWN_AUDIT_BUF="computecullandlod:5242880"
known_audit_buf() { local k; for k in $KNOWN_AUDIT_BUF; do [ "${k%%:*}" = "$1" ] && { printf '%s' "${k#*:}"; return; }; done; return 0; }
# Headless examples (no swapchain): ref and mirror only.
SASCHA_HEADLESS="computeheadless renderheadless"
# Validation subset (step 3): one of each family.
SASCHA_VVL="triangle texture gltfscenerendering deferred shadowmappingcascade ssao computeparticles computecullandlod \
indirectdraw occlusionquery multithreading dynamicrendering dynamicrenderinglocalread descriptorindexing pushdescriptors \
timelinesemaphore pbribl subpasses oit imgui"

# ---------------------------------------------------------------------------------------------------------------------
if [ "${1:-}" = "--inner" ]; then
  shift
  # The judging reads logs with `grep ... | head -1`: on a long log grep gets SIGPIPE, and with pipefail an assignment from such
  # a pipeline ended the whole run under set -e (status 141, no table). No pipeline here needs pipefail.
  set +o pipefail
  steps="1,2,3,4,5,6"; only=""; keep=0
  while [ $# -gt 0 ]; do
    case $1 in
      --steps) shift; steps=$1 ;;
      --only) shift; only=$1 ;;
      --keep) keep=1 ;;
    esac
    shift
  done
  cd /src
  B=/src/$build_dir
  T=$B/thirdparty
  logs=$B/realapps-logs
  export HOME=/root
  failed=0
  rows=()
  [ -n "${WDB_REALAPPS_EXAMPLES:-}" ] && SASCHA_EXAMPLES=$WDB_REALAPPS_EXAMPLES
  case $(uname -m) in aarch64|arm64) garch=arm64 ;; *) garch=x86_64 ;; esac

  say() { printf '\n== %s\n' "$*"; }
  to() { local secs=$1; shift; timeout --kill-after=10 "$secs" "$@"; }
  field() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]*" | head -1 | cut -d= -f2; }
  want_step() { case ",$steps," in *",$1,"*) return 0 ;; esac; return 1; }
  want_prog() { [ -z "$only" ] && return 0; case ",$only," in *",$1,"*) return 0 ;; esac; return 1; }

  # ---- step 1: build --------------------------------------------------------------------------------------------
  build_layer() {
    say "layer + twin ICD: configure + build ($build_dir/wdb)"
    to 1500 cmake -S . -B "$B/wdb" -G Ninja -DCMAKE_BUILD_TYPE=Release >"$B/cmake-wdb.log" 2>&1 || { tail -30 "$B/cmake-wdb.log"; return 1; }
    to 3000 cmake --build "$B/wdb" --target layer wdb_twin_icd -- -j4 >"$B/build-wdb.log" 2>&1 || { grep -E 'error|FAILED' -A6 "$B/build-wdb.log" | head -60; return 1; }
    [ -f "$B/wdb/libVkLayer_wdb_afr.so" ] && [ -f "$B/wdb/twin_icd/wdb_twin_icd.json" ] || { echo "layer or twin ICD missing"; return 1; }
  }
  install_manifest() {
    local mf=$HOME/.local/share/vulkan/implicit_layer.d
    mkdir -p "$mf"
    sed "s|@WDB_LIBRARY_PATH@|$B/wdb/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in >"$mf/VkLayer_wdb_afr.json"
  }
  # git_pin <dir> <url> <commit>: a shallow fetch of exactly that commit (idempotent).
  git_pin() {
    local dir=$1 url=$2 commit=$3
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then return 0; fi
    rm -rf "$dir"; mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$url"
    to 1200 git -C "$dir" fetch -q --depth 1 origin "$commit" || { echo "fetch of $url $commit failed (network?)"; return 1; }
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
    [ "$(git -C "$dir" rev-parse HEAD)" = "$commit" ] || { echo "$url: HEAD is not $commit"; return 1; }
  }
  build_sascha() {
    local src=$T/sascha bld=$T/sascha-build
    if [ -f "$bld/.built" ]; then echo "Sascha Willems examples: cached in $bld"; return 0; fi
    say "Sascha Willems examples $SASCHA_COMMIT: fetch (with glm and assets)"
    git_pin "$src" "$SASCHA_URL" "$SASCHA_COMMIT" || return 1
    git_pin "$src/external/glm" "$SASCHA_GLM_URL" "$SASCHA_GLM_COMMIT" || return 1
    git_pin "$src/assets" "$SASCHA_ASSETS_URL" "$SASCHA_ASSETS_COMMIT" || { echo "assets not fetched: examples that load assets will be excluded"; }
    rm -rf "$src/assets/.git" "$src/.git" "$src/external/glm/.git"
    du -sh "$src" | sed 's/^/size: /'
    say "Sascha Willems examples: cmake + ninja -j4 (the repository's Vulkan-Headers, 1.4.365, for newer structures)"
    to 900 cmake -S "$src" -B "$bld" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-isystem /src/third_party/Vulkan-Headers/include -w" \
      >"$B/cmake-sascha.log" 2>&1 || { tail -30 "$B/cmake-sascha.log"; return 1; }
    local t ok=() nok=()
    for t in $SASCHA_EXAMPLES $SASCHA_HIDDEN $SASCHA_HEADLESS; do
      if to 1200 ninja -C "$bld" -j4 "$t" >>"$B/build-sascha.log" 2>&1; then ok+=("$t"); else nok+=("$t"); fi
    done
    echo "built ${#ok[@]} examples; did not build: ${nok[*]:-none}"
    touch "$bld/.built"
  }
  build_vkmark() {
    local src=$T/vkmark pre=$T/vkmark-inst
    if [ -f "$pre/.built" ]; then echo "vkmark: cached in $pre"; return 0; fi
    say "vkmark $VKMARK_COMMIT: fetch, meson + ninja"
    git_pin "$src" "$VKMARK_URL" "$VKMARK_COMMIT" || return 1
    rm -rf "$T/vkmark-build"
    to 900 meson setup "$T/vkmark-build" "$src" --prefix "$pre" --buildtype release -Dkms=false -Dwayland=false -Dxcb=true \
      >"$B/build-vkmark.log" 2>&1 || { tail -30 "$B/build-vkmark.log"; return 1; }
    to 1800 ninja -C "$T/vkmark-build" -j4 >>"$B/build-vkmark.log" 2>&1 || { grep -E 'error|FAILED' -A5 "$B/build-vkmark.log" | head -40; return 1; }
    to 300 ninja -C "$T/vkmark-build" install >>"$B/build-vkmark.log" 2>&1 || return 1
    rm -rf "$T/vkmark-build"
    touch "$pre/.built"
  }
  fetch_godot() {
    local dir=$T/godot zip want
    if [ -f "$dir/.built" ]; then echo "Godot: cached in $dir"; return 0; fi
    say "Godot $GODOT_TAG ($garch) + demo $GODOT_DEMO"
    rm -rf "$dir"; mkdir -p "$dir"
    zip=Godot_v${GODOT_TAG}_linux.$garch.zip
    to 900 curl -fsSL -o "$dir/$zip" "https://github.com/godotengine/godot/releases/download/$GODOT_TAG/$zip" || { echo "Godot download failed"; return 1; }
    want=GODOT_SHA512_$garch; want=${!want}
    local got; got=$(sha512sum "$dir/$zip" | cut -d' ' -f1)
    [ "$got" = "$want" ] || { echo "Godot checksum mismatch: got $got"; return 1; }
    (cd "$dir" && unzip -q "$zip" && rm -f "$zip")
    mv "$dir"/Godot_v*_linux.$garch "$dir/godot"; chmod +x "$dir/godot"
    # Only the one demo directory (a blobless fetch plus a sparse checkout: the whole repository is large).
    mkdir -p "$dir/demos"; git -C "$dir/demos" init -q; git -C "$dir/demos" remote add origin "$GODOT_DEMOS_URL"
    git -C "$dir/demos" sparse-checkout set --no-cone "/$GODOT_DEMO/"
    to 900 git -C "$dir/demos" fetch -q --depth 1 --filter=blob:none origin "$GODOT_DEMOS_COMMIT" || { echo "demo fetch failed"; return 1; }
    git -C "$dir/demos" -c advice.detachedHead=false checkout -q FETCH_HEAD || return 1
    [ "$(git -C "$dir/demos" rev-parse HEAD)" = "$GODOT_DEMOS_COMMIT" ] || { echo "demos: HEAD is not $GODOT_DEMOS_COMMIT"; return 1; }
    # Temporal anti-aliasing on (a history image read every frame, as a game's TAA / upscaler), through Godot's override.cfg.
    printf '[rendering]\nanti_aliasing/quality/use_taa=true\n' >"$dir/demos/$GODOT_DEMO/override.cfg"
    say "Godot: import the demo (headless)"
    to 900 env HOME=/root "$dir/godot" --headless --path "$dir/demos/$GODOT_DEMO" --import >"$B/godot-import.log" 2>&1 || { tail -20 "$B/godot-import.log"; echo "(import exit status ignored if .godot exists)"; }
    [ -d "$dir/demos/$GODOT_DEMO/.godot" ] || { echo "Godot import made no .godot directory"; return 1; }
    rm -rf "$dir/demos/.git"
    touch "$dir/.built"
  }

  # ---- one run ---------------------------------------------------------------------------------------------------
  twin_json() { printf '%s' "$B/wdb/twin_icd/wdb_twin_icd.json"; }
  base_env() { printf '%s\n' "PATH=$PATH" "HOME=$HOME" XDG_RUNTIME_DIR=/tmp LP_NUM_THREADS=2 "VK_ICD_FILENAMES=$(twin_json)"; }
  case_env() {  # <case> -> ENV lines
    local lay_mem=(WDB_TEST_MEM=shadow_cached)
    case $1 in *-dl) lay_mem=() ;; esac  # the card's memory types: uploads are not cached, nothing needs reclassifying
    case $1 in
      ref|ref-vvl) ;;
      mirror|mirror-vvl) printf '%s\n' WDB_ENABLE=1 WDB_MODE=mirror "${lay_mem[@]}" ;;
      both|both-vvl|both-dl) printf '%s\n' WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_VERIFY_TOL=0 "${lay_mem[@]}" ;;
      owner|owner-dl) printf '%s\n' WDB_ENABLE=1 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_AUDIT=10 WDB_AFR_REPORT=1 "${lay_mem[@]}" ;;
    esac
    # -dl: the twin ICD with a discrete card's memory types (WDBTWIN_DEVLOCAL: device-local only, upload, readback), without
    # shadow_cached: a buffer the program puts in device-local memory is GPU-only, so a command buffer that writes it is routed
    # as on the card (owner-only under exec=owner)
    case $1 in *-dl) printf '%s\n' WDBTWIN_DEVLOCAL=1 ;; esac
    case $1 in *-vvl) printf '%s\n' VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ;; esac
  }
  # job <program> <case> <cwd> <cmd...>: one run in the background-able form; writes $logs/<program>/<case>/{stdout.txt,rc,cmd}.
  job() {
    local prog=$1 cs=$2 cwd=$3; shift 3
    local dir=$logs/$prog/$cs; rm -rf "$dir"; mkdir -p "$dir"
    local envs=(); mapfile -t envs < <(base_env; case_env "$cs")
    printf '%s\n' "${envs[*]} $*" >"$dir/cmd"
    local rc=0 t0=$SECONDS
    (cd "$cwd" && to "$run_timeout" env -i "${envs[@]}" WDB_LOG_DIR="$dir" xvfb-run -a -s "-screen 0 1280x720x24" "$@") >"$dir/stdout.txt" 2>&1 || rc=$?
    echo "$rc" >"$dir/rc"; echo $((SECONDS - t0)) >"$dir/secs"
  }
  # A small pool: queue "prog|case|cwd|cmd..." lines, run them $jobs at a time.
  queue=()
  enqueue() { local IFS=$'\x1f'; queue+=("$*"); }
  run_queue() {
    local n=0 total=${#queue[@]} q
    for q in "${queue[@]}"; do
      local IFS=$'\x1f'; local -a a=($q); unset IFS
      while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do wait -n || true; done
      n=$((n + 1)); printf '  [%d/%d] %s %s\n' "$n" "$total" "${a[0]}" "${a[1]}"
      job "${a[@]}" &
    done
    wait || true
    queue=()
  }

  # ---- judging ---------------------------------------------------------------------------------------------------
  layer_log() { ls -S "$logs/$1/$2"/layer-*.log 2>/dev/null | head -1 || true; }
  rc_of() { cat "$logs/$1/$2/rc" 2>/dev/null || echo none; }
  # judge <program> <case> -> sets j_res (PASS FAIL KNOWN) and j_note
  judge() {
    local p=$1 c=$2 f rc ref why="" init st ms aud
    rc=$(rc_of "$p" "$c"); ref=$(rc_of "$p" ref)
    j_res=PASS; j_note=""
    case $rc in 124|137) why="$why timeout(${run_timeout}s)" ;; esac
    [ "$rc" = "$ref" ] || why="$why rc=$rc(ref=$ref)"
    f=$(layer_log "$p" "$c")
    if [ -z "$f" ]; then
      j_res=FAIL; j_note="no layer log;$why"; return
    fi
    # ERROR lines this environment causes and other benches allow too: the GPU-write detector on memory shadow_cached reclassified
    # (test-mirror-lavapipe.sh 5.11), and the one fall-back line when the dirty backend is fullcopy (Docker Desktop's VM has no
    # userfaultfd: MIRROR_DIRTY backend=fullcopy, every pass compares every page). Any other ERROR line fails the case.
    # (Since ruling 60 such memory gets MIRROR_SHADOW_GPU_READBACK, a WARN, instead of the assertion: docs/REALAPPS.md U3.)
    local allowed='MIRROR_ASSERT shadow_gpu_write .*reclassified=1'
    grep -q 'MIRROR_DIRTY backend=fullcopy ' "$f" && allowed="$allowed|MIRROR_WB fallback=all_pages "
    local errs; errs=$(grep -h ' ERROR ' "$logs/$p/$c"/layer-*.log | grep -vE "$allowed" || true)
    if [ -n "$errs" ]; then why="$why ERROR:$(printf '%s\n' "$errs" | head -1 | cut -d' ' -f4- | cut -c1-120 | tr ' |' '_/')"; fi
    grep -q 'MIRROR_B_DEGRADED' "$logs/$p/$c"/layer-*.log && why="$why $(grep -ho 'MIRROR_B_DEGRADED reason=[^ ]*' "$logs/$p/$c"/layer-*.log | head -1)"
    grep -q 'MIRROR_LEAK ' "$logs/$p/$c"/layer-*.log && why="$why MIRROR_LEAK"
    ms=$(grep -h 'MIRROR_STATS ' "$f" | tail -1 || true)
    [ -n "$ms" ] || why="$why no_MIRROR_STATS"
    [ -z "$ms" ] || [ "$(field "$ms" b_state)" = healthy ] || why="$why b_state=$(field "$ms" b_state)"
    j_note="b_exec=$(field "$ms" b_exec)"
    case $c in
      both*|owner*)
        init=$(grep -h 'AFR_INIT ' "$f" | head -1 || true); st=$(grep -h 'AFR_STATS ' "$f" | tail -1 || true)
        if [ "$(field "$init" state)" != on ]; then
          why="$why AFR_INIT_state=$(field "$init" state)_reason=$(field "$init" reason)"
          if [ "$(field "$init" reason)" = record_only ] && [ "$rc" = "$ref" ]; then
            j_res=KNOWN; j_note="AFR off reason=record_only (bufferDeviceAddress, by design) $j_note"; return
          fi
        fi
        grep -q 'AFR_OFF ' "$f" && why="$why $(grep -ho 'AFR_OFF [^ ]* [^ ]*' "$f" | head -1 | tr ' ' '_')"
        [ -n "$st" ] || why="$why no_AFR_STATS"
        [ -z "$st" ] || [ "$(field "$st" handover_fail)" = 0 ] || why="$why handover_fail=$(field "$st" handover_fail)"
        j_note="$j_note frames=$(field "$st" frames) a=$(field "$st" frames_a) b=$(field "$st" frames_b)"
        ;;
    esac
    case $c in
      both*)
        [ "$(field "$st" verify_mismatch)" = 0 ] || why="$why verify_mismatch=$(field "$st" verify_mismatch)"
        [ "${st:+$(field "$st" verify_ok)}" ] && [ "$(field "$st" verify_ok)" -gt 0 ] 2>/dev/null || why="$why verify_ok=$(field "$st" verify_ok)"
        j_note="$j_note verify_ok=$(field "$st" verify_ok) mismatch=$(field "$st" verify_mismatch)"
        ;;
      owner*)
        aud=$(grep -h 'AFR_AUDIT_STATS ' "$f" | tail -1 || true)
        [ -n "$aud" ] || why="$why no_AFR_AUDIT_STATS"
        [ -z "$aud" ] || [ "$(field "$aud" mismatch)" = 0 ] || why="$why audit_mismatch=$(field "$aud" mismatch)/$(field "$aud" audits)"
        grep -q 'AFR_AUDIT_FAIL ' "$f" && why="$why AFR_AUDIT_FAIL"
        j_note="$j_note audits=$(field "$aud" audits) skipped=$(field "$st" a_cbs_skipped) dsync=$(field "$(grep -h 'AFR_DEP_SYNC_TOTAL ' "$f" | tail -1)" syncs) cbs_both=$(field "$st" cbs_both) b_skipped=$(field "$st" b_cbs_skipped)"
        # ruling 60 (docs/AFR.md 5.4, 18.5): the buffers the audit compared, and the render command buffers that ran on both
        # devices because they write buffers on the GPU (AFR_BUFW after AFR_STATS)
        local bw; bw=$(grep -h 'AFR_BUFW ' "$f" | tail -1 || true)
        j_note="$j_note audit_bufs=$(field "$aud" buffers_compared)/$(field "$aud" buf_mismatch) render=$(field "$bw" cbs_render) owner_only=$(field "$bw" cbs_owner_only) bufw_both=$(field "$bw" bufw_both) bufw_only=$(field "$bw" bufw_only)"
        ;;
    esac
    # A known audit false positive (docs/REALAPPS.md A1): the only finding is an audit mismatch, and every mismatching image has
    # the signature KNOWN_AUDIT names for this program (an image whose values depend on the order of GPU atomics, so two
    # devices never agree on it, while the presented frames match bit for bit under both).
    local ka; ka=$(known_audit "$p")
    if [ -n "$ka" ] && [ -n "$why" ] && case $c in owner*) true ;; *) false ;; esac && [ "${why# }" = "$(printf '%s' "$why" | grep -oE 'audit_mismatch=[0-9/]+')" ] \
       && ! grep 'AFR_AUDIT_RES ' "$f" | grep -E 'class=(stale_propagated|diverged|claim_broken)' | grep -vqF "sig=$ka"; then
      j_res=KNOWN; j_note="${why# } only on sig=$ka (atomic-order image, docs/REALAPPS.md A1);; $j_note"; return
    fi
    # Ruling 60: the same for a buffer KNOWN_AUDIT_BUF names (the program's own race P1): the only finding is an audit mismatch, no
    # image differs (no AFR_AUDIT_RES of a mismatch class), and every differing buffer has that size.
    local kb; kb=$(known_audit_buf "$p")
    if [ -n "$kb" ] && [ -n "$why" ] && case $c in owner*) true ;; *) false ;; esac && [ "${why# }" = "$(printf '%s' "$why" | grep -oE 'audit_mismatch=[0-9/]+')" ] \
       && ! grep 'AFR_AUDIT_RES ' "$f" | grep -qE 'class=(stale_propagated|diverged|claim_broken)' \
       && grep -q 'AFR_AUDIT_BUF .*result=differ' "$f" && ! grep 'AFR_AUDIT_BUF .*result=differ' "$f" | grep -vq " size=$kb "; then
      j_res=KNOWN; j_note="${why# } only on buffers of size=$kb (the program's race P1, docs/REALAPPS.md);; $j_note"; return
    fi
    [ -z "$why" ] || { j_res=FAIL; j_note="${why# };; $j_note"; }
  }
  # vvl_ids <program> <case>: the VUIDs (or message ids) of the validation messages in the run's stdout, one per line.
  vvl_ids() { grep -ohE '(VUID-[A-Za-z0-9_-]+|UNASSIGNED-[A-Za-z0-9_.-]+|SYNC-HAZARD-[A-Z_-]+|BestPractices-[A-Za-z0-9_-]+)' "$logs/$1/$2/stdout.txt" 2>/dev/null | sort -u || true; }

  add_row() { rows+=("$1|$2|$3|$4"); [ "$3" = FAIL ] && failed=1; return 0; }
  excluded=()

  # judge_program <program> <cases...>: rows for one program; the reference first.
  judge_program() {
    local p=$1; shift
    local rc; rc=$(rc_of "$p" ref)
    if [ "$rc" != 0 ]; then
      excluded+=("$p(ref rc=$rc: $(grep -vE '^\s*$' "$logs/$p/ref/stdout.txt" 2>/dev/null | tail -1 | cut -c1-100))")
      add_row "$p" ref EXCL "rc=$rc $(grep -vE '^\s*$' "$logs/$p/ref/stdout.txt" 2>/dev/null | tail -1 | cut -c1-100)"
      return
    fi
    add_row "$p" ref PASS "$(grep -oE '^fps +: [0-9.]+' "$logs/$p/ref/stdout.txt" | tr -s ' ' || true) $(cat "$logs/$p/ref/secs" 2>/dev/null)s"
    local c
    for c in "$@"; do judge "$p" "$c"; add_row "$p" "$c" "$j_res" "$j_note"; done
  }
  # judge_hidden <program>: a probe of the hiding: the program must end as it does without the layer; no crash.
  judge_hidden() {
    local p=$1 c rc ref
    ref=$(rc_of "$p" ref)
    add_row "$p" ref INFO "rc=$ref $(grep -iE 'not support|extension|error' "$logs/$p/ref/stdout.txt" 2>/dev/null | head -1 | cut -c1-90)"
    for c in mirror owner; do
      rc=$(rc_of "$p" "$c")
      local note="rc=$rc $(grep -iE 'not support|extension|error' "$logs/$p/$c/stdout.txt" 2>/dev/null | head -1 | cut -c1-90)"
      if [ "$ref" = 0 ] && [ "$rc" != 0 ]; then
        case $rc in 124|137|134|139) add_row "$p" "$c" FAIL "$note" ;; *) add_row "$p" "$c" HIDDEN "$note (feature hidden; the program stops by itself)" ;; esac
      elif [ "$rc" = "$ref" ]; then
        if [ "$rc" = 0 ]; then judge "$p" "$c"; add_row "$p" "$c" "$j_res" "runs with the layer: $j_note"; else add_row "$p" "$c" PASS "$note (same as without the layer)"; fi
      else
        case $rc in 124|137|134|139) add_row "$p" "$c" FAIL "$note (crash or hang)" ;; *) add_row "$p" "$c" CHANGED "$note (ref rc=$ref)" ;; esac
      fi
    done
  }

  sascha_cmd() { printf '%s\n' "$T/sascha-build/bin/$1" -b -bw 0 -bfs "$frames" -w 640 -h 360; }
  sascha_cwd() { printf '%s' "$T/sascha-build/bin"; }

  # ---- step 2 ----------------------------------------------------------------------------------------------------
  step2() {
    say "STEP 2: Sascha Willems' examples ($frames frames, 640x360, $jobs at a time)"
    local e c bin
    for e in $SASCHA_EXAMPLES $SASCHA_HIDDEN $SASCHA_HEADLESS; do
      want_prog "$e" || continue
      bin=$T/sascha-build/bin/$e
      [ -x "$bin" ] || { add_row "$e" build EXCL "did not build"; excluded+=("$e(did not build)"); continue; }
      local -a cmd; mapfile -t cmd < <(sascha_cmd "$e")
      case " $SASCHA_HEADLESS " in *" $e "*) cmd=("$bin") ;; esac
      local cases="ref mirror both owner both-dl owner-dl"
      case " $SASCHA_HIDDEN " in *" $e "*) cases="ref mirror owner" ;; esac
      case " $SASCHA_HEADLESS " in *" $e "*) cases="ref mirror" ;; esac
      for c in $cases; do enqueue "$e" "$c" "$(sascha_cwd)" "${cmd[@]}"; done
    done
    run_queue
    for e in $SASCHA_EXAMPLES; do want_prog "$e" && [ -x "$T/sascha-build/bin/$e" ] && judge_program "$e" mirror both owner both-dl owner-dl; done
    for e in $SASCHA_HEADLESS; do want_prog "$e" && [ -x "$T/sascha-build/bin/$e" ] && judge_program "$e" mirror; done
    for e in $SASCHA_HIDDEN; do want_prog "$e" && [ -x "$T/sascha-build/bin/$e" ] && judge_hidden "$e"; done
    return 0
  }

  # ---- step 3 ----------------------------------------------------------------------------------------------------
  step3() {
    say "STEP 3: the Khronos validation layer on a subset"
    [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ] || { add_row vvl - SKIP "vulkan-validationlayers not installed"; return 0; }
    local e c
    for e in $SASCHA_VVL; do
      want_prog "$e" || continue
      [ -x "$T/sascha-build/bin/$e" ] || continue
      [ "$(rc_of "$e" ref)" = 0 ] || [ ! -f "$logs/$e/ref/rc" ] || continue
      local -a cmd; mapfile -t cmd < <(sascha_cmd "$e")
      for c in ref-vvl mirror-vvl both-vvl; do enqueue "$e" "$c" "$(sascha_cwd)" "${cmd[@]}"; done
    done
    run_queue
    for e in $SASCHA_VVL; do
      want_prog "$e" && [ -f "$logs/$e/ref-vvl/rc" ] || continue
      local base_ids n0; base_ids=$(vvl_ids "$e" ref-vvl); n0=$(printf '%s' "$base_ids" | grep -c . || true)
      add_row "$e" ref-vvl INFO "rc=$(rc_of "$e" ref-vvl) vuids=$n0"
      for c in mirror-vvl both-vvl; do
        local new; new=$(comm -13 <(printf '%s\n' "$base_ids") <(vvl_ids "$e" "$c") | grep . || true)
        local nn; nn=$(printf '%s' "$new" | grep -c . || true)
        judge "$e" "$c"
        local res=$j_res
        [ "$nn" -eq 0 ] || res=FAIL
        add_row "$e" "$c" "$res" "vvl_new=$nn $(printf '%s' "$new" | head -3 | tr '\n' ' ') $j_note"
      done
    done
  }

  # ---- step 4 ----------------------------------------------------------------------------------------------------
  step4() {
    say "STEP 4: vkmark (every default scene)"
    want_prog vkmark || return 0
    local bin=$T/vkmark-inst/bin/vkmark
    [ -x "$bin" ] || { add_row vkmark build EXCL "not built"; return 0; }
    # vkmark's default scene list (13 scenes), each for WDB_REALAPPS_VKMARK_S seconds (vkmark has no frame-count option; an
    # empty scene name with options sets them for every default scene).
    local c
    for c in ref mirror both owner both-dl owner-dl; do
      enqueue vkmark "$c" "$T" "$bin" --winsys xcb --size 640x360 -b ":duration=${WDB_REALAPPS_VKMARK_S:-2}" \
        --data-dir "$T/vkmark-inst/share/vkmark"
    done
    run_queue
    judge_program vkmark mirror both owner both-dl owner-dl
  }

  # ---- step 5 ----------------------------------------------------------------------------------------------------
  step5() {
    say "STEP 5: Godot $GODOT_TAG, $GODOT_DEMO (Forward+, Vulkan)"
    want_prog godot || return 0
    local g=$T/godot/godot
    [ -x "$g" ] || { add_row godot build EXCL "not fetched"; return 0; }
    local c
    for c in ref mirror both owner both-dl owner-dl; do
      enqueue godot "$c" "$T/godot" "$g" --path "$T/godot/demos/$GODOT_DEMO" --rendering-driver vulkan --rendering-method forward_plus \
        --resolution 640x360 --audio-driver Dummy --quit-after "$frames" --verbose
    done
    run_queue
    judge_program godot mirror both owner both-dl owner-dl
  }

  mkdir -p "$logs" "$T"
  if want_step 1; then
    say "STEP 1: build"
    build_layer || { echo "BUILD FAILED (layer)"; exit 1; }
    build_sascha || add_row sascha build FAIL "fetch / build failed"
    if want_step 4; then build_vkmark || add_row vkmark build FAIL "fetch / build failed"; fi
    if want_step 5; then
      fetch_godot || add_row godot build FAIL "fetch / import failed"
    fi
  fi
  install_manifest
  want_step 2 && step2
  want_step 3 && step3
  want_step 4 && step4
  want_step 5 && step5

  say "summary"
  {
    printf '%-28s %-11s %-7s %s\n' PROGRAM CASE RESULT DETAIL
    for r in "${rows[@]}"; do
      IFS='|' read -r a b c d <<<"$r"
      printf '%-28s %-11s %-7s %s\n' "$a" "$b" "$c" "$d"
    done
    printf '\ncounts: %s\n' "$( [ ${#rows[@]} -gt 0 ] && printf '%s\n' "${rows[@]}" | cut -d'|' -f3 | sort | uniq -c | tr -s ' ' | tr '\n' ' ')"
    printf 'excluded (fail without the layer, or not built): %s\n' "${excluded[*]:-none}"
  } | tee "$logs/RESULTS.txt"
  if [ "$keep" -eq 0 ]; then say "deleting the third-party trees ($T)"; rm -rf "$T"; fi
  if [ "$failed" -eq 0 ]; then echo "test-realapps-lavapipe: PASS"; exit 0; fi
  echo "test-realapps-lavapipe: FAIL"
  exit 1
fi

# ---------------------------------------------------------------------------------------------------------------------
# Host side: check the disk, build the (cached) image, then run this script inside the container. One compound command, read
# whole before it runs, so an edit of this file during a run cannot change what the running host side does next.
{
command -v docker >/dev/null 2>&1 || { echo "test-realapps-lavapipe: docker not found" >&2; exit 2; }
if [ -d /System/Volumes/Data ]; then
  free_gb=$(df -k /System/Volumes/Data | awk 'NR == 2 { print int($4 / 1048576) }')
  [ "$free_gb" -ge 10 ] || { echo "test-realapps-lavapipe: only ${free_gb} GB free on /System/Volumes/Data (needs 10 GB): not started" >&2; exit 2; }
fi

dockerfile="FROM $base
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \\
      build-essential cmake ninja-build python3 mesa-vulkan-drivers libvulkan1 libvulkan-dev vulkan-tools xvfb xauth \\
      libxcb1-dev libx11-dev libxcb-icccm4-dev ca-certificates git meson pkg-config glslang-tools libglm-dev libassimp-dev \\
      curl unzip libxcursor1 libxinerama1 libxrandr2 libxi6 libxkbcommon0 libfontconfig1 libgl1 \\
    && (apt-get install -y -qq --no-install-recommends vulkan-validationlayers || echo 'vulkan-validationlayers unavailable') \\
    && rm -rf /var/lib/apt/lists/*
"
sum=$( (printf '%s|%s' "$platform" "$dockerfile" | shasum -a 256 2>/dev/null || printf '%s|%s' "$platform" "$dockerfile" | sha256sum) | cut -c1-10)
image=wdb-realapps-lavapipe:$sum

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
    -h|--help) awk 'NR == 1 { next } /^#/ { print; next } { exit }' "$0"; exit 0 ;;
    *) pass+=("$a") ;;
  esac
done

if [ "$rebuild" -eq 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
  echo "test-realapps-lavapipe: building image $image"
  printf '%s' "$dockerfile" | host_timeout 1500 docker build -q --platform "$platform" -t "$image" -f - "$root/scripts" >/dev/null \
    || { echo "test-realapps-lavapipe: image build failed" >&2; exit 1; }
fi

cname=wdb-realapps-lavapipe-$$
watcher=""
cleanup() {
  [ -n "$watcher" ] && { pkill -P "$watcher" 2>/dev/null; kill "$watcher" 2>/dev/null; } || true
  docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'echo "test-realapps-lavapipe: interrupted" >&2; exit 130' INT TERM
( sleep "$total_timeout"; echo "test-realapps-lavapipe: FAIL hard timeout of ${total_timeout}s, killing the container" >&2; docker kill "$cname" >/dev/null 2>&1 ) &
watcher=$!

read -r -a docker_args <<<"${WDB_LAVAPIPE_DOCKER_ARGS:-}"
rc=0
docker run --rm --name "$cname" --platform "$platform" \
  -v "$root:/src" -w /src \
  -e "WDB_REALAPPS_BUILD=$build_dir" -e "WDB_REALAPPS_RUN_TIMEOUT=$run_timeout" -e "WDB_REALAPPS_FRAMES=$frames" -e "WDB_REALAPPS_JOBS=$jobs" \
  -e "WDB_REALAPPS_EXAMPLES=${WDB_REALAPPS_EXAMPLES:-}" -e "WDB_REALAPPS_VKMARK_S=${WDB_REALAPPS_VKMARK_S:-2}" \
  ${docker_args[@]+"${docker_args[@]}"} "$image" timeout --kill-after=30 "$total_timeout" bash scripts/test-realapps-lavapipe.sh --inner ${pass[@]+"${pass[@]}"} || rc=$?
exit "$rc"
}
