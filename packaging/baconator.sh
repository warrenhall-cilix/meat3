#!/bin/bash
# Wendy's Double Baconator (the WDB Vulkan layer): build, install and remove. Sourced by install.sh, which has set
# SRC, GIT, VER, OWNER and NO_DEPS; not meant to be run by hand. See docs/baconator.md and wdb/docs/MEAT3.md section 6.
#
# The layer is optional: every failure here is reported and the rest of the install carries on, like the kmod block.
# Paths (and the test hooks that move them) default to the installer's system locations.
BCN_LIB_DIR="${MEAT3_BCN_LIB_DIR:-/usr/local/lib/meat3/wdb}"
BCN_MANIFEST_DIR="${MEAT3_BCN_MANIFEST_DIR:-/etc/vulkan/implicit_layer.d}"
BCN_SO_NAME=libVkLayer_wdb_afr.so
BCN_MANIFEST_NAME=VkLayer_wdb_afr.json
BCN_REPO_URL="${MEAT3_BCN_REPO_URL:-https://github.com/warrenhall-cilix/meat3}"
BCN_DRM="${MEAT3_BCN_DRM:-/sys/class/drm}"
BCN_SNIPER_IMAGE_NOTE="the Steam Runtime sniper SDK image (about 1 GB, pulled once)"

bcn_installed() { [[ -e "$BCN_LIB_DIR/$BCN_SO_NAME" || -e "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME" ]]; }

# AMD integrated GPUs (APUs), by PCI device id: the list the daemon uses (meat3/core/baconator.py _AMD_IGPU_IDS).
BCN_AMD_IGPU_IDS=" 0x164e 0x13c0 0x15bf 0x15c8 0x150e 0x1586 0x1681 0x1638 0x1636 0x163f "

# Number of discrete AMD display GPUs (PCI vendor 0x1002, class 0x03xxxx, not an APU's integrated one): the daemon
# never pairs an integrated GPU, so a Ryzen desktop with its iGPU on and one Radeon card must not count as two.
bcn_amd_gpu_count() {
    local n=0 d v c id
    for d in "$BCN_DRM"/card*/device; do
        [[ "$d" =~ /card[0-9]+/device$ ]] || continue       # not card0-DP-1 and friends
        v="$(cat "$d/vendor" 2>/dev/null || true)"
        c="$(cat "$d/class" 2>/dev/null || true)"
        id="$(tr 'A-F' 'a-f' <"$d/device" 2>/dev/null || true)"
        [[ "$v" == 0x1002 && "$c" == 0x03* ]] || continue
        [[ "$BCN_AMD_IGPU_IDS" == *" $id "* ]] && continue
        n=$((n + 1))
    done
    echo "$n"
}

# bcn_wanted <auto|1|0>: succeeds when the layer should be installed or updated now.
bcn_wanted() {
    case "$1" in
        1) return 0 ;;
        0) return 1 ;;
    esac
    if bcn_installed; then
        echo "== Wendy's Double Baconator: already installed, updating it"
        return 0
    fi
    if [[ "$(bcn_amd_gpu_count)" -ge 2 ]]; then
        echo "== Wendy's Double Baconator: two or more discrete AMD GPUs found, installing the layer (--no-baconator to skip)"
        return 0
    fi
    return 1
}

# The files under wdb/ decide whether a rebuild is needed: the git tree id of that directory, else "unknown".
bcn_tree_id() { "${GIT[@]}" rev-parse HEAD:wdb 2>/dev/null || echo unknown; }

bcn_stamp_matches() {
    local want="$1" have
    [[ "$want" != unknown && -e "$BCN_LIB_DIR/$BCN_SO_NAME" ]] || return 1
    have="$(cut -d' ' -f1 "$BCN_LIB_DIR/STAMP" 2>/dev/null || true)"
    [[ "$have" == "$want" ]]
}

bcn_is_elf() { [[ -f "$1" && "$(head -c 4 "$1" 2>/dev/null | od -An -tx1 | tr -d ' \n')" == 7f454c46 ]]; }

# Run a command as the checkout's owner when we are root (the update button), so that nothing the build writes into
# the checkout ends up root-owned.
bcn_as_owner() {
    if [[ $EUID -eq 0 && "$OWNER" != root ]]; then runuser -u "$OWNER" -- "$@"; else "$@"; fi
}

