#!/bin/sh
# Cross-compile fghelper.exe with mingw-w64 inside the local d4r-shim-build image.
set -e
D=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$D/out"
docker run --rm -v "$(dirname "$D")":/src -w /src/fghelper d4r-shim-build:latest sh -c '
x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -Wall -Wno-unknown-pragmas -Wno-deprecated-declarations \
  -I ../fgbridge -I third_party/ffx_api/api/include -I third_party/ffx_api/framegeneration/include fghelper.cpp -o out/fghelper.exe \
  -static -static-libgcc -static-libstdc++ -ld3d12 -ldxgi -ldxguid -luuid &&
x86_64-w64-mingw32-objdump -p out/fghelper.exe | grep "DLL Name"'
