#!/bin/bash
# pair-batches-inner.sh <source dir> <build dir> <out dir>: inside the lavapipe container. Driver batches per frame, by kind, on the mock
# scenes (afr_gpuload, afr_vkd3d, the twin scene), pattern ab, WDB_PAIR_SHADOW=0 and =1 (and DRY=1 / DRY=2 on afr_vkd3d).
set -u
S=$1; B=$2; O=$3; mkdir -p "$O"
cd "$S"
mf=$HOME/.local/share/vulkan/implicit_layer.d; mkdir -p "$mf"
sed "s|@WDB_LIBRARY_PATH@|$B/libVkLayer_wdb_afr.so|" layer/VkLayer_wdb_afr.json.in > "$mf/VkLayer_wdb_afr.json"
SM=$B/tools/wdb_smoke/wdb_smoke
run() { # run <label> <scenario> <smoke args> -- <env...>
  local lab=$1 sc=$2; shift 2; local sa=(); while [ "$1" != -- ]; do sa+=("$1"); shift; done; shift
  local d=$O/$lab; mkdir -p "$d"
  timeout -k 10 300 env -i PATH=$PATH HOME=$HOME XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1 WDB_LOG_DIR=$d WDB_ENABLE=1 WDB_MODE=afr \
    WDB_AFR_BACKEND=pair WDB_LOG_LEVEL=debug WDB_SMOKE_PAIR_FRAMES=1 WDBPAIR_TWINS=1 VK_ICD_FILENAMES=$B/pair_icd/wdb_pair_icd.json WDB_AFR_PATTERN=ab "$@" \
    xvfb-run -a -s "-screen 0 1280x720x24" "$SM" --out "$d" --timeout 120 --windowed --scenario "$sc" --frames 30 --width 640 --height 360 "${sa[@]}" \
    > "$d/stdout.txt" 2> "$d/stderr.txt"
  local rc=$?
  local sm sy st
  sm=$(grep -h '^WDBPAIR_SUMMARY ' "$d/stderr.txt" | grep -v ' submits=0 ' | tail -1)
  sy=$(grep -h '^WDBPAIR_SYNC_SUMMARY ' "$d/stderr.txt" | tail -1)
  st=$(cat "$d"/layer-*.log 2>/dev/null | grep 'PAIR_STATS .*why=destroy' | grep -v ' frames=0 ' | tail -1)
  f() { printf '%s\n' "$1" | grep -oE "(^| )$2=[^ ]+" | head -1 | cut -d= -f2; }
  echo "RUN $lab rc=$rc result=$(grep -ohE '^SMOKE scenario=[a-z_]+ result=[a-z]+' "$d/stdout.txt" | cut -d= -f3) presents=$(f "$sm" presents) mock_batches=$(f "$sm" batches) cb_batches=$(f "$sm" cb_batches) a=$(f "$sm" a) b=$(f "$sm" b) both=$(f "$sm" both) empty=$(f "$sm" empty) sinks=$(f "$sy" sinks) twin_batches=$(f "$sm" twin_batches) fails=$(f "$sm" fails) cross_wait=$(f "$sy" cross_wait) lost_wait=$(f "$sy" lost_wait) signal_place=$(f "$sy" signal_place) fence_scope=$(f "$sy" fence_scope) early_wait=$(f "$sy" early_wait) app_batches=$(f "$st" app_batches) drv_app=$(f "$st" drv_app) drv_twin=$(f "$st" drv_twin) drv_sink=$(f "$st" drv_sink) drv_appempty=$(f "$st" drv_appempty) drv_wait=$(f "$st" drv_wait) drv_sig=$(f "$st" drv_sig) drv_fence=$(f "$st" drv_fence) sent_a=$(f "$st" sent_a) sent_b=$(f "$st" sent_b) sent_both=$(f "$st" sent_both) batches_empty=$(f "$st" batches_empty) batches_twin=$(f "$st" batches_twin) batches_wait=$(f "$st" batches_wait)"
  grep -h '^WDBPAIR_FAIL ' "$d/stderr.txt" | cut -c1-160 | sort | uniq -c | sort -rn | head -3 | sed 's/^/    /'
}
for sh in 0 1; do
  run gpuload-s$sh afr_gpuload -- WDB_PAIR_SHADOW=$sh
  run vkd3d-s$sh afr_vkd3d -- WDB_PAIR_SHADOW=$sh
  run twin-s$sh afr_gamelike --gl-tex on --gl-upload-every 2 -- WDB_PAIR_SHADOW=$sh
done
run vkd3d-dry1-s1 afr_vkd3d -- WDB_PAIR_SHADOW=1 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
run vkd3d-dry1-s0 afr_vkd3d -- WDB_PAIR_SHADOW=0 WDB_PAIR_DRY=1 WDBPAIR_ALL_A=1
run vkd3d-dry2 afr_vkd3d -- WDB_PAIR_DRY=2 WDBPAIR_ALL_A=1