# ---- rung 1: container build -------------------------------------------------------------------------------------
# wdb/scripts/build-sniper.sh calls "docker" by name and passes --user uid:gid. For podman a shim named docker is put
# first on PATH: rootless podman needs --userns=keep-id so that the bind-mounted tree stays writable, and SELinux
# hosts need the label check off for the same mount.
bcn_container_tool() {
    local t
    for t in docker podman; do
        command -v "$t" >/dev/null 2>&1 && { echo "$t"; return 0; }
    done
    return 1
}

bcn_container_build() {      # sets BCN_SO on success
    local tool shim dir ver rc=0 root=0
    tool="$(bcn_container_tool)" || return 1
    echo "== Wendy's Double Baconator: container build with $tool ($BCN_SNIPER_IMAGE_NOTE)"
    dir="$(mktemp -d)"
    shim="$dir/bin"
    mkdir -p "$shim"
    if [[ "$tool" == podman ]]; then
        cat >"$shim/docker" <<'EOF'
#!/bin/sh
# meat3 installer shim: build-sniper.sh speaks docker, this host has podman.
if [ "$1" = run ]; then
    shift
    if [ "$(id -u)" != 0 ]; then set -- --userns=keep-id "$@"; fi
    exec podman run --security-opt label=disable "$@"
fi
exec podman "$@"
EOF
        chmod 755 "$shim/docker"
    fi
    ver="${VER:-unknown}"
    # Can this user talk to the engine? If not, run the build as root (docker group not set up) and hand the output back.
    if [[ $EUID -ne 0 ]] && ! "$tool" info >/dev/null 2>&1; then root=1; fi
    if [[ $root == 1 ]]; then
        sudo env "PATH=$shim:$PATH" "WDB_VERSION=$ver" "$SRC/wdb/scripts/build-sniper.sh" || rc=$?
        sudo chown -R "$(id -u):$(id -g)" "$SRC/wdb/build-sniper" "$SRC/wdb/dist" 2>/dev/null || true
    else
        # As root (the update button) the engine is reachable; nothing in the checkout may stay root-owned.
        env "PATH=$shim:$PATH" "WDB_VERSION=$ver" "$SRC/wdb/scripts/build-sniper.sh" || rc=$?
        if [[ $EUID -eq 0 && "$OWNER" != root ]]; then
            chown -R "$OWNER" "$SRC/wdb/build-sniper" "$SRC/wdb/dist" 2>/dev/null || true
        fi
    fi
    rm -rf "$dir"
    if [[ $rc -ne 0 ]]; then
        echo "   container build failed (exit $rc)"
        return 1
    fi
    BCN_SO="$SRC/wdb/build-sniper/$BCN_SO_NAME"
    bcn_is_elf "$BCN_SO" || { echo "   container build produced no library"; return 1; }
    BCN_KIND=container
}

# ---- rung 0: a layer the owner hands in: MEAT3_BCN_KIT=<kit tarball> or MEAT3_BCN_SO=<built library> --------------
# For a branch that is not a release (so rung 2 has no kit): the kit wdb/scripts/package.sh made (its .sha256 next to it
# is checked when present), or the library of a build tree (wdb/build*/.../libVkLayer_wdb_afr.so). Only that one member
# is taken from a kit; nothing in the archive picks a path.
bcn_local() {      # sets BCN_SO on success
    local tmp member want got
    if [[ -n "${MEAT3_BCN_SO:-}" ]]; then
        if bcn_is_elf "$MEAT3_BCN_SO"; then
            echo "== Wendy's Double Baconator: the library given in MEAT3_BCN_SO ($MEAT3_BCN_SO)"
            BCN_SO="$MEAT3_BCN_SO" BCN_KIND=given; return 0
        fi
        echo "   MEAT3_BCN_SO=$MEAT3_BCN_SO is not an ELF library"; return 1
    fi
    [[ -n "${MEAT3_BCN_KIT:-}" ]] || return 1
    if [[ ! -f "$MEAT3_BCN_KIT" ]]; then echo "   MEAT3_BCN_KIT=$MEAT3_BCN_KIT: no such file"; return 1; fi
    echo "== Wendy's Double Baconator: the kit given in MEAT3_BCN_KIT ($MEAT3_BCN_KIT)"
    if [[ -f "$MEAT3_BCN_KIT.sha256" ]]; then
        want="$(awk 'NR==1 {print $1}' "$MEAT3_BCN_KIT.sha256")"
        got="$(sha256sum "$MEAT3_BCN_KIT" 2>/dev/null | awk '{print $1}')"
        if [[ "$want" != "$got" ]]; then echo "   checksum of $MEAT3_BCN_KIT does not match its .sha256; not using it"; return 1; fi
    fi
    tmp="$(mktemp -d)"
    member="$(tar -tzf "$MEAT3_BCN_KIT" 2>/dev/null | grep -E "^wdb-[A-Za-z0-9._+-]+-x86_64/lib/$BCN_SO_NAME\$" | head -n 1 || true)"
    if [[ -z "$member" ]] || ! tar -xzOf "$MEAT3_BCN_KIT" "$member" >"$tmp/$BCN_SO_NAME" 2>/dev/null || ! bcn_is_elf "$tmp/$BCN_SO_NAME"; then
        echo "   $MEAT3_BCN_KIT has no usable $BCN_SO_NAME"
        rm -rf "$tmp"; return 1
    fi
    BCN_SO="$tmp/$BCN_SO_NAME" BCN_TMP="$tmp" BCN_KIND=kit
}

