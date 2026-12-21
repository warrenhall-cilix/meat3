#!/bin/bash
# meat³ installer. Run as your normal user from the repo root:  ./packaging/install.sh
#   --no-deps   skip distro package installation
#   --uninstall remove meat3 (keeps /etc/meat3/config.json)
#   --kmod      build the meat3_smu kernel module even without an RDNA4 GPU present
#   --no-kmod   don't (re)build the meat3_smu kernel module
#   --web       also run the read-only web UI (port 8733) as a service
#   --headless  server without a desktop: skip Qt and MangoHud (use meat3-tui or --web); remembered
#   --desktop   undo an earlier --headless
#   --baconator     build and install the Wendy's Double Baconator Vulkan layer (container build, else the release kit,
#                   else a native build); without either flag it is installed when two or more discrete AMD GPUs are present
#                   or when it is already installed, so updates keep it
#   --no-baconator  neither install nor update the layer (an installed one is left alone; --uninstall removes it)
#   --framegen      install frame generation on the second GPU (the Framenator tab) in /usr/local/lib/meat3-fg; without
#                   either flag it is installed on a desktop with two or more graphics cards, or when it is already installed
#   --no-framegen   neither install nor update it
#   --framegen-motion  also download the files that get a game's motion data out of it (d4r, 176 MB; also a button in the tab)
set -euo pipefail
if [[ $EUID -eq 0 ]] && ! command -v sudo >/dev/null; then sudo() { "$@"; }; fi   # e.g. Proxmox as root
PREFIX=/opt/meat3
SRC="$(cd "$(dirname "$0")/.." && pwd)"
USER_NAME="${SUDO_USER:-${USER:-$(id -un)}}"
# shellcheck source=packaging/baconator.sh
. "$SRC/packaging/baconator.sh"
# shellcheck source=packaging/framegen.sh
. "$SRC/packaging/framegen.sh"

if [[ "${1:-}" == "--uninstall" ]]; then
    for u in meat3-web.service meat3d.service; do      # one at a time: a missing unit fails the whole call
        sudo systemctl disable --now "$u" 2>/dev/null || true
    done
    sudo rm -rf "$PREFIX" /var/lib/meat3/src /etc/systemd/system/meat3d.service /etc/systemd/system/meat3-web.service /usr/local/bin/meat3-web /usr/local/bin/meat3 /usr/local/bin/meat3d /usr/local/bin/meat3-cotune /usr/local/bin/meat3-tui \
        /usr/local/bin/meat3-gputune /usr/local/bin/meat3-skutable /usr/local/bin/meat3-smufw /usr/local/bin/meat3-fasttiming /usr/local/bin/meat3-stress /usr/local/bin/meat3-bin /usr/local/bin/meat3-baconator /usr/local/bin/meat3-fg /usr/share/applications/meat3.desktop /etc/modules-load.d/meat3-smu.conf /etc/tmpfiles.d/meat3.conf
    bcn_uninstall
    fg_uninstall "$USER_NAME"
    if command -v dkms >/dev/null && dkms status meat3_smu 2>/dev/null | grep -q meat3_smu; then
        sudo dkms remove meat3_smu/0.1 --all || true
    fi
    sudo rmdir /var/lib/meat3 2>/dev/null || true            # only when empty: tuning results are kept
    sudo rm -rf /usr/src/meat3_smu-0.1
    sudo systemctl daemon-reload
    echo "meat3 removed (config kept in /etc/meat3)"; exit 0
fi

WANT_KMOD=0
[[ " $* " == *" --kmod "* ]] && WANT_KMOD=1
for ip in /sys/class/drm/card*/device/ip_discovery/die/0; do      # RDNA4 dGPU = GC 12.x + MP1 14.x
    [[ -f "$ip/GC/0/major" && -f "$ip/MP1/0/major" ]] || continue
    [[ "$(cat "$ip/GC/0/major")" == 12 && "$(cat "$ip/MP1/0/major")" == 14 ]] && WANT_KMOD=1
