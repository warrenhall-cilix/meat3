#!/bin/bash
# Frame generation on the second GPU (the Framenator tab): meat3's own programs and AMD's two DLLs, and on request the motion data
# files. Sourced by install.sh after packaging/baconator.sh, which has set SRC, GIT, OWNER, NO_DEPS, DESKTOP and bcn_fetch; not
# meant to be run by hand.
#
# Optional, like the layer: every failure is reported and the rest of the install carries on. Nothing that is installed and
# unchanged is downloaded or built again. The test hooks (MEAT3_FG_*) move the paths and the sources.
#   our programs   the kit packaging/build-fgkit.sh makes, from FG_KIT_URL with FG_KIT_SHA256; MEAT3_FG_PROGRAMS=<kit file> hands
#                  one in (its .sha256 beside it is checked when present). Without a kit: a native build of the Linux programs
#                  (the AMD generator's Windows programs need the kit).
#   AMD's DLLs     the signed loader and frame generation DLLs, from AMD's FidelityFX SDK on GitHub, checked by SHA-256.
#   motion data    d4r's release (meat3/core/mvfetch.py has its address and checksum); only with --framegen-motion or the button
#                  in the tab, never by itself: 176 MB.
FG_ROOT="${MEAT3_FG_ROOT:-/usr/local/lib/meat3-fg}"
FG_KIT_NUMBER=1
# The kit: a pre-release asset of the public repository (tag fg-kit-N; not v*, so the updater ignores it). To change it:
# build with packaging/build-fgkit.sh, publish, then set these two lines (the build prints the checksum).
FG_KIT_URL="${MEAT3_FG_KIT_URL:-${BCN_REPO_URL:-https://github.com/warrenhall-cilix/meat3}/releases/download/fg-kit-$FG_KIT_NUMBER/meat3-fg-$FG_KIT_NUMBER-x86_64.tar.gz}"
FG_KIT_SHA256="${MEAT3_FG_KIT_SHA256:-a4db1724b3da0c5b0b29c7b64e9142a38251db68d50e80e211235f18c7415c66}"
FG_AMD_URL="${MEAT3_FG_AMD_URL:-https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/raw/v2.4.0/Kits/FidelityFX/signedbin}"
FG_AMD_DLLS=("amd_fidelityfx_loader_dx12.dll e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb"
             "amd_fidelityfx_framegeneration_dx12.dll e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6")
FG_SYS="${MEAT3_FG_SYS:-/sys}"
# what a complete install has, below FG_ROOT; the native build makes only the first four
FG_LINUX=(twviewer fgbridge xpass fgh-above.js layers/libVkLayer_wdb_afr.so layers/VkLayer_wdb_afr_tw.json)
FG_WINDOWS=(curfix.exe fghelper/fghelper.exe motion/d4r/nvngx.dll)

fg_say() { echo "== Frame generation: $*"; }
fg_installed() { [[ -e "$FG_ROOT/STAMP" ]]; }
fg_have() { local f; for f in "$@"; do [[ -f "$FG_ROOT/$f" ]] || return 1; done; }
fg_sha() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }

# Discrete GPUs, counted as the Framenator tab counts them (meat3/core/baconator.py sysfs_gpus).
fg_gpu_count() {
    PYTHONPATH="$SRC" python3 -c 'import sys; from meat3.core.baconator import sysfs_gpus
print(sum(1 for g in sysfs_gpus(sys.argv[1]) if not g["integrated"]))' "$FG_SYS" 2>/dev/null || echo 0
}

# fg_wanted <auto|1|0>
fg_wanted() {
    case "$1" in 1) return 0 ;; 0) return 1 ;; esac
    if fg_installed; then fg_say "installed, updating it (--no-framegen to leave it alone)"; return 0; fi
    [[ "${DESKTOP:-1}" == 1 && "${MEAT3_FG_ARCH:-$(uname -m)}" == x86_64 ]] || return 1
    if [[ "$(fg_gpu_count)" -ge 2 ]]; then
        fg_say "two graphics cards found, installing it (--no-framegen to skip)"
        return 0
    fi
    return 1
}

