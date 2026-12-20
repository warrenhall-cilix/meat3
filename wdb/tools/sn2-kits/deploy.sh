#!/usr/bin/env bash
# Runs from the Mac. Copies the kits and twviewer to the rig and builds twviewer into twviewer-fg/.
# The old binary in ~/wdb-test/twocard/twviewer/ is never touched. Needs rsync on both ends. # VERIFY
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
wdb=$(cd "$here/../.." && pwd)
HOST=${RIG_HOST:?set RIG_HOST=user@address of the test PC}
SSH_OPTS=(-o "HostKeyAlias=${HOST#*@}" -o StrictHostKeyChecking=yes)
# shellcheck disable=SC2029  # the command strings are meant to expand here
ssh_rig() { ssh "${SSH_OPTS[@]}" "$HOST" "$@"; }

KITS_REL="wdb-test/twocard/kits"

ssh_rig "mkdir -p ~/$KITS_REL/tools ~/$KITS_REL/src/layer/pair ~/$KITS_REL/dlss-dlls ~/wdb-test/twocard/twviewer-fg"

# The kits themselves. No --delete at the top level: dlss-dlls/ is the tester's drop folder.
rsync -a -e "ssh ${SSH_OPTS[*]}" --exclude 'dlss-dlls/' "$here/" "$HOST:$KITS_REL/"
# twviewer's source. build.sh includes ../../src, so kits/src/ carries the one header it needs.
rsync -a --delete -e "ssh ${SSH_OPTS[*]}" --exclude 'out/' "$wdb/tools/twviewer/" "$HOST:$KITS_REL/tools/twviewer/"
rsync -a -e "ssh ${SSH_OPTS[*]}" "$wdb/src/layer/pair/pair_tw_proto.h" "$HOST:$KITS_REL/src/layer/pair/"

ssh_rig "chmod +x ~/$KITS_REL/*.sh ~/$KITS_REL/neuralhub/*.sh ~/$KITS_REL/tools/twviewer/build.sh"
# Build beside, then swap by rename: a viewer that is running keeps its old inode, and the g++ output is never written over it.
ssh_rig "cd ~/$KITS_REL/tools/twviewer && rm -rf ~/wdb-test/twocard/twviewer-fg.new && bash build.sh ~/wdb-test/twocard/twviewer-fg.new && mkdir -p ~/wdb-test/twocard/twviewer-fg && mv -f ~/wdb-test/twocard/twviewer-fg.new/twviewer ~/wdb-test/twocard/twviewer-fg/twviewer && cp -f ~/wdb-test/twocard/twviewer-fg.new/*.inc ~/wdb-test/twocard/twviewer-fg/ && rm -rf ~/wdb-test/twocard/twviewer-fg.new"
echo "deployed to ~/$KITS_REL; twviewer built in ~/wdb-test/twocard/twviewer-fg/"