done
[[ " $* " == *" --no-kmod "* ]] && WANT_KMOD=0
DESKTOP=1
[[ " $* " == *" --headless "* || -f "$PREFIX/HEADLESS" ]] && DESKTOP=0   # remembered for updates
[[ " $* " == *" --desktop "* ]] && DESKTOP=1
WANT_BCN=auto
[[ " $* " == *" --baconator "* ]] && WANT_BCN=1
[[ " $* " == *" --no-baconator "* ]] && WANT_BCN=0
WANT_FG=auto
[[ " $* " == *" --framegen "* ]] && WANT_FG=1
[[ " $* " == *" --no-framegen "* ]] && WANT_FG=0
WANT_FG_MOTION=0
[[ " $* " == *" --framegen-motion "* ]] && WANT_FG_MOTION=1
# A layer or kit given in MEAT3_BCN_KIT / MEAT3_BCN_SO that cannot be used stops the install before anything is changed.
bcn_preflight "$WANT_BCN" || exit 1
NO_DEPS=0
[[ " $* " == *" --no-deps "* ]] && NO_DEPS=1
WANT_WEB=0
[[ " $* " == *" --web "* ]] && WANT_WEB=1

if [[ " $* " != *" --no-deps "* ]]; then
    if command -v pacman >/dev/null; then
        sudo pacman -S --needed --noconfirm python python-evdev python-psutil lm_sensors i2c-tools git smartmontools
        if [[ $DESKTOP == 1 ]]; then sudo pacman -S --needed --noconfirm pyside6 mangohud; fi
        if [[ $WANT_KMOD == 1 ]]; then
            sudo pacman -S --needed --noconfirm dkms
            for k in $(pacman -Qq | grep -E '^linux(-[a-z0-9-]+)?$' | grep -v -- '-headers$'); do
                pacman -Si "$k-headers" >/dev/null 2>&1 && sudo pacman -S --needed --noconfirm "$k-headers"
            done
        fi
        pacman -Qq nvidia-utils >/dev/null 2>&1 && sudo pacman -S --needed --noconfirm python-nvidia-ml-py || true
        echo "Optional (AMD CPU Infinity Fabric / SMU telemetry): install ryzen_smu-dkms-git from the AUR"
    elif command -v apt-get >/dev/null; then
        sudo apt-get install -y python3 python3-evdev python3-psutil lm-sensors i2c-tools git smartmontools || true
        if [[ $DESKTOP == 1 ]]; then sudo apt-get install -y python3-pyside6.qtwidgets mangohud || true; fi
        if [[ $WANT_KMOD == 1 ]]; then sudo apt-get install -y dkms "linux-headers-$(uname -r)" || true; fi
        command -v nvidia-smi >/dev/null && (sudo apt-get install -y python3-pynvml || pip3 install --user nvidia-ml-py) || true
    elif command -v dnf >/dev/null; then
        sudo dnf install -y python3 python3-evdev python3-psutil lm_sensors i2c-tools git smartmontools || true
        if [[ $DESKTOP == 1 ]]; then sudo dnf install -y python3-pyside6 mangohud || true; fi
        if [[ $WANT_KMOD == 1 ]]; then sudo dnf install -y dkms kernel-devel || true; fi
        command -v nvidia-smi >/dev/null && pip3 install --user nvidia-ml-py || true
    else
        echo "Unknown distro: install PySide6, python-evdev, psutil, (nvidia-ml-py for NVIDIA) manually"
    fi
fi

echo "== installing to $PREFIX"
sudo rm -rf "$PREFIX"
sudo mkdir -p "$PREFIX"
sudo cp -r "$SRC/meat3" "$SRC/README.md" "$SRC/PROTOCOL.md" "$PREFIX/"
sudo find "$PREFIX" -name "__pycache__" -prune -exec rm -rf {} +
if [[ $DESKTOP == 0 ]]; then sudo touch "$PREFIX/HEADLESS"; fi
# run git as the checkout's owner: as root (the update button) describe --dirty rewrites .git/index root-owned
GIT=(git -C "$SRC")
SRC_OWNER="$(stat -c %U "$SRC")"
OWNER="$SRC_OWNER"                              # for packaging/baconator.sh
[[ $EUID -eq 0 && "$SRC_OWNER" != root ]] && GIT=(runuser -u "$SRC_OWNER" -- git -C "$SRC")
VER="$("${GIT[@]}" describe --always --dirty 2>/dev/null || echo unknown)"
echo "$VER" | sudo tee "$PREFIX/VERSION" >/dev/null
# Where updates come from. meat3d keeps its own clone of UPDATE_URL in /var/lib/meat3/src, so the folder this was installed
# from can be deleted. Only a checkout it cannot clone by itself (a local path as remote, a branch without an upstream, a URL
# with a login in it) is recorded in SOURCE instead, and has to stay where it is.
UPD_URL="${MEAT3_UPDATE_URL:-}" UPD_BRANCH="${MEAT3_UPDATE_BRANCH:-master}"
if [[ -z "$UPD_URL" && ! -e "$SRC/.git" ]]; then
    UPD_URL=https://github.com/warrenhall-cilix/meat3.git              # a downloaded archive