# Libraries and programs the frame generation needs at run time. Installed even with --no-deps when missing and allowed
# (update.sh passes MEAT3_FG_DEPS=1): it asks the package manager only for what is not there.
fg_deps() {
    local miss=() lib
    for lib in libSDL2-2.0.so.0 libXext.so.6 libXrandr.so.2 libvulkan.so.1; do
        grep -qF "$lib" <<<"$(ldconfig -p 2>/dev/null)" || miss+=("$lib")   # no pipe: with pipefail an early grep exit kills ldconfig (141)
    done
    command -v bwrap >/dev/null || miss+=(bwrap)
    command -v vulkaninfo >/dev/null || miss+=(vulkaninfo)
    [[ ${#miss[@]} -eq 0 ]] && return 0
    if [[ "$NO_DEPS" == 1 && "${MEAT3_FG_DEPS:-0}" != 1 ]]; then
        echo "   missing: ${miss[*]} (not installed: --no-deps)"; return 0
    fi
    echo "   installing what it needs: ${miss[*]}"
    if command -v pacman >/dev/null; then sudo pacman -S --needed --noconfirm sdl2 libxext libxrandr vulkan-icd-loader bubblewrap vulkan-tools || true
    elif command -v apt-get >/dev/null; then sudo apt-get install -y libsdl2-2.0-0 libxext6 libxrandr2 libvulkan1 bubblewrap vulkan-tools || true
    elif command -v dnf >/dev/null; then sudo dnf install -y SDL2 libXext libXrandr vulkan-loader bubblewrap vulkan-tools || true
    else echo "   unknown distro: install SDL2, libXext, libXrandr, the Vulkan loader, bubblewrap and vulkan-tools yourself"; fi
}

# fg_unpack <kit file> <directory>: checks the kit and leaves its files in <directory>/meat3-fg-N. Nothing in it picks a path.
fg_unpack() {
    local kit="$1" to="$2" top f list long
    # listed once into variables: piping tar into head or grep -q gets tar killed by SIGPIPE, and with pipefail
    # (install.sh, fg-preflight.sh) that fails the check on Linux even for a good kit
    list="$(tar -tzf "$kit" 2>/dev/null)" || list=""
    long="$(tar -tvzf "$kit" 2>/dev/null)" || long=""
    top="${list%%$'\n'*}"; top="${top%%/*}"
    if [[ ! "$top" =~ ^meat3-fg-[0-9]+$ ]] || grep -qvE "^$top(/[A-Za-z0-9._+-]+)*/?\$" <<<"$list" || grep -q '^[lh]' <<<"$long"; then
        echo "   $kit is not a frame generation kit"; return 1
    fi
    tar -xzf "$kit" -C "$to" --no-same-owner --no-same-permissions || { echo "   cannot unpack $kit"; return 1; }
    if ! (cd "$to/$top" && sha256sum --quiet -c SHA256SUMS) >/dev/null 2>&1; then echo "   the files in $kit do not match its SHA256SUMS"; return 1; fi
    for f in "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"; do
        [[ -f "$to/$top/$f" ]] || { echo "   $kit has no $f"; return 1; }
    done
    FG_DIR="$to/$top"
}

# fg_put <directory with the files> <file>...: each one replaced atomically (a running game may have the old one open).
fg_put() {
    local from="$1" f mode; shift
    for f in "$@"; do
        mode=644; [[ -x "$from/$f" ]] && mode=755
        sudo install -d -m 755 "$(dirname "$FG_ROOT/$f")"
        sudo install -m "$mode" "$from/$f" "$FG_ROOT/$f.new"
        sudo mv -f "$FG_ROOT/$f.new" "$FG_ROOT/$f"
    done
}

fg_kit() {      # sets FG_KIND, FG_ID; fails when no kit could be had
    local tmp kit want got given=""
    tmp="$(mktemp -d)"; FG_TMP="$tmp"
    if [[ -n "${MEAT3_FG_PROGRAMS:-}" ]]; then
        given=1 kit="$MEAT3_FG_PROGRAMS"
        fg_say "the kit given in MEAT3_FG_PROGRAMS ($kit)"
        [[ -f "$kit" ]] || { echo "   no such file"; return 1; }
        if [[ -f "$kit.sha256" ]]; then
            want="$(awk 'NR==1 {print $1}' "$kit.sha256")"
            [[ "$want" == "$(fg_sha "$kit")" ]] || { echo "   it does not match its .sha256; not using it"; return 1; }
        fi
    else
        [[ "${MEAT3_FG_ARCH:-$(uname -m)}" == x86_64 ]] || { echo "   the kit is for x86_64 only"; return 1; }
        [[ -n "$FG_KIT_SHA256" ]] || { echo "   this version of meat3 names no kit yet"; return 1; }
        fg_say "downloading the kit of meat3's own programs (about 5 MB)"
        kit="$tmp/kit.tar.gz"
        bcn_fetch "$FG_KIT_URL" "$kit" || { echo "   could not download $FG_KIT_URL"; return 1; }
    fi
    got="$(fg_sha "$kit")"
    if [[ -z "$given" && "$got" != "$FG_KIT_SHA256" ]]; then echo "   the download's checksum is wrong; not using it"; return 1; fi
    if [[ "$(cut -d' ' -f1 "$FG_ROOT/STAMP" 2>/dev/null)" == "$got" ]] && fg_have "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"; then
        FG_KIND=kept FG_ID="$got"; return 0
    fi
    fg_unpack "$kit" "$tmp" || return 1
    fg_put "$FG_DIR" "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"
    sudo rm -rf "$FG_ROOT/licenses"; sudo cp -R "$FG_DIR/licenses" "$FG_ROOT/licenses"; sudo chmod -R a+rX "$FG_ROOT/licenses"
    FG_KIND=kit FG_ID="$got"
    [[ -n "$given" ]] && FG_KIND=given
    return 0
}

fg_native_deps() {
    [[ "$NO_DEPS" == 1 ]] && return 0
    command -v glslc >/dev/null && command -v g++ >/dev/null && command -v cmake >/dev/null && pkg-config --exists sdl2 x11 xext xrandr vulkan 2>/dev/null && return 0
    if command -v pacman >/dev/null; then sudo pacman -S --needed --noconfirm gcc cmake make pkgconf shaderc vulkan-headers vulkan-icd-loader sdl2 libx11 libxext libxrandr || true
    elif command -v apt-get >/dev/null; then sudo apt-get install -y g++ cmake make pkg-config glslc libvulkan-dev libsdl2-dev libx11-dev libxext-dev libxrandr-dev || true
    elif command -v dnf >/dev/null; then sudo dnf install -y gcc-c++ cmake make pkgconf glslc vulkan-headers vulkan-loader-devel SDL2-devel libX11-devel libXext-devel libXrandr-devel || true
    fi
}

# The Linux programs and the layer from this checkout. The AMD generator's Windows programs cannot be built here.
fg_native() {
    local tmp tree; tree="$(bcn_tree_id)"
    if [[ "$(cut -d' ' -f1 "$FG_ROOT/STAMP" 2>/dev/null)" == "native:$tree" && "$tree" != unknown ]] && fg_have "${FG_LINUX[@]}"; then
        echo "   sources unchanged since the last native build; keeping it"; FG_KIND=native FG_ID="native:$tree"; return 0
    fi
    fg_say "native build of the Linux programs"
    fg_native_deps
    tmp="$(mktemp -d)"; chmod 755 "$tmp"; FG_TMP2="$tmp"
    [[ $EUID -eq 0 && "$OWNER" != root ]] && chown "$OWNER" "$tmp"
    mkdir -p "$tmp/out/layers"
    if ! { bcn_as_owner bash "$SRC/wdb/tools/twviewer/build.sh" "$tmp/out" && bcn_as_owner bash "$SRC/wdb/tools/fgbridge/build.sh" "$tmp/out" \
           && bcn_as_owner cmake -S "$SRC/wdb" -B "$tmp/build" -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_TESTS=OFF -DWDB_BUILD_TOOLS=OFF \
           && bcn_as_owner cmake --build "$tmp/build" --target layer --parallel "${MEAT3_FG_JOBS:-6}"; } >"$tmp/log" 2>&1; then
        tail -n 15 "$tmp/log" | sed 's/^/   | /'
        echo "   native build failed"; return 1
    fi
    if ! cp "$(find "$tmp/build" -name libVkLayer_wdb_afr.so -type f -print -quit)" "$SRC/wdb/layer/VkLayer_wdb_afr_tw.json" "$tmp/out/layers/"; then
        echo "   native build produced no layer"; return 1
    fi
    cp "$SRC/wdb/tools/fgbridge/fgh-above.js" "$tmp/out/"
    fg_put "$tmp/out" "${FG_LINUX[@]}"
    FG_KIND=native FG_ID="native:$tree"
}

fg_amd() {
    local e name sum tmp
    sudo install -d -m 755 "$FG_ROOT/fghelper"
    for e in "${FG_AMD_DLLS[@]}"; do
        name="${e% *}" sum="${e#* }"
        [[ "$(fg_sha "$FG_ROOT/fghelper/$name")" == "$sum" ]] && continue
        tmp="$(mktemp)"
        if bcn_fetch "$FG_AMD_URL/$name" "$tmp" && [[ "$(fg_sha "$tmp")" == "$sum" ]]; then
            sudo install -m 644 "$tmp" "$FG_ROOT/fghelper/$name.new" && sudo mv -f "$FG_ROOT/fghelper/$name.new" "$FG_ROOT/fghelper/$name"
            echo "   AMD's $name: downloaded from AMD and checked"
        else
            echo "   AMD's $name: could not be downloaded (or its checksum was wrong) from $FG_AMD_URL"
            rm -f "$tmp"; return 1
        fi
        rm -f "$tmp"
    done
}

# fg_install <auto|1|0> <motion 0|1>: the whole block. Non-zero only when it was asked for explicitly and failed.
fg_install() {
    local want="$1" motion="${2:-0}" rc=0
    [[ "$motion" == 1 && "$want" == auto ]] && want=1
    fg_wanted "$want" || return 0
    FG_KIND="" FG_ID="" FG_TMP="" FG_TMP2=""
    [[ "$want" == 1 ]] && fg_say "installing it (asked for)"
    fg_deps
    if ! fg_kit; then
        if [[ -n "${MEAT3_FG_PROGRAMS:-}" ]]; then
            echo "   Frame generation was NOT installed: MEAT3_FG_PROGRAMS was given and was refused. Nothing else was tried."
            rc=1
        elif fg_installed && fg_have "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"; then
            echo "   keeping the programs that are installed"
        elif ! fg_native; then
            rc=1
        fi
    fi
    [[ -n "$FG_TMP" ]] && rm -rf "$FG_TMP"
    [[ -n "$FG_TMP2" ]] && rm -rf "$FG_TMP2"
    [[ -n "$FG_ID" ]] && echo "$FG_ID $FG_KIND" | sudo tee "$FG_ROOT/STAMP" >/dev/null
    fg_amd || rc=1
    if [[ "$motion" == 1 ]]; then
        (cd "$SRC" && sudo python3 -m meat3.framegen motion install --dest "$FG_ROOT/kit" ${MEAT3_FG_MOTION_ZIP:+--from "$MEAT3_FG_MOTION_ZIP"}) || rc=1
    fi
    if [[ $rc == 0 ]] && fg_have "${FG_LINUX[@]}" "${FG_WINDOWS[@]}"; then
        fg_say "installed in $FG_ROOT (${FG_KIND:-kept})"
    elif fg_have "${FG_LINUX[@]}"; then
        fg_say "installed in $FG_ROOT, PARTLY: meat3's own generator works, AMD's (FSR 4) does not. meat3 itself is unaffected."
        rc=1
    else
        fg_say "NOT installed. meat3 itself is unaffected; the Framenator tab says what is missing."
        rc=1
    fi
    [[ "$want" == 1 && $rc == 1 ]] && return 1
    return 0
}

# fg_uninstall [user]: the set, and the motion data files the tab put in that user's data folder.
fg_uninstall() {
    local home
    sudo rm -rf "$FG_ROOT"
    home="$(getent passwd "${1:-}" 2>/dev/null | cut -d: -f6)"
    if [[ -n "$home" && -d "$home/.local/share/meat3" ]]; then
        sudo rm -rf "$home/.local/share/meat3/fg-kit" "$home/.local/share/meat3/fg-kit-fsr" "$home/.local/share/meat3/fg-kit.stamp"
    fi
}
