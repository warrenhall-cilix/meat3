#!/usr/bin/env bash
# check-kit-includes.sh <dir>: every quoted #include of a C / C++ source or header under <dir> must resolve (relative to the including
# file) to a file under <dir>. Used on the kit's translate/ tree by package.sh (before the tarball is written) and by
# scripts/test-kit-package.sh. Exit 1 and one line per unresolved include when something is missing.
set -u
dir=${1:?usage: check-kit-includes.sh <dir>}
bad=0
while IFS= read -r f; do
  while IFS= read -r inc; do
    [ -n "$inc" ] || continue
    if [ ! -f "$(dirname "$f")/$inc" ]; then echo "check-kit-includes: ${f#"$dir"/}: #include \"$inc\" is not in the kit" >&2; bad=1; fi
  done < <(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([^"]*\)".*/\1/p' "$f")
done < <(find "$dir" -type f \( -name '*.c' -o -name '*.cc' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' \) | sort)
exit "$bad"
