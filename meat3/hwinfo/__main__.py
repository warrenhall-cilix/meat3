"""python3 -m meat3.hwinfo [section ...] [--text|--html|--json] [--show-ids] [--root DIR] [--list]

Prints the System page's data without the daemon and without installing meat3. As an ordinary user the values only
root can read (SMBIOS memory modules, NVMe health, config space beyond 64 bytes) say "not available"; run it with
sudo to get them. Identifiers are hidden unless --show-ids is given. Read-only."""
from __future__ import annotations

import argparse
import json
import sys

from . import SECTIONS, SECTION_IDS, collect
from . import readers, report
from .util import Ctx


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="python3 -m meat3.hwinfo", description=__doc__.split("\n\n")[0])
    ap.add_argument("sections", nargs="*", help="section ids (default: all); see --list")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--text", action="store_true", help="plain text (default)")
    g.add_argument("--html", action="store_true", help="HTML report")
    g.add_argument("--json", action="store_true", help="the raw tree")
    ap.add_argument("--show-ids", action="store_true", help="show serial numbers, UUIDs, MAC addresses and other identifiers")
    ap.add_argument("--root", default="/", help="read from this directory instead of / (test fixtures)")
    ap.add_argument("--list", action="store_true", help="list the section ids")
    a = ap.parse_args(argv)
    if a.list:
        for s in SECTIONS:
            print(f"{s[0]:10} {s[1]}")
        return 0
    bad = [s for s in a.sections if s not in SECTION_IDS]
    if bad:
        print(f"unknown section: {', '.join(bad)} (try --list)", file=sys.stderr)
        return 2
    live = a.root == "/"
    ctx = readers.live_ctx() if live else Ctx(a.root)
    trees = [collect(s, ctx) for s in (a.sections or SECTION_IDS)]
    if a.json:
        print(json.dumps(trees, indent=1))
    elif a.html:
        print(report.to_html(trees, a.show_ids))
    else:
        print(report.to_text(trees, a.show_ids))
    return 0


if __name__ == "__main__":
    sys.exit(main())
