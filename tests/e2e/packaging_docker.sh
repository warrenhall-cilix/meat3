#!/bin/bash
# End-to-end test of the installer and the Arch package on real Linux, in Docker. Run on a dev machine from anywhere:
#   tests/e2e/packaging_docker.sh [debian|debian-root|arch|workflow|citests|all]      (default: all)
# debian    packaging/install.sh in a Debian stable container with no container tool, so the layer is built natively:
#           paths, launchers, config, group, daemon --once, meat3-baconator doctor, the Vulkan loader (lavapipe) with
#           and without WDB_ENABLE=1, a second run, packaging/update.sh from a git checkout (also as root, as the update
#           button runs it), --uninstall leaving nothing it installed.
# arch      makepkg from packaging/arch/PKGBUILD as a non-root user with and without a prebuilt layer, namcap, pacman -U,
#           the same path checks, the install scriptlet's messages, pacman -R. The image is linux/amd64 (Arch has no
#           official arm64 image), so on an arm64 Mac it runs under emulation.
# citests   the workflow's test step in a bare Arch container (python, git, sudo only), run as an unprivileged user.
# workflow  actionlint on .github/workflows/release.yml, and a check that the kit and library names the workflow and the
#           PKGBUILD expect are what wdb/scripts/package.sh and build-sniper.sh produce (reads wdb/dist/ when present).
# Env: E2E_FG_AMD=<folder with AMD's two signed DLLs>, E2E_FG_D4R=<d4r-0.1.5-linux.zip> for the frame generation case
# Env: E2E_KEEP=1 keeps the work directory; E2E_LAYER_SO=path uses that x86_64 ELF as the "prebuilt" layer in the arch case
#      (default: a stand-in ELF built in the container); E2E_LOG=dir writes the container logs there.
# The container sees a copy of the working tree (uncommitted changes included), never the tree itself. systemctl is a
# stub that logs its calls: a container has no init system to talk to.
# shellcheck disable=SC2015,SC2086,SC2024,SC2012,SC2016,SC2329   # the A && ok || bad idiom is deliberate; $LAUNCHERS is a word list; sudo -b detaches
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"

# ============================================================================================ inside the containers
if [[ "${1:-}" == --inner-debian || "${1:-}" == --inner-arch ]]; then
    PASS=0 FAIL=0
    ok()  { PASS=$((PASS + 1)); echo "  ok    $*"; }
    bad() { FAIL=$((FAIL + 1)); echo "  FAIL  $*"; }
    check() { local what="$1"; shift; if "$@" >/dev/null 2>&1; then ok "$what"; else bad "$what"; fi; }
    has() { grep -qE -- "$2" "$1" 2>/dev/null; }                     # has FILE REGEX
    skipped() { echo "  skip  $*"; [[ "${E2E_ALLOW_SKIP:-0}" == 1 ]] || bad "skipped: $* (E2E_ALLOW_SKIP=1 allows it)"; }
    finish() { echo "== $PASS ok, $FAIL failed"; [[ $FAIL == 0 ]]; }
    # the launchers install.sh and the PKGBUILD both promise
    LAUNCHERS="meat3d meat3 meat3-tui meat3-web meat3-cotune meat3-gputune meat3-skutable meat3-smufw meat3-fasttiming meat3-stress meat3-bin meat3-baconator meat3-fg"
fi

