#!/bin/sh
# Cross-compile curfix.exe with mingw-w64 inside the local d4r-shim-build image; --here: with the mingw-w64 of this machine.
# Env (--here): OUT, CXX_FLAGS (added to the command line)
set -e
D=$(cd "$(dirname "$0")" && pwd)
if [ "${1:-}" = --here ]; then
  OUT=${OUT:-$D/out}; mkdir -p "$OUT"; cd "$D"
  # shellcheck disable=SC2086   # CXX_FLAGS is a list
  x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -Wall -Wextra curfix.cpp -o "$OUT/curfix.exe" -static -static-libgcc -static-libstdc++ ${CXX_FLAGS:-}
  exit 0
fi
docker run --rm -v "$D":/src -w /src d4r-shim-build:latest sh build.sh --here
