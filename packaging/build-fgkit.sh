#!/bin/bash
# Builds the kit of meat3's own frame generation programs that packaging/framegen.sh installs: dist/meat3-fg-<n>-x86_64.tar.gz.
# Run on any machine with docker, from anywhere:  packaging/build-fgkit.sh
#   Linux programs and the Vulkan layer: Steam Runtime sniper SDK (glibc 2.31), so they run on every current distribution.
#   Windows programs and shaders: Debian with mingw-w64, taken from a dated package snapshot.
#   motion/d4r/nvngx.dll: d4r's NGX shim (GPL-3.0) from the commit its 0.1.5 release was built from, with our patch
#     (wdb/tools/sn2-kits/d4r/0001-wdb-mv-tap.patch). Its complete source goes into dist/meat3-fg-<n>-d4r-source.tar.gz, which has
#     to be published next to the kit. It holds no NVIDIA code.
# Both images are pinned by digest and nothing carries a time stamp: the same commit gives the same file, byte for byte.
# The kit holds no AMD and no NVIDIA file. Nothing is published by this script.
# Env: FGKIT_JOBS (default 6), FGKIT_OUT (default <repo>/dist)
#      FGKIT_DENY (required): a file of words, one per line, kept outside the repository (people's names, host names...). The
#      kit is refused if any of its files holds one as a whole word (ASCII or UTF-16, any case) or a home folder path.
set -euo pipefail

KIT_NUMBER=1                 # raise it with every published kit, together with the values in packaging/framegen.sh
SNIPER=registry.gitlab.steamos.cloud/steamrt/sniper/sdk@sha256:ee829e4437aa6470b1c094ce52b99f4723ac4b32ccd0c8e13e8750a9949d728c
DEBIAN=debian@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0      # trixie-slim, 2026-11-23
SNAPSHOT=20261123T000000Z
D4R_URL=https://github.com/countervolts/d4r
D4R_COMMIT=0e851b7f904f1c3b1bb7d3f281d140ee53899422    # "release: prepare 0.1.5"; the tag v0.1.5 itself lacks the shim's source

NAME=meat3-fg-$KIT_NUMBER
JOBS="${FGKIT_JOBS:-6}"
if [[ "${1:-}" != --inner-* ]] && [[ ! -s "${FGKIT_DENY:-}" ]]; then
    echo "FGKIT_DENY must name a non-empty file of words that may not be in the kit (see the top of this script)" >&2; exit 2
fi

# ------------------------------------------------------------------------------------------------ inside the containers
case "${1:-}" in
--inner-linux)      # wdb/ is /src, as in wdb/scripts/build-sniper.sh: the layer then comes out byte for byte as the release's
    cmake -S /src -B /tmp/layer -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_TESTS=OFF -DWDB_BUILD_TOOLS=OFF >/dev/null
    cmake --build /tmp/layer --target layer --parallel "$JOBS" >/tmp/layer.log || { tail -n 40 /tmp/layer.log; exit 1; }
    export LDFLAGS="-static-libstdc++ -static-libgcc -s"
    TW_SPV_DIR=/out/shaders bash /src/tools/twviewer/build.sh /tmp/tw
    bash /src/tools/fgbridge/build.sh /tmp/br
    strip /tmp/br/xpass
    /src/scripts/check-abi.sh /tmp/layer/libVkLayer_wdb_afr.so
    for f in /tmp/tw/twviewer /tmp/br/fgbridge /tmp/br/xpass; do
        echo "$(basename "$f"): needs $(readelf -d "$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
        if grep -qE 'GLIBCXX_[0-9.]+' <<<"$(readelf -V "$f")"; then echo "$f needs a libstdc++" >&2; exit 1; fi
        top="$(readelf -V "$f" | sed -n 's/.*GLIBC_\([0-9.]*\).*/\1/p' | sort -V | tail -n 1)"
        [[ "$(printf '%s\n2.31\n' "$top" | sort -V | tail -n 1)" == 2.31 ]] || { echo "$f needs glibc $top" >&2; exit 1; }
    done
    install -m 755 /tmp/layer/libVkLayer_wdb_afr.so /tmp/tw/twviewer /tmp/br/fgbridge /tmp/br/xpass /out/linux/
    exit 0 ;;
