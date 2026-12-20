#!/bin/sh
# Cross-compile curfix.exe with mingw-w64 inside the local d4r-shim-build image.
set -e
D=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$D/out"
docker run --rm -v "$D":/src -w /src d4r-shim-build:latest x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -Wall -Wextra \
  curfix.cpp -o out/curfix.exe -static -static-libgcc -static-libstdc++