# bcn_given_refused: prints the stop message for a library or kit the owner GAVE and that bcn_local refused. A given layer is never
# replaced by a build of the installer's own choosing (a natively built library may not load inside Steam's runtime).
bcn_given_refused() {
    local v="MEAT3_BCN_KIT"
    [[ -n "${MEAT3_BCN_SO:-}" ]] && v="MEAT3_BCN_SO"
    echo "   Wendy's Double Baconator was NOT installed: $v was given and was refused (see above)."
    echo "   Nothing else was tried: no container build, no native build. Fix the path or the checksum file, or unset $v"
    echo "   to let the installer build the layer itself."
}

# bcn_preflight <auto|1|0>: for install.sh, before it changes anything. Succeeds when nothing was given or the given layer is usable.
bcn_preflight() {
    local out rc=0
    [[ "$1" == 0 || -z "${MEAT3_BCN_KIT:-}${MEAT3_BCN_SO:-}" ]] && return 0
    out="$( bcn_local 2>&1; r=$?; [[ -n "${BCN_TMP:-}" ]] && rm -rf "$BCN_TMP"; exit "$r" )" || rc=$?
    [[ $rc -eq 0 ]] && return 0
    printf '%s\n' "$out"
    bcn_given_refused
    return 1
}

# ---- rung 2: the kit from the GitHub release of this version -----------------------------------------------------
bcn_fetch() {      # bcn_fetch URL FILE
    if command -v curl >/dev/null 2>&1; then curl -fsSL --max-time 300 -o "$2" "$1"
    elif command -v wget >/dev/null 2>&1; then wget -q -T 300 -O "$2" "$1"
    else return 1; fi
}

bcn_prebuilt() {      # sets BCN_SO on success
    local tag base kit tmp member want got
    [[ "${MEAT3_BCN_ARCH:-$(uname -m)}" == x86_64 ]] || { echo "   prebuilt kit is x86_64 only"; return 1; }
    tag="$("${GIT[@]}" describe --exact-match --tags --match 'v*.*.*' HEAD 2>/dev/null || true)"
    if [[ -z "$tag" ]]; then
        echo "   this checkout is not at a release tag (${VER:-unknown}), so there is no matching prebuilt kit"
        return 1
    fi
    echo "== Wendy's Double Baconator: prebuilt kit from release $tag"
    tmp="$(mktemp -d)"
    base="$BCN_REPO_URL/releases/download/$tag"
    kit="wdb-$tag-x86_64.tar.gz"
    if ! bcn_fetch "$base/$kit" "$tmp/$kit" || ! bcn_fetch "$base/$kit.sha256" "$tmp/$kit.sha256"; then
        echo "   could not download $kit and its checksum from $base"
        rm -rf "$tmp"; return 1
    fi
    want="$(awk 'NR==1 {print $1}' "$tmp/$kit.sha256")"
    got="$(sha256sum "$tmp/$kit" 2>/dev/null | awk '{print $1}')"
    if [[ ! "$want" =~ ^[0-9a-f]{64}$ || "$want" != "$got" ]]; then
        echo "   checksum of $kit does not match; not using it"
        rm -rf "$tmp"; return 1
    fi
    # One named member, written to a file of our choosing: nothing in the archive picks a path.
    member="$(tar -tzf "$tmp/$kit" 2>/dev/null | grep -E "^wdb-[A-Za-z0-9._+-]+-x86_64/lib/$BCN_SO_NAME\$" | head -n 1 || true)"
    if [[ -z "$member" ]] || ! tar -xzOf "$tmp/$kit" "$member" >"$tmp/$BCN_SO_NAME" 2>/dev/null || ! bcn_is_elf "$tmp/$BCN_SO_NAME"; then
        echo "   $kit has no usable $BCN_SO_NAME"
        rm -rf "$tmp"; return 1
    fi
    BCN_SO="$tmp/$BCN_SO_NAME"
    BCN_TMP="$tmp"
    BCN_KIND=prebuilt
}

