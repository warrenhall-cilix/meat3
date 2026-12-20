#!/bin/sh
# build.sh REAL_SL_INTERPOSER_EXPORTS.txt : out/sl.interposer.dll; every export that is not logged is forwarded to sl_real.dll
set -e
D=$(cd "$(dirname "$0")" && pwd); mkdir -p "$D/out"
OWN=$(sed -nE 's/^X (sl[A-Za-z0-9]+)\(.*/\1/p' "$D/slspy.cpp")
{ echo "LIBRARY sl.interposer.dll"; echo EXPORTS; for e in $(cat "$1"); do if echo "$OWN" | grep -qx "$e"; then echo "  $e"; else echo "  $e = sl_real.$e"; fi; done; } > "$D/out/spy.def"
docker run --rm -v "$D":/src -w /src d4r-shim-build:latest x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -shared -Wall \
  slspy.cpp out/spy.def -o out/sl.interposer.dll -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup
