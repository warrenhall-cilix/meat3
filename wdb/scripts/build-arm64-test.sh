#!/usr/bin/env bash
# Build the layer in an arm64 Debian container and smoke-test it under lavapipe:
# the loader must load it with WDB_ENABLE=1, vulkaninfo and vkcube must succeed,
# and with WDB_ENABLE unset (or WDB_DISABLE=1) it must NOT be loaded.
# Run on the dev host: scripts/build-arm64-test.sh
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
image=${WDB_ARM64_IMAGE:-debian:bookworm}

if [ "${1:-}" = "--inner" ]; then
  # Runs inside the container, in /src.
  cd /src
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends \
    build-essential cmake ninja-build mesa-vulkan-drivers libvulkan1 vulkan-tools \
    xvfb xauth >/dev/null

  cmake -S . -B build-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build-arm64
  so=/src/build-arm64/libVkLayer_wdb_afr.so

  # The layer must never reference its own exported entry points through the GOT/PLT: when the app
  # links libvulkan.so.1 directly those bind to the loader's trampolines and vkCreateInstance
  # self-deadlocks in the loader.
  if readelf -rW "$so" | grep -E 'vk(GetInstanceProcAddr|GetDeviceProcAddr|NegotiateLoaderLayerInterfaceVersion)'; then
    echo "FAIL: layer has dynamic relocations against its own exported entry points"; exit 1
  fi
  echo "no self-relocations on exported entry points: OK"

  # Install the manifest in the user implicit-layer directory: VK_ADD_IMPLICIT_LAYER_PATH is not
  # honoured by the bookworm loader (1.3.239).
  mf=$HOME/.local/share/vulkan/implicit_layer.d
  mkdir -p "$mf"
  sed "s|@WDB_LIBRARY_PATH@|$so|" layer/VkLayer_wdb_afr.json.in > "$mf/VkLayer_wdb_afr.json"
  export XDG_RUNTIME_DIR=/tmp
  export VK_LOADER_DEBUG=layer
  export LIBGL_ALWAYS_SOFTWARE=1

  load_re='Insert instance layer "?VK_LAYER_WDB_afr'

  echo "== enabled: vulkaninfo =="
  WDB_ENABLE=1 timeout 120 vulkaninfo --summary >/tmp/vi_on.log 2>&1 || { tail -30 /tmp/vi_on.log; echo "FAIL: vulkaninfo with layer"; exit 1; }
  grep -E "$load_re" /tmp/vi_on.log || { grep -i wdb /tmp/vi_on.log || true; echo "FAIL: layer not loaded with WDB_ENABLE=1"; exit 1; }
  grep -E 'deviceName|GPU0' /tmp/vi_on.log | head -3 || true

  echo "== enabled: vkcube =="
  WDB_ENABLE=1 timeout 120 xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 300 >/tmp/vc_on.log 2>&1 || { tail -30 /tmp/vc_on.log; echo "FAIL: vkcube with layer"; exit 1; }
  grep -E "$load_re" /tmp/vc_on.log || { echo "FAIL: layer not loaded in vkcube run"; exit 1; }
  echo "vkcube OK"

  echo "== enabled: vkcheck (recon log must appear) =="
  rm -rf /tmp/wdblogs && mkdir -p /tmp/wdblogs
  WDB_ENABLE=1 WDB_MODE=recon WDB_LOG_DIR=/tmp/wdblogs timeout 120 build-arm64/tools/vkcheck/vkcheck >/tmp/vk_on.log 2>&1 || { tail -30 /tmp/vk_on.log; echo "FAIL: vkcheck with layer"; exit 1; }
  cat /tmp/vk_on.log
  grep -E "$load_re" /tmp/vk_on.log || { echo "FAIL: layer not loaded in vkcheck run"; exit 1; }
  ls /tmp/wdblogs/layer-vkcheck-*.log >/dev/null 2>&1 || { ls -l /tmp/wdblogs; echo "FAIL: no recon log written by vkcheck"; exit 1; }
  grep -qE ' (INSTANCE|DEVICE_CREATED) ' /tmp/wdblogs/layer-vkcheck-*.log || { echo "FAIL: recon log has no INSTANCE/DEVICE_CREATED records"; exit 1; }
  echo "vkcheck + recon log OK"

  echo "== WDB_ENABLE unset: must not load =="
  timeout 120 vulkaninfo --summary >/tmp/vi_off.log 2>&1 || { tail -30 /tmp/vi_off.log; echo "FAIL: vulkaninfo without layer"; exit 1; }
  if grep -E "$load_re" /tmp/vi_off.log; then echo "FAIL: layer loaded without WDB_ENABLE"; exit 1; fi
  grep -i 'wdb' /tmp/vi_off.log | head -3 || true
  echo "not loaded without WDB_ENABLE: OK"

  echo "== WDB_ENABLE=1 WDB_DISABLE=1: must not load =="
  WDB_ENABLE=1 WDB_DISABLE=1 timeout 120 vulkaninfo --summary >/tmp/vi_dis.log 2>&1
  if grep -E "$load_re" /tmp/vi_dis.log; then echo "FAIL: layer loaded despite WDB_DISABLE=1"; exit 1; fi
  echo "not loaded with WDB_DISABLE=1: OK"

  echo "build-arm64-test: PASS"
  exit 0
fi

docker run --rm --platform linux/arm64 \
  -v "$root:/src" -w /src \
  "$image" bash scripts/build-arm64-test.sh --inner
