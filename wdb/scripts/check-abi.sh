#!/usr/bin/env bash
# Assert the layer .so and the shipped tools keep to their ABI contract.
# Layer .so: exactly three exported symbols, no relocations against its own exported entry points,
# glibc-family NEEDED only and no libm (the layer does its own maths: a new NEEDED entry in the game process is a
# contract change), GLIBC_ symbol versions within the ceiling, no libstdc++/libgcc_s dependency.
# Executables: the same NEEDED / version rules (libm allowed), and libvulkan must NOT be NEEDED (they dlopen it).
# Usage: check-abi.sh [path/to/libVkLayer_wdb_afr.so [executable...]]
# Env:   WDB_GLIBC_CEILING (default 2.31, the Steam Linux Runtime sniper glibc)
set -euo pipefail

so=${1:-build-sniper/libVkLayer_wdb_afr.so}
shift || true
ceiling=${WDB_GLIBC_CEILING:-2.31}
fail=0

die() { echo "FAIL: $*" >&2; fail=1; }

# NEEDED libraries (glibc family only) and versioned symbol requirements (GLIBC_ <= ceiling,
# no GLIBCXX/CXXABI/GCC_) for one ELF file. <kind>: layer (libm not allowed) or exe.
check_needed_and_versions() {
  local f=$1 kind=$2 needed lib verneeds max top
  needed=$(readelf -d "$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
  for lib in $needed; do
    case $lib in
      libc.so.6|libdl.so.2|libpthread.so.0|librt.so.1|ld-linux-x86-64.so.2) ;;
      libm.so.6) [ "$kind" = exe ] || die "$f: libm is NEEDED (the layer must not link libm; use integer or own maths)" ;;
      libvulkan.so*) die "$f: libvulkan is NEEDED (must be dlopen'd): $lib" ;;
      *) die "$f: unexpected NEEDED library: $lib" ;;
    esac
  done
  echo "ok   needed: $(echo "$needed" | tr '\n' ' ')"

  verneeds=$(readelf -V "$f" | grep -oE '(GLIBC|GLIBCXX|CXXABI|GCC)_[0-9.]+' | sort -u || true)
  if echo "$verneeds" | grep -qE '^(GLIBCXX|CXXABI|GCC)_'; then
    die "$f: libstdc++/libgcc symbol versions required: $(echo "$verneeds" | grep -E '^(GLIBCXX|CXXABI|GCC)_' | tr '\n' ' ')"
  fi
  max=$(echo "$verneeds" | sed -n 's/^GLIBC_//p' | sort -V | tail -1)
  if [ -n "$max" ]; then
    top=$(printf '%s\n%s\n' "$max" "$ceiling" | sort -V | tail -1)
    if [ "$top" != "$ceiling" ]; then
      die "$f: max GLIBC_$max exceeds ceiling GLIBC_$ceiling"
    else
      echo "ok   max GLIBC_$max <= GLIBC_$ceiling"
    fi
  else
    echo "ok   no GLIBC_ version requirements"
  fi
}

[ -f "$so" ] || { echo "FAIL: $so not found" >&2; exit 2; }
echo "check-abi: $so (glibc ceiling $ceiling)"

# 1. Exported symbols.
expected=$(printf '%s\n' vkGetDeviceProcAddr vkGetInstanceProcAddr vkNegotiateLoaderLayerInterfaceVersion)
actual=$(nm -D --defined-only "$so" | awk '{print $NF}' | sed 's/@.*//' | LC_ALL=C sort -u)
if [ "$actual" = "$expected" ]; then
  echo "ok   exports: $(echo "$actual" | tr '\n' ' ')"
else
  die "exported symbols differ. expected:"$'\n'"$expected"$'\n'"got:"$'\n'"$actual"
fi

# 2. The layer must never reference its own exported entry points through the GOT/PLT: when the app
# links libvulkan.so.1 directly those bind to the loader's trampolines and vkCreateInstance
# self-deadlocks in the loader.
if readelf -rW "$so" | grep -E 'vk(GetInstanceProcAddr|GetDeviceProcAddr|NegotiateLoaderLayerInterfaceVersion)'; then
  die "layer has dynamic relocations against its own exported entry points"
else
  echo "ok   no self-relocations on exported entry points"
fi

# 3. NEEDED and symbol versions.
check_needed_and_versions "$so" layer

# 4. Shipped executables.
for exe in "$@"; do
  echo "check-abi: $exe"
  [ -f "$exe" ] || { die "$exe not found"; continue; }
  check_needed_and_versions "$exe" exe
done

if [ "$fail" -eq 0 ]; then
  echo "check-abi: PASS"
else
  echo "check-abi: FAIL" >&2
  exit 1
fi