elif [[ -z "$UPD_URL" ]]; then
    up_branch="$("${GIT[@]}" symbolic-ref --quiet --short HEAD 2>/dev/null || true)"
    up_remote="$("${GIT[@]}" config "branch.$up_branch.remote" 2>/dev/null || true)"
    up_merge="$("${GIT[@]}" config "branch.$up_branch.merge" 2>/dev/null || true)"
    if [[ -n "$up_remote" && -n "$up_merge" ]]; then
        UPD_BRANCH="${up_merge#refs/heads/}"
        UPD_URL="$("${GIT[@]}" remote get-url "$up_remote" 2>/dev/null || true)"
        UPD_URL="${UPD_URL/#git@github.com:/https://github.com/}"
        UPD_URL="${UPD_URL/#ssh:\/\/git@github.com\//https://github.com/}"
        [[ "$UPD_URL" == https://* && "$UPD_URL" != *@* ]] || UPD_URL=""
    fi
fi
{ "${GIT[@]}" rev-parse HEAD 2>/dev/null || true; } | sudo tee "$PREFIX/COMMIT" >/dev/null
echo "$USER_NAME" | sudo tee "$PREFIX/OWNER" >/dev/null                # may press the update button (as may root)
if [[ -n "$UPD_URL" ]]; then
    echo "$UPD_URL" | sudo tee "$PREFIX/UPDATE_URL" >/dev/null
    echo "$UPD_BRANCH" | sudo tee "$PREFIX/UPDATE_BRANCH" >/dev/null
else
    echo "$SRC" | sudo tee "$PREFIX/SOURCE" >/dev/null
fi
sudo install -m 755 "$SRC/packaging/update.sh" "$PREFIX/update.sh"

sudo tee /usr/local/bin/meat3d >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.daemon "\$@"
EOF
sudo tee /usr/local/bin/meat3 >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.gui "\$@"
EOF
sudo tee /usr/local/bin/meat3-cotune >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.cotune "\$@"
EOF
sudo tee /usr/local/bin/meat3-tui >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.tui "\$@"
EOF
sudo tee /usr/local/bin/meat3-web >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.web "\$@"
EOF
sudo tee /usr/local/bin/meat3-gputune >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.gputune "\$@"
EOF
sudo tee /usr/local/bin/meat3-skutable >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.skutable "\$@"
EOF
sudo tee /usr/local/bin/meat3-smufw >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.smufw "\$@"
EOF
sudo tee /usr/local/bin/meat3-fasttiming >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.fasttiming "\$@"
EOF
sudo tee /usr/local/bin/meat3-stress >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.stresstest "\$@"
EOF
sudo tee /usr/local/bin/meat3-bin >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.cpubin "\$@"
EOF
sudo tee /usr/local/bin/meat3-baconator >/dev/null <<EOF
#!/bin/sh
cd $PREFIX && exec /usr/bin/python3 -m meat3.baconator "\$@"
EOF
sudo tee /usr/local/bin/meat3-fg >/dev/null <<EOF
#!/bin/sh
MEAT3_CWD="\$PWD"; export MEAT3_CWD; cd $PREFIX && exec /usr/bin/python3 -m meat3.framegen "\$@"
EOF
sudo chmod 755 /usr/local/bin/meat3-web /usr/local/bin/meat3 /usr/local/bin/meat3d /usr/local/bin/meat3-cotune /usr/local/bin/meat3-tui \
    /usr/local/bin/meat3-gputune /usr/local/bin/meat3-skutable /usr/local/bin/meat3-smufw /usr/local/bin/meat3-fasttiming /usr/local/bin/meat3-stress /usr/local/bin/meat3-bin /usr/local/bin/meat3-baconator /usr/local/bin/meat3-fg

echo "== group 'meat3' (allowed to apply overclocks / change OSD)"
getent group meat3 >/dev/null || sudo groupadd --system meat3
sudo usermod -aG meat3 "$USER_NAME"

sudo mkdir -p /etc/meat3
[[ -f /etc/meat3/config.json ]] || sudo cp "$SRC/packaging/config.default.json" /etc/meat3/config.json

echo "== kernel modules for sensors (loaded at boot)"
sudo mkdir -p /etc/modules-load.d /etc/tmpfiles.d /etc/systemd/system   # minimal images lack some (kept by --uninstall, like any system directory)
MODS=""
for m in i2c-dev msr amd_uncore ryzen_smu it87 nct6775 nct6683 drivetemp; do
    modinfo "$m" >/dev/null 2>&1 && MODS="$MODS$m"$'\n'
done
printf '%s' "$MODS" | sudo tee /etc/modules-load.d/meat3.conf >/dev/null
modinfo it87 >/dev/null 2>&1 && sudo mkdir -p /etc/modprobe.d && echo "options it87 ignore_resource_conflict=1" | sudo tee /etc/modprobe.d/meat3-it87.conf >/dev/null
for m in $MODS; do sudo modprobe "$m" 2>/dev/null || true; done

if [[ $WANT_KMOD == 1 ]]; then
    echo "== meat3_smu kernel module (RDNA4 hidden firmware metrics, read-only)"
    if command -v dkms >/dev/null; then
        if dkms status meat3_smu 2>/dev/null | grep -q meat3_smu; then
            sudo dkms remove meat3_smu/0.1 --all >/dev/null 2>&1 || true
        fi
        sudo rm -rf /usr/src/meat3_smu-0.1
        sudo cp -r "$SRC/kmod/meat3_smu" /usr/src/meat3_smu-0.1
        if sudo dkms install meat3_smu/0.1; then
            echo meat3_smu | sudo tee /etc/modules-load.d/meat3-smu.conf >/dev/null
            sudo modprobe meat3_smu || echo "   (modprobe meat3_smu failed; see dmesg)"
        else
            echo "   dkms build failed (kernel headers installed?); hidden metrics stay off"
        fi
    else
        echo "   dkms not found; install it and re-run with --kmod for the hidden RDNA4 metrics"
    fi
fi

# The layer is optional and slow to build: a failure is reported and the install carries on (exit status 1 at the
# very end only when --baconator was given). Done before the daemon restarts so that it sees the layer at start.
BCN_RC=0
bcn_install "$WANT_BCN" || BCN_RC=$?
# Frame generation, the same way: optional, a failure never stops the install
fg_install "$WANT_FG" "$WANT_FG_MOTION" || BCN_RC=1

# /tmp/meat3 made by root at every boot and never aged (see the file); meat3d also moves aside one it did not make
sudo install -m644 "$SRC/packaging/meat3.tmpfiles" /etc/tmpfiles.d/meat3.conf
sudo systemd-tmpfiles --create /etc/tmpfiles.d/meat3.conf 2>/dev/null || true
sudo cp "$SRC/packaging/meat3d.service" /etc/systemd/system/meat3d.service
sudo cp "$SRC/packaging/meat3-web.service" /etc/systemd/system/meat3-web.service
if [[ $DESKTOP == 1 ]]; then
    sudo mkdir -p /usr/share/applications
    sudo cp "$SRC/packaging/meat3.desktop" /usr/share/applications/meat3.desktop
else
    sudo rm -f /usr/share/applications/meat3.desktop
fi
sudo /usr/local/bin/meat3-web --gen-token >/dev/null      # web UI login token (kept on reinstall)
# flush everything to disk before the daemon (and maybe an overclocking test) starts: a hard hang soon
# after an install otherwise leaves files such as VERSION/UPDATE_URL empty, and the updater doesn't know where to look
sync
sudo systemctl daemon-reload
sudo systemctl enable meat3d.service
sudo systemctl restart meat3d.service     # restart, not just start: a running daemon keeps old code
if [[ $WANT_WEB == 1 ]]; then sudo systemctl enable meat3-web.service; fi
if systemctl is-enabled --quiet meat3-web.service 2>/dev/null || systemctl is-active --quiet meat3-web.service; then
    sudo systemctl restart meat3-web.service      # also when started by hand: a running one keeps old code
fi
sleep 2
systemctl --no-pager --lines=5 status meat3d.service || true
echo
echo "Installed meat3 $VER"
if systemctl is-enabled --quiet meat3-web.service 2>/dev/null; then
    if [[ -t 1 ]]; then              # only to a terminal: update runs log to a file
        echo "Web UI (read-only). Log in with:"
        sudo /usr/local/bin/meat3-web --url | sed 's/^/   /'
    else
        echo "Web UI (read-only) on port 8733. Login link: sudo meat3-web --url"
    fi
fi
echo "Done. Log out and back in once (group membership), then run: meat3"
echo "OSD hotkey: Right Ctrl + F12. In-game overlay: see README (MangoHud)."
if bcn_installed; then echo "Wendy's Double Baconator: installed. Launch options: meat3-baconator launch  (docs/baconator.md)"; fi
if fg_installed; then echo "Frame generation (Framenator tab): installed in $FG_ROOT. Check it with: meat3-fg doctor"; fi
exit "$BCN_RC"
