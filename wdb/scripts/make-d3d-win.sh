#!/usr/bin/env bash
# Builds tools/d3d_win's Windows test programs (d3d11_tri.exe, d3d12_clear.exe, d3d12_tri.exe, d3d12_tiled.exe) with clang and lld-link only: no MinGW,
# no Windows SDK, no Wine headers (win_min.h declares what they use; import libraries come from tools/d3d_win/imports.txt
# through llvm-lib). Used by scripts/run_translate_hw.sh.
#
#   scripts/make-d3d-win.sh <out-dir>
#
# Needs: clang++ (any recent version with the x86_64-pc-windows-msvc target), lld-link, llvm-lib.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
src=$root/tools/d3d_win
out=${1:?usage: make-d3d-win.sh <out-dir>}
mkdir -p "$out"

for t in clang++ lld-link llvm-lib; do
    command -v "$t" >/dev/null || { echo "make-d3d-win: $t not found" >&2; exit 2; }
done

while read -r dll names; do
    [ -n "$dll" ] || continue
    base=${dll%.dll}
    {
        echo "LIBRARY $dll"
        echo "EXPORTS"
        for n in $names; do echo "  $n"; done
    } > "$out/$base.def"
    llvm-lib /def:"$out/$base.def" /machine:x64 /out:"$out/$base.lib" >/dev/null
done < "$src/imports.txt"

cxx=(clang++ --target=x86_64-pc-windows-msvc -std=c++17 -O2 -ffreestanding -fno-builtin -fno-exceptions -fno-rtti
     -mno-stack-arg-probe -Wall -Wextra -Werror)
for f in win_rt d3d11_tri d3d12_clear d3d12_tri d3d12_tiled; do
    "${cxx[@]}" -c "$src/$f.cpp" -o "$out/$f.obj"
done
link=(lld-link /nologo /entry:wdb_entry /subsystem:console /nodefaultlib)
"${link[@]}" /out:"$out/d3d11_tri.exe" "$out/d3d11_tri.obj" "$out/win_rt.obj" "$out/kernel32.lib" "$out/user32.lib" "$out/d3d11.lib"
"${link[@]}" /out:"$out/d3d12_clear.exe" "$out/d3d12_clear.obj" "$out/win_rt.obj" "$out/kernel32.lib" "$out/user32.lib" \
    "$out/d3d12.lib" "$out/dxgi.lib"
"${link[@]}" /out:"$out/d3d12_tri.exe" "$out/d3d12_tri.obj" "$out/win_rt.obj" "$out/kernel32.lib" "$out/user32.lib" \
    "$out/d3d12.lib" "$out/dxgi.lib"
"${link[@]}" /out:"$out/d3d12_tiled.exe" "$out/d3d12_tiled.obj" "$out/win_rt.obj" "$out/kernel32.lib" "$out/user32.lib" \
    "$out/d3d12.lib" "$out/dxgi.lib"
echo "make-d3d-win: $out/d3d11_tri.exe $out/d3d12_clear.exe $out/d3d12_tri.exe $out/d3d12_tiled.exe"