# ---- Debian ------------------------------------------------------------------------------------------------------
if [[ "${1:-}" == --inner-debian ]]; then
    SYSCTL_LOG=/var/log/stub-systemctl.log
    OUT=/tmp/out; mkdir -p "$OUT"; trap 'cp -r "$OUT"/. /out/ 2>/dev/null || true' EXIT
    export USER=tester HOME=/home/tester
    cd /home/tester
    mkdir meat3-origin.git && git -C meat3-origin.git init -q --bare -b main
    mkdir w && tar -xf /in/tree.tar -C w
    git -C w init -q -b main && git -C w -c user.name=e2e -c user.email=e2e@example.invalid add -A >/dev/null
    git -C w -c user.name=e2e -c user.email=e2e@example.invalid commit -qm "e2e snapshot of the working tree"
    git -C w remote add origin /home/tester/meat3-origin.git && git -C w push -q -u origin main
    git clone -q meat3-origin.git meat3 && rm -rf w
    git -C meat3 config user.name e2e && git -C meat3 config user.email e2e@example.invalid
    cd meat3

    # State before the first install, for the "uninstall leaves nothing" comparison. Package-owned files are filtered out
    # at the end: dependencies installed by apt are not meat3's to remove.
    snap() { sudo find /etc /opt /usr/local /usr/share/applications /usr/src /usr/lib/systemd /usr/lib/tmpfiles.d /var/lib /var/log /var/tmp /root \
                 -xdev -not -path /var/lib/apt/\* -not -path /var/lib/dpkg/\* -not -path /var/log/apt/\* -not -path /var/log/dpkg.log \
                 -not -path /var/log/alternatives.log -not -path /etc/ld.so.cache -not -path /var/cache/\* -not -name '.bash_history' \
                 -not -path /var/lib/systemd/\* -not -path /etc/alternatives/\* -not -path /var/lib/python/\* -not -path /usr/local/share/man\* \
                 -not -path /var/log/stub-systemctl.log 2>/dev/null | sort || true; }
    snap >"$OUT/before"
    sudo useradd --help >/dev/null

    echo "== D1 install.sh --headless (dependencies from apt, no layer: one GPU-less machine, no flag)"
    ./packaging/install.sh --headless >"$OUT/d1.log" 2>&1 && ok "exit 0" || { bad "install.sh --headless exited $?"; tail -20 "$OUT/d1.log"; }
    for f in $LAUNCHERS; do check "launcher /usr/local/bin/$f executable" test -x /usr/local/bin/$f; done
    check "program files /opt/meat3/meat3/daemon/__init__.py" test -f /opt/meat3/meat3/daemon/__init__.py
    check "README.md, PROTOCOL.md, VERSION in /opt/meat3" test -f /opt/meat3/README.md -a -f /opt/meat3/PROTOCOL.md -a -s /opt/meat3/VERSION
    check "HEADLESS marker (--headless is remembered)" test -f /opt/meat3/HEADLESS
    check "no desktop file in headless mode" test ! -e /usr/share/applications/meat3.desktop
    check "SOURCE and update.sh recorded for the update button" test "$(cat /opt/meat3/SOURCE)" = /home/tester/meat3 -a -x /opt/meat3/update.sh
    check "config /etc/meat3/config.json" test -s /etc/meat3/config.json
    check "group meat3 exists and tester is in it" bash -c 'getent group meat3 | grep -qw tester'
    check "systemd units installed" test -f /etc/systemd/system/meat3d.service -a -f /etc/systemd/system/meat3-web.service
    check "tmpfiles.d entry" test -f /etc/tmpfiles.d/meat3.conf
    check "systemctl enable + restart meat3d were called" bash -c "grep -q 'enable meat3d.service' $SYSCTL_LOG && grep -q 'restart meat3d.service' $SYSCTL_LOG"
    check "dependency python3-evdev and psutil installed" python3 -c 'import evdev, psutil'
    check "no layer without --baconator and without AMD GPUs" test ! -e /usr/local/lib/meat3/wdb -a ! -e /etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json
    check "install.sh did not print a layer line" bash -c "! grep -q 'Baconator' $OUT/d1.log"
    check "python3 -m meat3.daemon --once runs" bash -c "cd /opt/meat3 && sudo python3 -m meat3.daemon --once >$OUT/once.json 2>$OUT/once.err && test -s $OUT/once.json"
    check "no frame generation on a machine without two graphics cards" test ! -e /usr/local/lib/meat3-fg
    check "meat3-baconator doctor says no manifest" bash -c "meat3-baconator doctor 2>&1 | grep -q 'manifest VkLayer_wdb_afr.json not found'"

    echo "== D2 install.sh --headless --baconator (no docker or podman here: container build, then the release kit, then a native build)"
    ! command -v docker podman >/dev/null && ok "no container tool in the container" || bad "a container tool is present"
    ./packaging/install.sh --headless --baconator >"$OUT/d2.log" 2>&1 && ok "exit 0" || { bad "install.sh --baconator exited $?"; tail -30 "$OUT/d2.log"; }
    check "rung 2 said why it was skipped" has "$OUT/d2.log" 'prebuilt kit is x86_64 only|not at a release tag'
    check "rung 3 printed its warning" has "$OUT/d2.log" 'WARNING: a native build links this machine'
    check "reports the native build installed" has "$OUT/d2.log" 'installed \(native build\)'
    LIB=/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so MAN=/etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json
    check "library installed, mode 755, ELF shared object" bash -c "test -x $LIB && [ \"\$(stat -c %a $LIB)\" = 755 ] && file -L $LIB | grep -q 'ELF 64-bit LSB shared object'"
    check "manifest installed, mode 644" bash -c "[ \"\$(stat -c %a $MAN)\" = 644 ]"
    check "manifest library_path is the installed library" bash -c "python3 -c 'import json,sys; sys.exit(json.load(open(\"$MAN\"))[\"layer\"][\"library_path\"] != \"$LIB\")'"
    check "manifest has no leftover @WDB_LIBRARY_PATH@" bash -c "! grep -q '@' $MAN"
    check "STAMP written" test -s /usr/local/lib/meat3/wdb/STAMP
    check "no .new leftovers" bash -c "! ls $LIB.new $MAN.new"
    check "native lib exports exactly the three layer entry points" bash -c "[ \"\$(nm -D --defined-only $LIB | wc -l)\" = 3 ]"
    check "install.sh ended with the layer line" has "$OUT/d2.log" "Wendy's Double Baconator: installed"
    # the daemon in the background so that doctor can ask it (no init system here)
    (cd /opt/meat3 && sudo -b python3 -m meat3.daemon >"$OUT/daemon.log" 2>&1 </dev/null); sleep 4
    # the group was added a moment ago and this shell predates it, as after a real install until the next login: sg
    sg meat3 -c "meat3-baconator doctor" >"$OUT/doctor.txt" 2>&1 || true
    check "doctor: daemon answers" has "$OUT/doctor.txt" 'ok +daemon answers'
    check "doctor: finds the manifest in a loader search path" has "$OUT/doctor.txt" "ok +layer manifest $MAN"
    check "doctor: library is a valid ELF for this machine" has "$OUT/doctor.txt" "ok +layer library $LIB\$"
    cat "$OUT/doctor.txt" | sed 's/^/        | /'
    # the loader
    ICD="$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -n 1)"
    export VK_ICD_FILENAMES="$ICD" VK_LOADER_LAYERS_DISABLE=
    vulkaninfo --summary >"$OUT/vk_off.txt" 2>&1 || true
    WDB_ENABLE=1 vulkaninfo --summary >"$OUT/vk_on.txt" 2>&1 || true
    VK_LOADER_DEBUG=layer vulkaninfo --summary >"$OUT/vk_off_debug.txt" 2>&1 || true
    VK_LOADER_DEBUG=layer WDB_ENABLE=1 vulkaninfo --summary >"$OUT/vk_on_debug.txt" 2>&1 || true
    check "lavapipe enumerates a device (sanity)" has "$OUT/vk_off.txt" 'llvmpipe|lavapipe'
    # vulkaninfo lists every implicit layer the loader finds, enabled or not; the loader's own log says which it loaded
    check "loader knows the layer (vulkaninfo layer list)" has "$OUT/vk_on.txt" VK_LAYER_WDB_afr
    check "loader found the manifest (debug log)" has "$OUT/vk_off_debug.txt" "VkLayer_wdb_afr.json"
    check "layer not inserted without WDB_ENABLE" bash -c "! grep -E 'Insert instance layer.*VK_LAYER_WDB_afr|Loading layer library' $OUT/vk_off_debug.txt | grep -q wdb"
    check "layer inserted with WDB_ENABLE=1 (library loaded from the manifest path)" has "$OUT/vk_on_debug.txt" "Insert instance layer .?VK_LAYER_WDB_afr|Loading layer library .*$LIB"
    unset VK_ICD_FILENAMES VK_LOADER_LAYERS_DISABLE

    echo "== D3 second run, no flags (auto: layer installed so it is kept, sources unchanged so not rebuilt)"
    sha_before="$(sha256sum $LIB | cut -d' ' -f1)"; man_before="$(sha256sum $MAN | cut -d' ' -f1)"
    ./packaging/install.sh >"$OUT/d3.log" 2>&1 && ok "exit 0" || { bad "second install.sh exited $?"; tail -20 "$OUT/d3.log"; }
    check "said it is already installed" has "$OUT/d3.log" 'already installed, updating it'
    check "kept the library without rebuilding" has "$OUT/d3.log" 'layer sources unchanged'
    check "library and manifest unchanged" bash -c "[ \"\$(sha256sum $LIB | cut -d' ' -f1)\" = $sha_before ] && [ \"\$(sha256sum $MAN | cut -d' ' -f1)\" = $man_before ]"
    check "HEADLESS still remembered" test -f /opt/meat3/HEADLESS
    check "config kept" test -s /etc/meat3/config.json
    check "group membership not duplicated" bash -c "[ \"\$(getent group meat3 | tr ',' '\n' | grep -cw tester)\" = 1 ]"
    check "no layer error text" bash -c "! grep -qi 'NOT installed' $OUT/d3.log"

    echo "== D4 packaging/update.sh from the git checkout (as the user, then as root like the update button)"
    OLDV="$(cat /opt/meat3/VERSION)"
    git clone -q /home/tester/meat3-origin.git /home/tester/other
    ( cd /home/tester/other && git config user.name e2e && git config user.email e2e@example.invalid &&
      echo "# e2e change" >> README.md && git commit -qam "e2e: change outside wdb/" && git push -q origin main )
    ./packaging/update.sh >"$OUT/d4.log" 2>&1 && ok "update.sh exit 0" || { bad "update.sh exited $?"; tail -30 "$OUT/d4.log"; }
    check "update.sh pulled the commit" has "$OUT/d4.log" 'e2e: change outside wdb/'
    check "VERSION changed" bash -c "[ \"\$(cat /opt/meat3/VERSION)\" != '$OLDV' ]"
    check "layer kept, not rebuilt (wdb/ unchanged)" bash -c "grep -q 'layer sources unchanged' $OUT/d4.log && ! grep -q 'container build can take' $OUT/d4.log"
    check "update.sh ran install with --no-deps (no apt output)" bash -c "! grep -q 'apt-get\\|Reading package lists' $OUT/d4.log"
    check "checkout .git not root-owned" bash -c "[ -z \"\$(find /home/tester/meat3/.git ! -user tester | head -n 1)\" ]"
    ( cd /home/tester/other && git pull -q && mkdir -p wdb/docs && echo "e2e note" > wdb/docs/e2e-note.txt && git add -A && git commit -qm "e2e: touch wdb/" && git push -q origin main )
    sudo bash -c "cd / && /opt/meat3/update.sh /home/tester/meat3" >"$OUT/d4b.log" 2>&1 && ok "installed update.sh as root exit 0" || { bad "root update.sh exited $?"; tail -30 "$OUT/d4b.log"; }
    check "root update noticed wdb/ changed and rebuilt" has "$OUT/d4b.log" "layer changed: rebuilding it"
    check "root update installed a native build again" has "$OUT/d4b.log" 'installed \(native build\)'
    check "STAMP matches HEAD:wdb" bash -c "[ \"\$(cut -d' ' -f1 /usr/local/lib/meat3/wdb/STAMP)\" = \"\$(git -C /home/tester/meat3 rev-parse HEAD:wdb)\" ]"
    check "root update left no root-owned files in the checkout" bash -c "[ -z \"\$(find /home/tester/meat3 ! -user tester | head -n 1)\" ]"
    check "tester still in group meat3 (not root added instead)" bash -c "getent group meat3 | grep -qw tester"
    check "root update kept layer manifest valid" bash -c "python3 -c 'import json; json.load(open(\"$MAN\"))'"

    echo "== D4c the release kit (rung 2): a checkout at a tag, a kit served from a file:// URL, no container tool"
    if [[ -f /in/kit.tar.gz ]]; then
        git -C /home/tester/meat3 tag -a v9.9.9 -m e2e
        mkdir -p /tmp/rel/releases/download/v9.9.9
        cp /in/kit.tar.gz /tmp/rel/releases/download/v9.9.9/wdb-v9.9.9-x86_64.tar.gz
        ( cd /tmp/rel/releases/download/v9.9.9 && sha256sum wdb-v9.9.9-x86_64.tar.gz >wdb-v9.9.9-x86_64.tar.gz.sha256 )
        want_so=/tmp/wantso; mkdir -p $want_so; tar -xzf /in/kit.tar.gz -C "$want_so" --wildcards '*/lib/libVkLayer_wdb_afr.so'
        env MEAT3_BCN_ARCH=x86_64 MEAT3_BCN_REPO_URL=file:///tmp/rel ./packaging/install.sh --no-deps --no-kmod --baconator >"$OUT/d4c.log" 2>&1 && ok "exit 0" || { bad "install.sh exited $?"; tail -20 "$OUT/d4c.log"; }
        check "prebuilt kit used" has "$OUT/d4c.log" 'prebuilt kit from release v9.9.9'
        check "reports the prebuilt build installed" has "$OUT/d4c.log" 'installed \(prebuilt build\)'
        check "installed library is the kit's member, byte for byte" bash -c "cmp $LIB $want_so/*/lib/libVkLayer_wdb_afr.so"
        check "STAMP says prebuilt" has /usr/local/lib/meat3/wdb/STAMP ' prebuilt$'
        check "no temp directory left behind by the fetch" bash -c "[ -z \"\$(find /tmp -maxdepth 1 -name 'tmp.*' -newer $OUT/d4b.log -type d | head -n 1)\" ]"
        # a kit whose checksum does not match is refused (called directly: the fall-back to a native build is not the point)
        echo "0000000000000000000000000000000000000000000000000000000000000000  wdb-v9.9.9-x86_64.tar.gz" >/tmp/rel/releases/download/v9.9.9/wdb-v9.9.9-x86_64.tar.gz.sha256
        env MEAT3_BCN_ARCH=x86_64 MEAT3_BCN_REPO_URL=file:///tmp/rel bash -c 'SRC=/home/tester/meat3; GIT=(git -C $SRC); VER=x; . $SRC/packaging/baconator.sh; bcn_prebuilt' >"$OUT/d4c2.log" 2>&1 && bad "a wrong checksum was accepted" || ok "wrong checksum refused"
        check "said so" has "$OUT/d4c2.log" 'checksum of wdb-v9.9.9-x86_64.tar.gz does not match'
        git -C /home/tester/meat3 tag -d v9.9.9 >/dev/null
        env MEAT3_BCN_ARCH=x86_64 bash -c 'SRC=/home/tester/meat3; GIT=(git -C $SRC); VER=x; . $SRC/packaging/baconator.sh; bcn_prebuilt' >"$OUT/d4c3.log" 2>&1 && bad "prebuilt used without a tag" || ok "no tag, no prebuilt"
        check "said why" has "$OUT/d4c3.log" 'not at a release tag'
    else
        skipped "no kit (run wdb/scripts/build-sniper.sh to make wdb/dist/*.tar.gz)"
    fi

    echo "== D4d the owner's upgrade: an older install's config, the layer from a build tree (MEAT3_BCN_SO), switch Off"
    # an older meat3 wrote baconator.enabled as the administrator's scan switch, next to the owner's own settings
    sudo python3 - <<'PYEOF'