# ---- rung 3: native build ----------------------------------------------------------------------------------------
bcn_native_deps() {
    [[ $NO_DEPS == 1 ]] && return 0
    command -v cmake >/dev/null && command -v g++ >/dev/null && command -v make >/dev/null && return 0
    if command -v pacman >/dev/null; then sudo pacman -S --needed --noconfirm cmake gcc make
    elif command -v apt-get >/dev/null; then sudo apt-get install -y cmake g++ make || true
    elif command -v dnf >/dev/null; then sudo dnf install -y cmake gcc-c++ make libstdc++-static || true
    else echo "   unknown distro: install cmake, make and a C++20 compiler (g++ 10 or newer) yourself"; fi
}

bcn_native() {      # sets BCN_SO on success
    local tmp glibc
    echo "== Wendy's Double Baconator: native build"
    echo "   WARNING: a native build links this machine's glibc. It works for native Vulkan programs and for Proton"
    echo "   outside Steam's container, but may not load inside the Steam Linux Runtime (glibc 2.31). For Steam"
    echo "   games install docker or podman and run: ./packaging/install.sh --baconator"
    bcn_native_deps
    if ! command -v cmake >/dev/null || ! command -v g++ >/dev/null; then
        echo "   cmake and a C++ compiler are needed for a native build"
        return 1
    fi
    tmp="$(mktemp -d)"
    chmod 755 "$tmp"
    [[ $EUID -eq 0 && "$OWNER" != root ]] && chown "$OWNER" "$tmp"
    if ! bcn_as_owner cmake -S "$SRC/wdb" -B "$tmp/build" -DCMAKE_BUILD_TYPE=Release -DWDB_BUILD_TESTS=OFF -DWDB_BUILD_TOOLS=OFF >"$tmp/log" 2>&1 \
       || ! bcn_as_owner cmake --build "$tmp/build" --target layer --parallel >>"$tmp/log" 2>&1; then
        tail -n 20 "$tmp/log" | sed 's/^/   | /'
        echo "   native build failed"
        rm -rf "$tmp"; return 1
    fi
    BCN_SO="$(find "$tmp/build" -name "$BCN_SO_NAME" -type f | head -n 1)"
    if ! bcn_is_elf "${BCN_SO:-}"; then echo "   native build produced no library"; rm -rf "$tmp"; return 1; fi
    # The glibc ceiling cannot be 2.31 here; the other rules (exports, NEEDED, no libstdc++) still hold.
    # sed reads all of ldd's output: with head, ldd can die of SIGPIPE, pipefail then fails the pipeline and the
    # "|| echo" fallback was appended to the version ("2.41" and "99.0" on two lines: a ceiling nothing passes)
    glibc="$(ldd --version 2>/dev/null | sed -n '1s/.* \([0-9][0-9]*\.[0-9][0-9]*\)$/\1/p' || true)"
    [[ -n "$glibc" ]] || glibc=99.0
    if ! WDB_GLIBC_CEILING="$glibc" "$SRC/wdb/scripts/check-abi.sh" "$BCN_SO" >"$tmp/abi" 2>&1; then
        tail -n 8 "$tmp/abi" | sed 's/^/   | /'
        echo "   the native library breaks the layer's ABI rules; not installing it"
        rm -rf "$tmp"; return 1
    fi
    BCN_TMP="$tmp"
    BCN_KIND=native
}

