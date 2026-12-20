#!/bin/sh
# Install the WDB Vulkan layer for the current user. Idempotent.
# Run from the extracted tarball: ./install.sh
set -eu

here=$(cd "$(dirname "$0")" && pwd)
libdir=$HOME/.local/lib/wdb
manifest_dir=${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d
so=$libdir/libVkLayer_wdb_afr.so
manifest=$manifest_dir/VkLayer_wdb_afr.json

for f in lib/libVkLayer_wdb_afr.so VkLayer_wdb_afr.json.in; do
  [ -f "$here/$f" ] || { echo "install: missing $here/$f" >&2; exit 1; }
done

mkdir -p "$libdir" "$manifest_dir"

# Copy then rename so a running process that has the old library mapped is not corrupted.
cp "$here/lib/libVkLayer_wdb_afr.so" "$so.new"
chmod 0755 "$so.new"
mv -f "$so.new" "$so"

# Escape characters that are special in a sed replacement.
esc=$(printf '%s' "$so" | sed 's/[\\|&]/\\&/g')
sed "s|@WDB_LIBRARY_PATH@|$esc|" "$here/VkLayer_wdb_afr.json.in" > "$manifest.new"
mv -f "$manifest.new" "$manifest"

echo "Installed layer library: $so"
echo "Installed manifest:      $manifest"
echo "Enable per game with WDB_ENABLE=1 (disable with WDB_DISABLE=1)."