--inner-windows)    # the repository is /repo; d4r is built in /src, the path its release was built in (clang-cl names hash it)
    TW_SHADERS_ONLY=1 bash /repo/wdb/tools/twviewer/build.sh /out/shaders
    # --no-insert-timestamp: the linker's time stamps are the only thing that differs between two builds
    OUT=/out/windows CXX_FLAGS=-Wl,--no-insert-timestamp sh /repo/wdb/tools/fghelper/build.sh --here
    OUT=/out/windows CXX_FLAGS=-Wl,--no-insert-timestamp sh /repo/wdb/tools/curfix/build.sh --here
    cp -r /d4r /src && cd /src
    printf '#!/bin/sh\nexec x86_64-w64-mingw32-g++-posix "$@" -Wl,--no-insert-timestamp\n' >/tmp/cxx && chmod 755 /tmp/cxx
    MINGW_CXX=/tmp/cxx CLANG_CL="clang-cl" bash scripts/build_d4r_nvngx_shim.sh >/tmp/d4r.log 2>&1 || { tail -n 40 /tmp/d4r.log; exit 1; }
    install -m 644 build/d4r_nvngx.dll /out/windows/nvngx.dll
    exit 0 ;;
--inner-pack)      # inner-pack <time of the commit>
    cd /out/stage
    pack() { tar --sort=name --format=ustar --mtime="@$2" --owner=0 --group=0 --numeric-owner -cf - "$1" | gzip -9n >"/out/$1.tar.gz"; }
    ( cd "$NAME" && find . -type f | LC_ALL=C sort | xargs sha256sum ) >/tmp/sums && mv /tmp/sums "$NAME/SHA256SUMS"
    pack "$NAME" "$2"; pack "$NAME-d4r-source" "$2"
    exit 0 ;;
esac

# ------------------------------------------------------------------------------------------------ on the build machine
REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${FGKIT_OUT:-$REPO/dist}"; mkdir -p "$OUT"
WORK="$(mktemp -d "$OUT/.fgkit.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK"/{shaders,windows,linux,image} "$WORK/stage/$NAME"/{layers,fghelper,motion/d4r,licenses/d4r}
if [[ -n "$(git -C "$REPO" status --porcelain -- wdb packaging/build-fgkit.sh)" ]]; then
    echo "build-fgkit: WARNING: wdb/ or this script has uncommitted changes; do not publish this kit" >&2
    DIRTY=-dirty
fi
COMMIT="$(git -C "$REPO" log -1 --format=%h --abbrev=12 -- wdb packaging/build-fgkit.sh)${DIRTY:-}"
TIME="$(git -C "$REPO" log -1 --format=%ct -- wdb packaging/build-fgkit.sh)"