# ---- install -----------------------------------------------------------------------------------------------------
# Library first, manifest second: the loader never sees a manifest without its library. Both are replaced atomically
# (a running game may have the old library mapped).
bcn_write_files() {      # bcn_write_files <so>
    local so="$1" lib="$BCN_LIB_DIR/$BCN_SO_NAME" esc tmpm
    local tpl="$SRC/wdb/layer/$BCN_MANIFEST_NAME.in"
    [[ -f "$tpl" ]] || { echo "   $tpl is missing"; return 1; }
    esc="$(printf '%s' "$lib" | sed 's/[\\|&]/\\&/g')"
    tmpm="$(mktemp)"
    sed "s|@WDB_LIBRARY_PATH@|$esc|" "$tpl" >"$tmpm"
    if command -v python3 >/dev/null 2>&1 && ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$tmpm" 2>/dev/null; then
        echo "   the manifest did not come out as valid JSON"; rm -f "$tmpm"; return 1
    fi
    sudo install -d -m 755 "$BCN_LIB_DIR" "$BCN_MANIFEST_DIR"
    sudo install -m 755 "$so" "$lib.new"
    sudo mv -f "$lib.new" "$lib"
    sudo install -m 644 "$tmpm" "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME.new"
    sudo mv -f "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME.new" "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME"
    rm -f "$tmpm"
}

# bcn_install <auto|1|0>: the whole block. Returns non-zero only when the layer was asked for explicitly and failed.
bcn_install() {
    local want="$1" tree given
    bcn_wanted "$want" || return 0
    BCN_SO="" BCN_KIND="" BCN_TMP=""
    tree="$(bcn_tree_id)"
    if [[ "$want" == auto && -z "${MEAT3_BCN_KIT:-}${MEAT3_BCN_SO:-}" ]] && bcn_stamp_matches "$tree"; then
        echo "   layer sources unchanged since the last build; keeping $BCN_LIB_DIR/$BCN_SO_NAME"
        bcn_write_files "$BCN_LIB_DIR/$BCN_SO_NAME" || true     # keeps the manifest in step with the library path
        return 0
    fi
    if [[ ! -d "$SRC/wdb" ]]; then echo "   no wdb/ directory in $SRC"; return 1; fi
    given=""
    [[ -n "${MEAT3_BCN_KIT:-}${MEAT3_BCN_SO:-}" ]] && given=1
    # A layer the owner GAVE is used or the install of the layer stops: never a container or native build of the installer's choosing.
    if [[ -n "$given" ]] && ! bcn_local; then
        [[ -n "${BCN_TMP:-}" ]] && rm -rf "$BCN_TMP"
        bcn_given_refused
        return 1
    fi
    if [[ -n "$given" ]] || bcn_container_build || bcn_prebuilt || bcn_native; then
        if bcn_write_files "$BCN_SO"; then
            echo "$tree $BCN_KIND" | sudo tee "$BCN_LIB_DIR/STAMP" >/dev/null
            echo "== Wendy's Double Baconator: installed ($BCN_KIND build)"
            echo "   library  $BCN_LIB_DIR/$BCN_SO_NAME"
            echo "   manifest $BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME"
            echo "   It stays inert until a game starts with WDB_ENABLE=1, and the master switch is Off until you turn it"
            echo "   on (meat3-baconator on, or the switch in the app). Check it with: meat3-baconator doctor"
            [[ -n "${BCN_TMP:-}" ]] && rm -rf "$BCN_TMP"
            return 0
        fi
    fi
    [[ -n "${BCN_TMP:-}" ]] && rm -rf "$BCN_TMP"
    echo "   Wendy's Double Baconator was NOT installed. meat3 itself is unaffected."
    echo "   Install docker or podman and run ./packaging/install.sh --baconator to try the container build."
    [[ "$want" == 1 || -n "$given" ]] && return 1
    return 0
}

bcn_uninstall() {
    sudo rm -f "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME" "$BCN_MANIFEST_DIR/$BCN_MANIFEST_NAME.new"     # manifest first
    sudo rm -rf "$BCN_LIB_DIR"
    sudo rmdir "$(dirname "$BCN_LIB_DIR")" 2>/dev/null || true
}
