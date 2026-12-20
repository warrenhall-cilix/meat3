#!/usr/bin/env python3
"""The version a merged pull request releases as: the newest vX.Y.Z tag, raised by the pull request's label.

    packaging/next_version.py [--tags "v0.3.0 v0.3.1 ..."] [--labels "minor,docs"]

No vX.Y.Z tag yet: counts from the version in packaging/arch/PKGBUILD. Label "major" raises X, "minor" raises Y,
anything else raises Z (a patch). Prints the new tag, such as v0.3.1. Used by .github/workflows/version.yml."""
from __future__ import annotations

import argparse
import os
import re
import subprocess

TAG = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def parse(tag: str):
    m = TAG.match(tag.strip())
    return tuple(int(x) for x in m.groups()) if m else None


def newest(tags) -> tuple | None:
    found = [v for v in (parse(t) for t in tags) if v]
    return max(found) if found else None


def pkgbuild_version(path: str = os.path.join(ROOT, "packaging", "arch", "PKGBUILD")) -> tuple:
    with open(path) as f:
        m = re.search(r"^pkgver=(\d+)\.(\d+)\.(\d+)", f.read(), re.M)
    return tuple(int(x) for x in m.groups()) if m else (0, 0, 0)


def bump(v: tuple, labels) -> tuple:
    low = {label.strip().lower() for label in labels if label.strip()}
    if "major" in low:
        return (v[0] + 1, 0, 0)
    if "minor" in low:
        return (v[0], v[1] + 1, 0)
    return (v[0], v[1], v[2] + 1)


def next_tag(tags, labels, base_if_none: tuple) -> str:
    return "v%d.%d.%d" % bump(newest(tags) or base_if_none, labels)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tags", help="space-separated tags (default: git tag -l 'v*')")
    ap.add_argument("--labels", default="", help="comma-separated labels of the merged pull request")
    a = ap.parse_args()
    tags = a.tags.split() if a.tags is not None else subprocess.run(
        ["git", "-C", ROOT, "tag", "-l", "v*"], capture_output=True, text=True, check=True).stdout.split()
    print(next_tag(tags, a.labels.split(","), pkgbuild_version()))


if __name__ == "__main__":
    main()