import json
p = "/etc/meat3/config.json"
c = json.load(open(p))
c["baconator"] = {"enabled": True, "mode": "mirror", "games": ["Game.exe"]}
c["owner_marker"] = {"kept": 1}
json.dump(c, open(p, "w"), indent=2)
PYEOF
    cp "$LIB" /tmp/built-layer.so
    env MEAT3_BCN_SO=/tmp/built-layer.so ./packaging/install.sh --no-deps --no-kmod --baconator >"$OUT/d4d.log" 2>&1 && ok "exit 0" || { bad "install.sh exited $?"; tail -20 "$OUT/d4d.log"; }
    check "the given library was used" has "$OUT/d4d.log" 'the library given in MEAT3_BCN_SO'
    check "installed library is the given one, byte for byte" cmp "$LIB" /tmp/built-layer.so
    check "the install says the master switch is Off" has "$OUT/d4d.log" 'master switch is Off'
    check "the owner's settings are kept" bash -c "python3 -c 'import json,sys; c=json.load(open(\"/etc/meat3/config.json\")); sys.exit(c[\"owner_marker\"]!={\"kept\":1} or c[\"baconator\"][\"mode\"]!=\"mirror\")'"
    ( cd /opt/meat3 && sudo python3 -m meat3.daemon --once >/dev/null 2>"$OUT/d4d-once.err" ) || true
    check "the daemon moved the old switch to scan_always and left the master switch Off" bash -c "python3 -c 'import json,sys; b=json.load(open(\"/etc/meat3/config.json\"))[\"baconator\"]; sys.exit(not (b[\"scan_always\"] is True and b[\"enabled\"] is False))'"
    check "meat3-baconator knows on / off / toggle" bash -c "meat3-baconator --help | grep -q toggle"
    if [[ -f /in/kit.tar.gz ]]; then
        env MEAT3_BCN_KIT=/in/kit.tar.gz ./packaging/install.sh --no-deps --no-kmod --baconator >"$OUT/d4e.log" 2>&1 && ok "kit: exit 0" || { bad "install.sh with MEAT3_BCN_KIT exited $?"; tail -20 "$OUT/d4e.log"; }
        check "the given kit was used" has "$OUT/d4e.log" 'the kit given in MEAT3_BCN_KIT'
        check "reports the kit build installed" has "$OUT/d4e.log" 'installed \(kit build\)'
    fi

    echo "== D4f a given layer that is refused stops the install: no container build, no native build, nothing changed"
    sha_before=$(sha256sum "$LIB" 2>/dev/null | awk '{print $1}')
    env MEAT3_BCN_KIT=/tmp/no-such-kit.tar.gz ./packaging/install.sh --no-deps --no-kmod --baconator >"$OUT/d4f.log" 2>&1 && bad "a typo in MEAT3_BCN_KIT installed anyway" || ok "typo in MEAT3_BCN_KIT: non-zero exit"
    check "says which variable was refused" has "$OUT/d4f.log" 'MEAT3_BCN_KIT was given and was refused'
    check "says nothing else was tried" has "$OUT/d4f.log" 'no container build, no native build'
    check "the installed library is untouched" bash -c "[ \"\$(sha256sum $LIB 2>/dev/null | awk '{print \$1}')\" = \"$sha_before\" ]"
    env MEAT3_BCN_SO=/tmp/no-such-layer.so ./packaging/install.sh --no-deps --no-kmod --baconator >"$OUT/d4g.log" 2>&1 && bad "a typo in MEAT3_BCN_SO installed anyway" || ok "typo in MEAT3_BCN_SO: non-zero exit"
    check "says MEAT3_BCN_SO was refused" has "$OUT/d4g.log" 'MEAT3_BCN_SO was given and was refused'

    echo "== D4h meat3's own clone: installed from a folder that is then deleted (the update button as meat3d runs it)"
    sudo git config --global --add safe.directory '*'             # root clones a local stand-in for GitHub owned by tester
    UPURL=file:///home/tester/meat3-origin.git
    ( cd /home/tester/other && git pull -q && git tag v0.3.0 && git push -q origin v0.3.0 )   # the release the clone follows
    git clone -q /home/tester/meat3-origin.git /home/tester/Downloads-meat3
    ( cd /home/tester/Downloads-meat3 && env MEAT3_UPDATE_URL=$UPURL MEAT3_UPDATE_BRANCH=main ./packaging/install.sh --no-deps --no-kmod --no-baconator ) >"$OUT/d4h.log" 2>&1 && ok "exit 0" || { bad "install.sh exited $?"; tail -20 "$OUT/d4h.log"; }
    rm -rf /home/tester/Downloads-meat3
    check "records URL, branch, commit and user, and no folder" bash -c "[ \"\$(cat /opt/meat3/UPDATE_URL) \$(cat /opt/meat3/UPDATE_BRANCH) \$(cat /opt/meat3/OWNER)\" = '$UPURL main tester' ] && test -s /opt/meat3/COMMIT -a ! -e /opt/meat3/SOURCE"
    upd() { sudo python3 -c 'import sys; sys.path.insert(0, "/opt/meat3"); from meat3.core.updater import Updater; u = Updater(); u.check(wait=True); s = u.status(); print("behind=%s error=%s" % (s["behind"], s["error"]))'; }
    check "check: up to date, folder gone" bash -c "$(declare -f upd); upd | tee $OUT/d4h-check0 | grep -qx 'behind=0 error='"
    ( cd /home/tester/other && git pull -q && echo "# e2e own clone" >> README.md && git commit -qam "e2e: own clone" && git push -q origin main )
    check "check: a commit that is not released is not offered" bash -c "$(declare -f upd); upd | grep -qx 'behind=0 error='"
    ( cd /home/tester/other && git tag v69.420 && git push -q origin v69.420 )          # the master pointer: never offered
    check "check: the master pointer v69.420 is not a release" bash -c "$(declare -f upd); upd | grep -qx 'behind=0 error='"
    ( cd /home/tester/other && git tag v0.3.1 && git push -q origin v0.3.1 )
    check "check: sees the new release" bash -c "$(declare -f upd); upd | tee $OUT/d4h-check1 | grep -qx 'behind=1 error='"
    sudo env -u SUDO_USER bash -c "cd / && /opt/meat3/update.sh /var/lib/meat3/src" >"$OUT/d4h2.log" 2>&1 && ok "update exit 0" || { bad "update exited $?"; tail -30 "$OUT/d4h2.log"; }
    check "the update is installed" bash -c "grep -q 'e2e own clone' /opt/meat3/README.md && grep -q 'e2e: own clone' $OUT/d4h2.log"
    check "still records the same URL, branch and user" bash -c "[ \"\$(cat /opt/meat3/UPDATE_URL) \$(cat /opt/meat3/UPDATE_BRANCH) \$(cat /opt/meat3/OWNER)\" = '$UPURL main tester' ]"
    check "check: up to date again" bash -c "$(declare -f upd); upd | grep -qx 'behind=0 error='"
    sudo rm -rf /var/lib/meat3/src
    sudo /opt/meat3/update.sh >"$OUT/d4h3.log" 2>&1 && ok "by hand, without an argument and with the clone deleted: exit 0" || { bad "update by hand exited $?"; tail -30 "$OUT/d4h3.log"; }
    check "the clone is back" test -d /var/lib/meat3/src/.git

    echo "== D4i frame generation (packaging/framegen.sh): install, second run, failed download, update, motion data"
    if [[ -f /in/fgkit.tar.gz && -d /in/amd ]]; then
        # two discrete cards in a fake sysfs; this container is arm64, the kit is x86_64 (files are only copied)
        for s in 0000:03:00.0 0000:07:00.0; do mkdir -p /tmp/fgsys/bus/pci/devices/$s
            printf '0x030000\n' >/tmp/fgsys/bus/pci/devices/$s/class; printf '0x1002\n' >/tmp/fgsys/bus/pci/devices/$s/vendor
            printf '0x7550\n' >/tmp/fgsys/bus/pci/devices/$s/device; done
        FGENV=(MEAT3_FG_KIT_URL=file:///in/fgkit.tar.gz MEAT3_FG_KIT_SHA256="$(sha256sum /in/fgkit.tar.gz | cut -d' ' -f1)"
               MEAT3_FG_AMD_URL=file:///in/amd MEAT3_FG_SYS=/tmp/fgsys MEAT3_FG_ARCH=x86_64)
        FG=/usr/local/lib/meat3-fg
        env "${FGENV[@]}" ./packaging/install.sh --no-deps --no-kmod --desktop >"$OUT/d4i.log" 2>&1 && ok "exit 0" || { bad "install.sh exited $?"; tail -30 "$OUT/d4i.log"; }
        check "installed by itself on two cards" has "$OUT/d4i.log" 'two graphics cards found'
        for f in twviewer fgbridge xpass fgh-above.js curfix.exe layers/libVkLayer_wdb_afr.so layers/VkLayer_wdb_afr_tw.json fghelper/fghelper.exe \
                 fghelper/amd_fidelityfx_loader_dx12.dll fghelper/amd_fidelityfx_framegeneration_dx12.dll motion/d4r/nvngx.dll licenses/d4r/SOURCE.txt; do
            check "$FG/$f" test -f $FG/$f; done
        check "programs executable, files readable by all" bash -c "test -x $FG/twviewer -a -x $FG/fgbridge && sudo -u nobody cat $FG/layers/VkLayer_wdb_afr_tw.json >/dev/null"
        check "the manifest names the library next to it" bash -c "grep -q '\"library_path\": \"./libVkLayer_wdb_afr.so\"' $FG/layers/VkLayer_wdb_afr_tw.json"
        check "no NVIDIA DLL installed" bash -c "! find $FG -iname 'nvngx_dlss*' -o -iname '_nvngx.dll' | grep -q ."
        check "meat3 finds the installed set" bash -c "cd /opt/meat3 && python3 -c 'from meat3.core import framegen as f; import sys; sys.exit(bool(f.VIEWER != \"$FG/twviewer\" or f.missing_parts(True) or f.missing_parts(False)))'"
        stamp0="$(cat $FG/STAMP)"; m0="$(stat -c %Y.%i $FG/twviewer)"
        env "${FGENV[@]}" ./packaging/install.sh --no-deps --no-kmod >"$OUT/d4i2.log" 2>&1 && ok "second run: exit 0" || { bad "second run exited $?"; tail -20 "$OUT/d4i2.log"; }
        check "second run: nothing replaced" bash -c "[ \"\$(stat -c %Y.%i $FG/twviewer)\" = '$m0' ] && grep -q kept $FG/STAMP && grep -q '${stamp0%% *}' $FG/STAMP"
        check "second run: AMD's DLLs not fetched again" bash -c "! grep -q 'downloaded from AMD' $OUT/d4i2.log"
        env "${FGENV[@]}" MEAT3_FG_KIT_URL=file:///in/no-such-kit.tar.gz ./packaging/install.sh --no-deps --no-kmod >"$OUT/d4i3.log" 2>&1 && ok "failed download: install exit 0" || { bad "failed download stopped the install ($?)"; tail -20 "$OUT/d4i3.log"; }
        check "failed download: the installed set is kept" bash -c "grep -q 'keeping the programs that are installed' $OUT/d4i3.log && test -x $FG/twviewer"
        sudo env "${FGENV[@]}" bash -c "cd / && /opt/meat3/update.sh /home/tester/meat3" >"$OUT/d4i4.log" 2>&1 && ok "update: exit 0" || { bad "update exited $?"; tail -30 "$OUT/d4i4.log"; }
        check "update keeps frame generation" bash -c "grep -q 'installed, updating it' $OUT/d4i4.log && test -x $FG/twviewer"
        if [[ -f /in/d4r.zip ]]; then
            env "${FGENV[@]}" MEAT3_FG_MOTION_ZIP=/in/d4r.zip ./packaging/install.sh --no-deps --no-kmod --framegen-motion >"$OUT/d4i5.log" 2>&1 && ok "--framegen-motion: exit 0" || { bad "--framegen-motion exited $?"; tail -20 "$OUT/d4i5.log"; }
            check "motion data in $FG/kit, without d4r's install.sh and NVIDIA DLLs" bash -c "test -f $FG/kit/dxgi.dll -a -f $FG/kit/d4r/nvngx.dll -a -f $FG/kit-fsr/amd_fidelityfx_upscaler_dx12.dll -a ! -e $FG/kit/install.sh"
            check "meat3-fg motion status names only the NVIDIA files" bash -c "meat3-fg motion status >$OUT/motion.txt 2>&1; grep -q nvngx_dlss.dll $OUT/motion.txt && grep -q _nvngx.dll $OUT/motion.txt && ! grep -q 'not downloaded' $OUT/motion.txt"
        else skipped "motion data (no d4r zip given: E2E_FG_D4R)"; fi
    else
        skipped "frame generation (no kit in dist/ or no AMD DLLs: run packaging/build-fgkit.sh, set E2E_FG_AMD)"
    fi

    echo "== D5 --uninstall"
    ./packaging/install.sh --uninstall >"$OUT/d5.log" 2>&1 && ok "exit 0" || { bad "uninstall exited $?"; tail -20 "$OUT/d5.log"; }
    sudo pkill -f meat3.daemon || true
    for f in $LAUNCHERS; do check "launcher $f removed" test ! -e /usr/local/bin/$f; done
    check "/opt/meat3 and meat3's own clone removed" test ! -e /opt/meat3 -a ! -e /var/lib/meat3/src
    check "frame generation removed" test ! -e /usr/local/lib/meat3-fg
    check "layer library, directory and manifest removed" bash -c "test ! -e /usr/local/lib/meat3 && test ! -e $MAN"
    check "units, tmpfiles entry removed" test ! -e /etc/systemd/system/meat3d.service -a ! -e /etc/systemd/system/meat3-web.service -a ! -e /etc/tmpfiles.d/meat3.conf
    check "config kept, as the message says" test -s /etc/meat3/config.json
    check "systemctl disable was called" has "$SYSCTL_LOG" 'disable --now meat3d.service'
    snap >"$OUT/after"
    # whatever is new and not owned by a package, apart from what the script says it keeps
    comm -13 "$OUT/before" "$OUT/after" | while read -r p; do dpkg -S "$p" >/dev/null 2>&1 || echo "$p"; done >"$OUT/leftover"
    echo "        files left behind that no package owns:"; sed 's/^/        | /' "$OUT/leftover"
    check "nothing meat3-ish left but what docs/install.md says is kept" bash -c "! grep -E 'meat3|wdb|VkLayer|baconator' $OUT/leftover | grep -vE '^/etc/meat3(/|\$)|^/etc/modules-load.d/meat3.conf\$|^/etc/modprobe.d/meat3-it87.conf\$'"
    check "nothing removed that was there before" bash -c "[ -z \"\$(comm -23 $OUT/before $OUT/after)\" ]"
    finish
    exit
fi

# ---- Arch --------------------------------------------------------------------------------------------------------
if [[ "${1:-}" == --inner-arch ]]; then
    OUT=/tmp/out; mkdir -p "$OUT"; trap 'cp -r "$OUT"/. /out/ 2>/dev/null || true' EXIT
    useradd -m build
    mkdir -p /home/build/meat3 && tar -xf /in/tree.tar -C /home/build/meat3
    chown -R build:build /home/build
    sudo -u build bash -c 'cd /home/build/meat3 && export GIT_AUTHOR_NAME=e2e GIT_AUTHOR_EMAIL=e2e@example.invalid GIT_COMMITTER_NAME=e2e GIT_COMMITTER_EMAIL=e2e@example.invalid
        git init -q -b main && git add -A >/dev/null && git commit -qm "e2e snapshot" && git tag -a v0.2.0 -m e2e'
    cd /home/build/meat3

    echo "== A0 stand-in layer"
    # A real x86_64 shared object with the three entry points; the real layer needs no more than this to be packaged.
    if [[ -f /in/layer.so ]]; then cp /in/layer.so /tmp/libVkLayer_wdb_afr.so; else
        printf 'void vkNegotiateLoaderLayerInterfaceVersion(void){}\nvoid vkGetInstanceProcAddr(void){}\nvoid vkGetDeviceProcAddr(void){}\n' >/tmp/l.c
        gcc -shared -fPIC -o /tmp/libVkLayer_wdb_afr.so /tmp/l.c
    fi
    file /tmp/libVkLayer_wdb_afr.so | sed 's/^/        | /'

    echo "== A1 makepkg without a layer (arch=any)"
    cd packaging/arch
    sudo -u build makepkg -f --noconfirm >"$OUT/a1.log" 2>&1 && ok "makepkg exit 0" || { bad "makepkg exited $?"; tail -30 "$OUT/a1.log"; }
    P1="$(ls meat3-*.pkg.tar.zst 2>/dev/null | head -n 1 || true)"
    if [[ -n "$P1" ]]; then
        check "package name carries the tag version and arch any: $P1" bash -c "[[ '$P1' == meat3-0.2.0-1-any.pkg.tar.zst ]]"
        check "no layer in the layer-less package" bash -c "! bsdtar -tf $P1 | grep -q VkLayer"
        mv "$P1" /tmp/meat3-nolayer.pkg.tar.zst
    fi
    sudo -u build git -C /home/build/meat3 status --short | sed 's/^/        | git status: /'
    check "makepkg left the tracked files alone (pkgver= matches the tag)" bash -c "[ -z \"\$(sudo -u build git -C /home/build/meat3 status --porcelain --untracked-files=no)\" ]"
    rm -rf src pkg

    echo "== A2 makepkg with a prebuilt layer (arch=x86_64)"
    mkdir -p /home/build/meat3/wdb/build-sniper && cp /tmp/libVkLayer_wdb_afr.so /home/build/meat3/wdb/build-sniper/ && chown -R build /home/build/meat3/wdb
    sudo -u build makepkg -f --noconfirm >"$OUT/a2.log" 2>&1 && ok "makepkg exit 0" || { bad "makepkg exited $?"; tail -30 "$OUT/a2.log"; }
    P2="$(ls meat3-*.pkg.tar.zst 2>/dev/null | head -n 1 || true)"
    if [[ -n "$P2" ]]; then
        check "package is x86_64: $P2" bash -c "[[ '$P2' == meat3-0.2.0-1-x86_64.pkg.tar.zst ]]"
        bsdtar -tf "$P2" | grep -E 'wdb|implicit_layer|licenses' | sed 's/^/        | /'
        check "package holds the layer, manifest and licences" bash -c "L=\$(bsdtar -tf $P2); grep -q usr/lib/meat3/wdb/libVkLayer_wdb_afr.so <<<\"\$L\" && grep -q usr/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json <<<\"\$L\" && grep -q licenses/meat3/wdb-LICENSE <<<\"\$L\" && grep -q licenses/meat3/wdb-NOTICE <<<\"\$L\""
        if command -v namcap >/dev/null; then namcap "$P2" 2>&1 | sed 's/^/        | namcap: /'; namcap PKGBUILD 2>&1 | sed 's/^/        | namcap PKGBUILD: /'; fi
    fi
    rm -rf src pkg

    echo "== A3 pacman -U (with layer)"
    pacman -U --noconfirm "$P2" >"$OUT/a3.log" 2>&1 && ok "pacman -U exit 0" || { bad "pacman -U exited $?"; tail -30 "$OUT/a3.log"; }
    sed 's/^/        | /' "$OUT/a3.log" | tail -15
    LIB=/usr/lib/meat3/wdb/libVkLayer_wdb_afr.so MAN=/usr/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json
    for f in $LAUNCHERS; do check "launcher /usr/bin/$f" test -x /usr/bin/$f; done
    check "launcher runs the library directory" has /usr/bin/meat3-baconator 'cd /usr/lib/meat3 && exec /usr/bin/python3 -B -m meat3.baconator'
    check "program files /usr/lib/meat3/meat3/daemon/__init__.py" test -f /usr/lib/meat3/meat3/daemon/__init__.py
    check "VERSION is v0.2.0" bash -c "[ \"\$(cat /usr/lib/meat3/VERSION)\" = v0.2.0 ]"
    check "config /etc/meat3/config.json" test -s /etc/meat3/config.json
    check "group meat3 created by the scriptlet" getent group meat3
    check "units in /usr/lib/systemd/system point at /usr/bin" bash -c "grep -q '/usr/bin/meat3' /usr/lib/systemd/system/meat3d.service && ! grep -q /usr/local /usr/lib/systemd/system/meat3d.service /usr/lib/systemd/system/meat3-web.service"
    check "tmpfiles.d and modules-load.d entries" test -f /usr/lib/tmpfiles.d/meat3.conf -a -f /usr/lib/modules-load.d/meat3.conf
    check "desktop file" test -f /usr/share/applications/meat3.desktop
    check "docs in /usr/share/doc/meat3" test -f /usr/share/doc/meat3/README.md -a -d /usr/share/doc/meat3/docs
    check "kernel module sources in /usr/src/meat3_smu-0.1" test -f /usr/src/meat3_smu-0.1/Makefile -o -n "$(ls /usr/src/meat3_smu-0.1 2>/dev/null)"
    check "library installed, 755" bash -c "[ \"\$(stat -c %a $LIB)\" = 755 ]"
    check "manifest installed, 644, library path substituted" bash -c "[ \"\$(stat -c %a $MAN)\" = 644 ] && python3 -c 'import json,sys; sys.exit(json.load(open(\"$MAN\"))[\"layer\"][\"library_path\"] != \"$LIB\")'"
    check "scriptlet printed the group hint" has "$OUT/a3.log" "usermod -aG meat3"
    check "scriptlet printed the layer line" has "$OUT/a3.log" "Wendy's Double Baconator layer installed"
    check "pacman: package owns the manifest" bash -c "pacman -Qo $MAN | grep -q meat3"
    check "byte code ships in the package (no __pycache__ file unknown to pacman after daemon --once)" bash -c "cd /usr/lib/meat3 && python3 -m meat3.daemon --once >/dev/null 2>&1; pacman -Qkk meat3 2>&1 | tail -n 1 | grep -q '0 altered' && [ -z \"\$(find /usr/lib/meat3 -type f -newer /usr/bin/meat3d -name '*.pyc' | head -n 1)\" ]"
    check "python3 -m meat3.daemon --once runs (python deps from depends)" bash -c "cd /usr/lib/meat3 && python3 -m meat3.daemon --once >$OUT/once.json 2>$OUT/once.err && test -s $OUT/once.json"
    check "meat3-baconator doctor finds the manifest and library" bash -c "meat3-baconator doctor 2>&1 | tee $OUT/doctor.txt | grep -q 'layer manifest $MAN' && grep -qE 'ok +layer library $LIB(\$| )' $OUT/doctor.txt"
    sed 's/^/        | /' "$OUT/doctor.txt"
    pacman -Qkk meat3 2>&1 | sed 's/^/        | Qkk: /' || true
    check "pacman -Qkk finds no altered files" bash -c "pacman -Qkk meat3 2>&1 | tail -n 1 | grep -q '0 altered files'"

    echo "== A4 pacman -R"
    pacman -Rns --noconfirm meat3 >"$OUT/a4.log" 2>&1 && ok "pacman -R exit 0" || { bad "pacman -R exited $?"; tail -20 "$OUT/a4.log"; }
    echo "        what is left of /usr/lib/meat3, /usr/bin/meat3*:"; find /usr/lib/meat3 /usr/bin/meat3* /usr/share/vulkan/implicit_layer.d 2>/dev/null | head -n 12 | sed 's/^/        | /' || true
    check "pycache is the package's: python as root left nothing behind" bash -c "test ! -e /usr/lib/meat3"
    check "launchers, library, manifest gone" bash -c "test ! -e /usr/bin/meat3d && test ! -e /usr/lib/meat3 && test ! -e $MAN"
    check "no pacman warnings about leftover files" bash -c "! grep -qi 'warning' $OUT/a4.log"
    ls -la /etc/meat3 2>&1 | sed 's/^/        | /' || true
    echo "        leftover owned by nothing under /usr/lib/meat3, /usr/share/doc/meat3, /usr/src:"
    ls -d /usr/lib/meat3 /usr/share/doc/meat3 /usr/src/meat3_smu-0.1 /usr/share/licenses/meat3 2>&1 | sed 's/^/        | /' || true

    echo "== A5 pacman -U without layer, upgrade over it"
    pacman -U --noconfirm /tmp/meat3-nolayer.pkg.tar.zst >"$OUT/a5.log" 2>&1 && ok "layer-less package installs" || { bad "layer-less pacman -U exited $?"; tail -20 "$OUT/a5.log"; }
    check "no layer line from the scriptlet" bash -c "! grep -q 'layer installed' $OUT/a5.log"
    check "no manifest" test ! -e $MAN
    pacman -U --noconfirm "/home/build/meat3/packaging/arch/$P2" >"$OUT/a6.log" 2>&1 && ok "upgrade to the layer package" || bad "upgrade exited $?"
    check "post_upgrade ran without error text (the container's kernel-module hook fails: no init system)" bash -c "! grep -i 'error' $OUT/a6.log | grep -v 'command failed to execute correctly'"
    check "manifest now present" test -e $MAN
    echo "== A6 the pacman repository the workflow publishes: repo-add as the workflow runs it, then pacman -Sy / -S from it"
    pacman -Rns --noconfirm meat3 >/dev/null 2>&1 || true
    # the workflow's own "fetch current repository" step, run as root on a build-owned checkout of a remote that already has gh-pages
    git init -q /orig && ( cd /orig && git -c user.name=t -c user.email=t@t checkout -q -b main && echo x >x && git add x && git -c user.name=t -c user.email=t@t commit -qm m \
        && git checkout -q --orphan gh-pages && git rm -rqf . && mkdir arch && cp "/home/build/meat3/packaging/arch/$P2" arch/meat3-0.1.0-1-any.pkg.tar.zst \
        && git add arch && git -c user.name=t -c user.email=t@t commit -qm old )
    awk '/name: fetch current repository/{f=1;next} f&&/run: \|/{r=1;next} r&&/^      - name:/{exit} r{sub(/^          /,"");print}' /home/build/meat3/.github/workflows/release.yml >/tmp/fetch-step.sh
    check "extracted the fetch step from the workflow" grep -q 'git fetch origin gh-pages' /tmp/fetch-step.sh
    for variant in broken fixed; do
        rm -rf /w2; git clone -q /orig /w2 && git -C /w2 checkout -q main && chown -R build /w2
        if [[ $variant == broken ]]; then grep -v safe.directory /tmp/fetch-step.sh >/tmp/fs.sh; else cp /tmp/fetch-step.sh /tmp/fs.sh; fi
        ( cd /w2 && GITHUB_WORKSPACE=/w2 bash -e /tmp/fs.sh ) >"$OUT/fetch-$variant.log" 2>&1 || true
        if [[ $variant == broken ]]; then
            check "control: without safe.directory the old packages are not found (dubious ownership)" bash -c "! test -e /w2/repo/arch/meat3-0.1.0-1-any.pkg.tar.zst"
        else
            check "the fetch step finds the packages already on gh-pages" test -e /w2/repo/arch/meat3-0.1.0-1-any.pkg.tar.zst
        fi
    done
    mkdir -p /repo/arch && cp "/home/build/meat3/packaging/arch/$P2" /home/build/meat3/packaging/arch/meat3-0.2.0-1-any.pkg.tar.zst /repo/arch/ 2>/dev/null || cp "/home/build/meat3/packaging/arch/$P2" /repo/arch/
    ( cd /repo/arch && repo-add -R meat3.db.tar.gz ./*.pkg.tar.zst ) >"$OUT/a7.log" 2>&1 && ok "repo-add exit 0" || { bad "repo-add exited $?"; tail -10 "$OUT/a7.log"; }
    check "repo has meat3.db and the package" bash -c "test -e /repo/arch/meat3.db && test -e /repo/arch/$P2"
    printf '\n[meat3]\nSigLevel = Optional TrustAll\nServer = file:///repo/arch\n' >>/etc/pacman.conf
    pacman -Sy --noconfirm >"$OUT/a8.log" 2>&1 && pacman -S --noconfirm meat3 >>"$OUT/a8.log" 2>&1 && ok "pacman -S meat3 from the repository" || { bad "pacman -S meat3 exited $?"; tail -20 "$OUT/a8.log"; }
    check "installed from the repo" bash -c "pacman -Qi meat3 | grep -q 'Version.*0.2.0-1'"
    check "layer manifest present (the repo has the x86_64 build)" test -e $MAN
    finish
    exit
fi

# ============================================================================================ on the dev machine
WHAT="${1:-all}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/meat3-e2e.XXXXXX")"
LOGDIR="${E2E_LOG:-$WORK/logs}"; mkdir -p "$LOGDIR"
[[ "${E2E_KEEP:-0}" == 1 ]] && echo "work directory: $WORK" || trap 'rm -rf "$WORK"' EXIT
command -v docker >/dev/null || { echo "docker is needed" >&2; exit 2; }
RC=0

# The tree as it stands (tracked and untracked files, no .git, no build output); the container makes its own git repository.
make_tree() {
    ( cd "$REPO" && tar --exclude=.git --exclude='wdb/build*' --exclude='wdb/dist' --exclude='__pycache__' --exclude='*.pyc' \
          --exclude=.DS_Store --exclude=docs/screenshots -cf "$WORK/tree.tar" . )
}

run_debian() {
    echo "######## debian (linux/$(docker version -f '{{.Server.Arch}}'))"
    local ctx="$WORK/debian"; mkdir -p "$ctx"
    cat >"$ctx/Dockerfile" <<'DF'
FROM debian:stable
ENV DEBIAN_FRONTEND=noninteractive
# What a desktop or server already has before meat3 is installed; cmake, g++ and the Python modules are left to install.sh.
RUN apt-get update && apt-get install -y --no-install-recommends sudo git curl ca-certificates file binutils procps vulkan-tools mesa-vulkan-drivers libvulkan1 \
    && rm -rf /var/cache/apt/archives/*.deb \
    && useradd -m -s /bin/bash tester && echo 'tester ALL=(ALL) NOPASSWD: ALL' >/etc/sudoers.d/tester \
    && printf '#!/bin/sh\necho "$*" >>/var/log/stub-systemctl.log\nexit 0\n' >/usr/sbin/systemctl && chmod 755 /usr/sbin/systemctl && ln -s /usr/sbin/systemctl /usr/bin/systemctl \
    && : >/var/log/stub-systemctl.log
DF
    docker build -q -t meat3-e2e-debian "$ctx" >/dev/null
    make_tree
    local rc=0
    mkdir -p "$LOGDIR/debian"; chmod 777 "$LOGDIR/debian"
    local kitm=(); local kit; kit="$(ls "$REPO"/wdb/dist/wdb-*-x86_64.tar.gz 2>/dev/null | head -n 1 || true)"
    [[ -n "$kit" ]] && kitm=(-v "$kit:/in/kit.tar.gz:ro")
    # frame generation: the kit from packaging/build-fgkit.sh, AMD's two DLLs (E2E_FG_AMD folder), d4r's zip (E2E_FG_D4R)
    kit="$(ls "$REPO"/dist/meat3-fg-*-x86_64.tar.gz 2>/dev/null | head -n 1 || true)"
    [[ -n "$kit" ]] && kitm+=(-v "$kit:/in/fgkit.tar.gz:ro")
    [[ -n "${E2E_FG_AMD:-}" ]] && kitm+=(-v "$E2E_FG_AMD:/in/amd:ro")
    [[ -n "${E2E_FG_D4R:-}" ]] && kitm+=(-v "$E2E_FG_D4R:/in/d4r.zip:ro")
    docker run --rm -e E2E_ALLOW_SKIP ${kitm[@]+"${kitm[@]}"} -v "$LOGDIR/debian:/out" -v "$WORK/tree.tar:/in/tree.tar:ro" -v "$HERE/packaging_docker.sh:/in/run.sh:ro" -u tester -w /home/tester \
        meat3-e2e-debian bash -c 'sudo apt-get update -qq >/dev/null; bash /in/run.sh --inner-debian' 2>&1 | tee "$LOGDIR/debian.log" || rc=$?
    [[ ${PIPESTATUS[0]} == 0 ]] || rc=1
    return $rc
}

run_arch() {
    echo "######## arch (linux/amd64)"
    make_tree
    mkdir -p "$LOGDIR/arch"; chmod 777 "$LOGDIR/arch"
    local mounts=(-v "$LOGDIR/arch:/out" -v "$WORK/tree.tar:/in/tree.tar:ro" -v "$HERE/packaging_docker.sh:/in/run.sh:ro")
    [[ -n "${E2E_LAYER_SO:-}" ]] && mounts+=(-v "$E2E_LAYER_SO:/in/layer.so:ro")
    local rc=0
    docker run --rm --platform linux/amd64 "${mounts[@]}" archlinux:base-devel bash -c '
        # pacman 7 sandboxes downloads with seccomp, which qemu user-mode emulation cannot do ("error restricting syscalls via seccomp")
        sed -i "s/^\[options\]/[options]\nDisableSandbox/; s|usr/share/doc/\*||" /etc/pacman.conf   # the image drops /usr/share/doc on install
        pacman -Syu --noconfirm --needed git python sudo python-evdev python-psutil lm_sensors i2c-tools smartmontools namcap file >/tmp/pacman-prep.log 2>&1 || { tail /tmp/pacman-prep.log; exit 1; }
        bash /in/run.sh --inner-arch' 2>&1 | tee "$LOGDIR/arch.log"
    [[ ${PIPESTATUS[0]} == 0 ]] || rc=1
    return $rc
}

# Proxmox-style: root, no sudo, no USER in the environment, a minimal image without /etc/modules-load.d.
run_debian_root() {
    echo "######## debian as root without sudo"
    make_tree
    docker run --rm -v "$WORK/tree.tar:/in/tree.tar:ro" debian:stable bash -c '
        apt-get update -qq >/dev/null 2>&1; apt-get install -y -qq git python3 python3-evdev python3-psutil >/dev/null 2>&1 || exit 1
        ! command -v sudo >/dev/null || { echo "  FAIL  sudo is present"; exit 1; }
        mkdir /root/m && cd /root/m && tar --no-same-owner -xf /in/tree.tar && git init -q && git add -A >/dev/null
        git -c user.name=a -c user.email=a@b commit -qm x
        printf "#!/bin/sh\nexit 0\n" >/usr/bin/systemctl && chmod +x /usr/bin/systemctl
        rc=0
        env -u USER ./packaging/install.sh --headless --no-deps >/tmp/i.log 2>&1 && echo "  ok    install.sh as root, no sudo, USER unset" || { echo "  FAIL  install.sh exited $?"; tail /tmp/i.log; rc=1; }
        test -x /usr/local/bin/meat3-baconator -a -f /opt/meat3/meat3/daemon/__init__.py && echo "  ok    files installed" || { echo "  FAIL  files"; rc=1; }
        getent group meat3 >/dev/null && echo "  ok    group" || { echo "  FAIL  group"; rc=1; }
        ./packaging/install.sh --uninstall >/dev/null 2>&1 && ! test -e /opt/meat3 && ! test -e /usr/local/bin/meat3d && echo "  ok    uninstall" || { echo "  FAIL  uninstall"; rc=1; }
        exit $rc' | tee "$LOGDIR/debian-root.log"
    [[ ${PIPESTATUS[0]} == 0 ]]
}

run_ci_tests() {
    echo "######## the workflow's test step (bare archlinux:base-devel plus git python sudo, as the workflow has it)"
    make_tree
    docker run --rm --platform linux/amd64 -v "$WORK/tree.tar:/in/tree.tar:ro" archlinux:base-devel bash -c '
        sed -i "s/^\[options\]/[options]\nDisableSandbox/" /etc/pacman.conf
        pacman -Syu --noconfirm git python sudo >/dev/null 2>&1 || exit 1
        mkdir /w && cd /w && tar -xf /in/tree.tar && useradd -m build && chown -R build /w
        sudo -u build python -m unittest discover -s tests -p "test_*.py" 2>&1 | grep -E "^(Ran|OK|FAILED|ERROR|FAIL)"; exit "${PIPESTATUS[0]}"' | tee "$LOGDIR/ci-tests.log"
    [[ ${PIPESTATUS[0]} == 0 ]]
}

run_workflow() {
    echo "######## workflow"
    local f="$REPO/.github/workflows/release.yml" fail=0
    if command -v actionlint >/dev/null; then
        actionlint "$f" && echo "  ok    actionlint clean" || { echo "  FAIL  actionlint"; fail=1; }
    else
        docker run --rm -v "$REPO/.github:/repo/.github:ro" -w /repo rhysd/actionlint:latest .github/workflows/release.yml \
            && echo "  ok    actionlint clean" || { echo "  FAIL  actionlint"; fail=1; }
    fi
    # the kit's name: wdb-<tag>-x86_64.tar.gz, with lib/libVkLayer_wdb_afr.so inside (what bcn_prebuilt extracts)
    grep -q 'name=wdb-\$version-x86_64' "$REPO/wdb/scripts/package.sh" && echo "  ok    package.sh names the kit wdb-<version>-x86_64" || { echo "  FAIL  kit name"; fail=1; }
    grep -q 'wdb-\$GITHUB_REF_NAME-x86_64.tar.gz' "$f" && echo "  ok    workflow collects wdb-<tag>-x86_64.tar.gz" || { echo "  FAIL  workflow kit name"; fail=1; }
    local kit; kit="$(ls "$REPO"/wdb/dist/wdb-*-x86_64.tar.gz 2>/dev/null | head -n 1 || true)"
    if [[ -n "$kit" ]]; then
        tar -tzf "$kit" | grep -E '^wdb-[A-Za-z0-9._+-]+-x86_64/lib/libVkLayer_wdb_afr.so$' >/dev/null \
            && echo "  ok    $(basename "$kit") has lib/libVkLayer_wdb_afr.so where bcn_prebuilt looks" || { echo "  FAIL  kit layout"; fail=1; }
    else
        echo "  skip  no wdb/dist kit (run wdb/scripts/build-sniper.sh first; E2E_ALLOW_SKIP=1 allows it)"; [[ "${E2E_ALLOW_SKIP:-0}" == 1 ]] || { echo "  FAIL  kit layout not checked"; fail=1; }
    fi
    return $fail
}

case "$WHAT" in
    debian)   run_debian || RC=1 ;;
    arch)     run_arch || RC=1 ;;
    workflow) run_workflow || RC=1 ;;
    citests)  run_ci_tests || RC=1 ;;
    debian-root) run_debian_root || RC=1 ;;
    all)      run_workflow || RC=1; run_debian || RC=1; run_debian_root || RC=1; run_arch || RC=1; run_ci_tests || RC=1 ;;
    *) echo "usage: $0 [debian|debian-root|arch|workflow|citests|all]" >&2; exit 2 ;;
esac
[[ $RC == 0 ]] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
