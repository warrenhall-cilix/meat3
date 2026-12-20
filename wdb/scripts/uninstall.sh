#!/bin/sh
# Remove the WDB Vulkan layer for the current user. Idempotent.
set -eu

libdir=$HOME/.local/lib/wdb
manifest=${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d/VkLayer_wdb_afr.json

rm -f "$manifest" "$libdir/libVkLayer_wdb_afr.so" "$libdir/libVkLayer_wdb_afr.so.new"
rmdir "$libdir" 2>/dev/null || true

echo "Removed WDB layer manifest and library."
