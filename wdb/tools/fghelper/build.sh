#!/bin/sh
# Cross-compile fghelper.exe with mingw-w64 inside the local d4r-shim-build image; --here: with the mingw-w64 of this machine.
# Env (--here): OUT, CXX_FLAGS (added to the command line)
set -e
D=$(cd "$(dirname "$0")" && pwd)
if [ "${1:-}" = --here ]; then
  OUT=${OUT:-$D/out}; mkdir -p "$OUT"; cd "$D"
  # shellcheck disable=SC2086   # CXX_FLAGS is a list
  x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -Wall -Wno-unknown-pragmas -Wno-deprecated-declarations \
    -I ../fgbridge -I third_party/ffx_api/api/include -I third_party/ffx_api/framegeneration/include fghelper.cpp -o "$OUT/fghelper.exe" \
    -static -static-libgcc -static-libstdc++ -ld3d12 -ldxgi -ldxguid -luuid ${CXX_FLAGS:-}
  x86_64-w64-mingw32-objdump -p "$OUT/fghelper.exe" | grep "DLL Name"
  exit 0
fi
docker run --rm -v "$(dirname "$D")":/src -w /src/fghelper d4r-shim-build:latest sh build.sh --here
