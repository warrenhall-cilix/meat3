#!/usr/bin/env bash
# The kit's translate/ tree as package.sh assembles it (WDB_PACKAGE_TRANSLATE_ONLY, no build needed): every quoted #include of a packaged
# source resolves inside the packaged tree; and the checker itself fails on a tree with a missing header.
#   scripts/test-kit-package.sh
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
fail=0
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
ok() { echo "ok   $1"; }
bad() { echo "FAIL $1"; fail=1; }

WDB_PACKAGE_TRANSLATE_ONLY=$tmp/kit bash "$root/scripts/package.sh" > "$tmp/pkg.out" 2>&1 && ok "package.sh assembles the translate tree alone" || { bad "package.sh translate-only: $(cat "$tmp/pkg.out")"; }
[ -f "$tmp/kit/translate/tools/dxvk_tri/shaders.h" ] && ok "shaders.h is packaged at translate/tools/dxvk_tri/" || bad "shaders.h missing from translate/tools/dxvk_tri/"
n=$(find "$tmp/kit/translate" -name '*.cpp' | wc -l)
[ "$n" -ge 4 ] && ok "$n C++ sources packaged" || bad "only $n C++ sources packaged"
if "$root/scripts/check-kit-includes.sh" "$tmp/kit/translate" 2> "$tmp/chk.err"; then ok "every quoted include of the packaged sources resolves in the kit"; else bad "unresolved includes: $(cat "$tmp/chk.err")"; fi
# round 2 (2026-11-22): the packaged run_translate_hw.sh --pair runs a real pair, never the chaos mode (tests/tools/
# test_run_translate_hw_pair.py runs it with a fake wine; here the packaged copy itself)
rth=$tmp/kit/translate/scripts/run_translate_hw.sh
if [ -f "$rth" ] && ! grep -qE 'env_run\+=\([^)]*WDB_TEST_CHAOS=1' "$rth" && grep -q 'unset WDB_TEST_CHAOS' "$rth"; then
  ok "the packaged run_translate_hw.sh --pair exports no WDB_TEST_CHAOS"
else
  bad "the packaged run_translate_hw.sh still exports WDB_TEST_CHAOS under --pair (or is missing)"
fi
# the checker fails when a header is not shipped
rm "$tmp/kit/translate/tools/dxvk_tri/shaders.h"
if "$root/scripts/check-kit-includes.sh" "$tmp/kit/translate" 2> "$tmp/chk.err"; then bad "checker passed a tree without shaders.h"; else
  grep -q 'd3d11_tri.cpp.*dxvk_tri/shaders.h' "$tmp/chk.err" && grep -q 'd3d12_tri.cpp.*dxvk_tri/shaders.h' "$tmp/chk.err" && ok "checker names both programs when shaders.h is missing" || bad "checker output: $(cat "$tmp/chk.err")"
fi
[ "$fail" -eq 0 ] && echo "test-kit-package: PASS" || echo "test-kit-package: FAIL"
exit "$fail"
