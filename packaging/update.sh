#!/bin/bash
# Update meat³ to the latest version from GitHub:
#   sudo /opt/meat3/update.sh             the installed meat3, from its own clone in /var/lib/meat3/src
#   ~/meat3/packaging/update.sh           from your own checkout, as your normal user
# Pulls, reinstalls to /opt/meat3, rebuilds the meat3_smu module only if it changed, restarts meat3d.
# When the Wendy's Double Baconator layer is installed, install.sh rebuilds it if (and only if) wdb/ changed.
# Frame generation (packaging/framegen.sh) is kept: its kit is fetched again only when this version names another one, and
# missing parts (AMD's DLLs, run-time libraries; MEAT3_FG_DEPS=1 below) are filled in.
# The GUI/TUI update button runs the installed copy (/opt/meat3/update.sh <source>) as root via meat3d. In a user's checkout
# git then runs as the checkout's owner so .git never gets root-owned files.
set -euo pipefail
PREFIX=/opt/meat3
COPY=/var/lib/meat3/src                          # meat3's own clone, root-owned (meat3/core/updater.py makes it too)
HERE="$(cd "$(dirname "$0")" && pwd)"
if [[ -n "${1:-}" ]]; then SRC="$1"
elif [[ "$HERE" == "$PREFIX" && -s "$PREFIX/UPDATE_URL" ]]; then SRC="$COPY"
elif [[ "$HERE" == "$PREFIX" ]]; then SRC="$(cat "$PREFIX/SOURCE")"
else SRC="$(cd "$HERE/.." && pwd)"; fi

OWN=0 OLD=""
if [[ "$SRC" == "$COPY" ]]; then
    [[ $EUID -eq 0 ]] || { echo "run this with sudo"; exit 1; }
    OWN=1
    OLD="$(cat "$PREFIX/COMMIT" 2>/dev/null || true)"
    MEAT3_UPDATE_URL="$(cat "$PREFIX/UPDATE_URL")"
    MEAT3_UPDATE_BRANCH="$(cat "$PREFIX/UPDATE_BRANCH")"
    SUDO_USER="$(cat "$PREFIX/OWNER")"           # install.sh keeps this user in group meat3
    export MEAT3_UPDATE_URL MEAT3_UPDATE_BRANCH SUDO_USER GIT_TERMINAL_PROMPT=0
    if [[ ! -d "$COPY/.git" ]]; then
        echo "== fetching meat3 into $COPY"
        rm -rf "$COPY"; mkdir -p "$(dirname "$COPY")"
        git clone --quiet --branch "$MEAT3_UPDATE_BRANCH" "$MEAT3_UPDATE_URL" "$COPY"
    fi
fi
cd "$SRC"
OWNER="$(stat -c %U "$SRC")"
g() {
    if [[ $EUID -eq 0 && "$OWNER" != root ]]; then runuser -u "$OWNER" -- git -C "$SRC" "$@"; else git -C "$SRC" "$@"; fi
}
echo "== meat3 update $(date '+%F %T') in $SRC"

if [[ $OWN == 0 ]]; then
# A branch without an upstream (one fetched from a bundle file, or a detached HEAD) has nothing for "git pull" to follow: say what to
# do instead, before anything is touched.
if ! g rev-parse --abbrev-ref --symbolic-full-name '@{upstream}' >/dev/null 2>&1; then
    branch="$(g symbolic-ref --quiet --short HEAD 2>/dev/null || true)"
    echo
    if [[ -n "$branch" ]]; then
        echo "This checkout is on the branch '$branch', which has no upstream (a branch fetched from a bundle file has none),"
    else
        echo "This checkout is not on a branch (detached HEAD), so it has no upstream"
    fi
    echo "so there is nothing for 'git pull' to follow. Nothing was changed."
    echo "To update: fetch a new bundle into this branch, check it out, and re-run the install line you used the first time:"
    echo "   git fetch <bundle file> <branch in the bundle>:$branch   (then git checkout $branch)"
    echo "   MEAT3_BCN_KIT=<kit file> ./packaging/install.sh --no-kmod --baconator"
    echo "(docs/baconator.md, 'Updating an installed meat3 to the switch')"
    exit 1
fi

old="$(g rev-parse HEAD)"
if ! g pull --ff-only; then
    echo
    echo "git pull failed. If you edited files in $SRC, keep your changes with 'git stash' or"
    echo "throw them away with 'git checkout -- .', then run this again."
    exit 1
fi
else
# meat3's own clone: nobody edits it, so it is simply set to the newest release (the highest vX.Y.Z tag).
g remote set-url origin "$MEAT3_UPDATE_URL"
g fetch --quiet --tags --force origin "+refs/heads/$MEAT3_UPDATE_BRANCH:refs/remotes/origin/$MEAT3_UPDATE_BRANCH"
release="$(g tag -l 'v*' | grep -E '^v[0-9]+[.][0-9]+[.][0-9]+$' | sort -V | tail -n 1 || true)"
if [[ -z "$release" ]]; then
    echo "No release of meat3 is published yet: nothing to install. Nothing was changed."
    exit 0
fi
echo "== newest release: $release"
g checkout --quiet --force -B "$MEAT3_UPDATE_BRANCH" "refs/tags/$release"
g branch --quiet --set-upstream-to "origin/$MEAT3_UPDATE_BRANCH" "$MEAT3_UPDATE_BRANCH"
old="$(g rev-parse --quiet --verify "$OLD^{commit}" 2>/dev/null || true)"     # empty: the installed build is not on GitHub
fi
new="$(g rev-parse HEAD)"

if [[ "$old" == "$new" ]]; then
    echo "== already on the latest version ($(g describe --always)); reinstalling anyway"
elif [[ -z "$old" ]]; then
    echo "== installing $(g rev-parse --short "$new") (the installed build is not in the published history)"
else
    echo "== updated $(g rev-parse --short "$old") -> $(g rev-parse --short "$new"):"
    g log --format='   %h %s' "$old..$new"
fi

FLAGS=(--no-deps)
if [[ -z "$old" ]]; then
    FLAGS=()                                     # unknown starting point: check everything
elif [[ "$old" != "$new" ]] && ! g diff --quiet "$old" "$new" -- packaging/install.sh; then
    FLAGS=()                                     # installer changed: let it check dependencies again
fi
if [[ -n "$old" ]] && { [[ "$old" == "$new" ]] || g diff --quiet "$old" "$new" -- kmod/; }; then
    FLAGS+=(--no-kmod)                           # kernel module unchanged: skip the DKMS rebuild
fi
if [[ -e /usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so ]]; then
    if [[ -n "$old" && "$old" != "$new" ]] && ! g diff --quiet "$old" "$new" -- wdb/; then
        echo "== Wendy's Double Baconator layer changed: rebuilding it (a container build can take several minutes)"
    fi
fi
[[ $EUID -eq 0 && $OWN == 0 ]] && export SUDO_USER="$OWNER"   # installer adds this user (not root) to group meat3
MEAT3_FG_DEPS=1 "$SRC/packaging/install.sh" "${FLAGS[@]}"

echo
echo "== done: meat3d restarted with $(g describe --always). Reopen the meat3 window (or meat3-tui)."