cat >"$WORK/image/Dockerfile" <<EOF2
FROM $DEBIAN
RUN rm -f /etc/apt/sources.list.d/* && echo 'deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/$SNAPSHOT trixie main' >/etc/apt/sources.list \\
 && apt-get -o Acquire::Retries=5 update && DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::Retries=5 install -y --no-install-recommends \\
    g++-mingw-w64-x86-64 binutils-mingw-w64-x86-64 clang lld glslang-tools glslc libvulkan-dev python3 \\
 && rm -rf /var/lib/apt/lists/* && ln -s /usr/bin/clang /usr/local/bin/clang-cl
EOF2
echo "== tools (Debian $SNAPSHOT)"
docker build -q -t "meat3-fgkit:$SNAPSHOT" "$WORK/image" >/dev/null

echo "== d4r source, commit ${D4R_COMMIT:0:7}, with our patch"
git init -q "$WORK/d4r"
git -C "$WORK/d4r" fetch -q --depth 1 "$D4R_URL" "$D4R_COMMIT"
git -C "$WORK/d4r" -c advice.detachedHead=false checkout -q FETCH_HEAD
PATCH="$REPO/wdb/tools/sn2-kits/d4r/0001-wdb-mv-tap.patch"
git -C "$WORK/d4r" apply "$PATCH"
rm -rf "$WORK/d4r/.git"
cp -R "$WORK/d4r" "$WORK/stage/$NAME-d4r-source"

echo "== shaders, Windows programs, d4r shim"
docker run --rm --network none -e HOME=/tmp -v "$REPO:/repo:ro" -v "$WORK/d4r:/d4r:ro" -v "$WORK:/out" "meat3-fgkit:$SNAPSHOT" \
    bash /repo/packaging/build-fgkit.sh --inner-windows
echo "== Linux programs and the layer (Steam Runtime sniper)"
docker run --rm --network none --platform linux/amd64 -e HOME=/tmp -e "FGKIT_JOBS=$JOBS" -v "$REPO/wdb:/src:ro" -v "$REPO/packaging/build-fgkit.sh:/build.sh:ro" \
    -v "$WORK:/out" "$SNIPER" bash /build.sh --inner-linux

P="$WORK/stage/$NAME"
install -m 755 "$WORK"/linux/{twviewer,fgbridge,xpass} "$P/"
install -m 755 "$WORK/linux/libVkLayer_wdb_afr.so" "$P/layers/"
install -m 644 "$REPO/wdb/layer/VkLayer_wdb_afr_tw.json" "$P/layers/"
install -m 644 "$REPO/wdb/tools/fgbridge/fgh-above.js" "$WORK/windows/curfix.exe" "$P/"
install -m 644 "$WORK/windows/fghelper.exe" "$P/fghelper/"
install -m 644 "$WORK/windows/nvngx.dll" "$P/motion/d4r/"
install -m 644 "$REPO/wdb/LICENSE" "$P/licenses/LICENSE"
install -m 644 "$REPO/wdb/NOTICE" "$P/licenses/NOTICE"
install -m 644 "$WORK/d4r/LICENSE" "$PATCH" "$P/licenses/d4r/"
cat >"$P/licenses/d4r/SOURCE.txt" <<EOF2
motion/d4r/nvngx.dll is d4r's NGX shim, changed by the meat3 project (it also records the game's motion vectors and depth).
Licence: GNU GPL version 3 only (LICENSE in this folder). It contains no NVIDIA code.
Source: $D4R_URL commit $D4R_COMMIT
with 0001-wdb-mv-tap.patch (in this folder) applied. The complete patched source is published next to this kit as
$NAME-d4r-source.tar.gz. Build: packaging/build-fgkit.sh in https://github.com/warrenhall-cilix/meat3
EOF2
printf 'kit %s\nsource %s\n' "$KIT_NUMBER" "$COMMIT" >"$P/VERSION"

echo "== checking the kit for names and home folders"
python3 - "$FGKIT_DENY" "$P" <<'PY'
import os, re, sys
words = [w.strip().lower() for w in open(sys.argv[1], encoding="utf-8") if w.strip() and not w.startswith("#")]
pats = [re.compile(rb"(?<![a-z0-9])" + re.escape(w.encode()) + rb"(?![a-z0-9])") for w in words]
pats16 = [re.compile(re.escape(w.encode("utf-16-le"))) for w in words]
home = re.compile(rb"/home/[a-z_][a-z0-9_-]*/|/Users/[A-Za-z]|[A-Z]:\\Users\\[A-Za-z]")
bad = 0
for root, _, files in os.walk(sys.argv[2]):
    for f in files:
        p = os.path.join(root, f)
        b = open(p, "rb").read()
        low = b.lower()
        hits = [words[i] for i, r in enumerate(pats) if r.search(low)] + [words[i] for i, r in enumerate(pats16) if r.search(low)]
        m = home.search(b)
        if hits or m:
            bad += 1
            print(f"   {os.path.relpath(p, sys.argv[2])}: " + ", ".join(sorted(set(f"word #{words.index(h) + 1}" for h in hits)) +
                                                          ([f"home path {m.group().decode('latin-1')!r}"] if m else [])))
print(f"   {'REFUSED' if bad else 'clean'}: {bad} file(s) with a listed word or a home folder")
sys.exit(1 if bad else 0)
PY

echo "== packing"
docker run --rm --network none -v "$REPO:/src:ro" -v "$WORK:/out" "meat3-fgkit:$SNAPSHOT" bash /src/packaging/build-fgkit.sh --inner-pack "$TIME"
for f in "$NAME" "$NAME-d4r-source"; do
    if command -v sha256sum >/dev/null; then sum="$(sha256sum "$WORK/$f.tar.gz" | cut -d' ' -f1)"; else sum="$(shasum -a 256 "$WORK/$f.tar.gz" | cut -d' ' -f1)"; fi
    out="$f.tar.gz"; [[ "$f" == "$NAME" ]] && out="$f-x86_64.tar.gz"
    mv -f "$WORK/$f.tar.gz" "$OUT/$out"
    echo "$sum  $out" >"$OUT/$out.sha256"
    echo "$OUT/$out  $(wc -c <"$OUT/$out" | tr -d ' ') bytes  sha256 $sum"
done
