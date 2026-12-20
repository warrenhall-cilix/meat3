"""Rendering the trees: hiding of identifiers, plain text, HTML, and the flat list the search box uses.

Hiding is done here, from the `sens` flag of each row, so the GUI, the Copy button and both report formats
agree. Identifiers are hidden unless `show_ids` is true.
"""
from __future__ import annotations

import html
from typing import Iterator

from .util import HIDDEN

LEVEL_MARK = {"warn": "[!] ", "bad": "[!!] "}


def shown(row: list, show_ids: bool) -> str:
    """The value of a row as it may be displayed."""
    v = row[1]
    if row[2] and not show_ids and v and not v.startswith("not available"):
        return HIDDEN
    return v


def walk(node: dict, depth: int = 0, path: tuple = ()) -> Iterator[tuple[dict, int, tuple]]:
    yield node, depth, path
    for c in node.get("children", []):
        yield from walk(c, depth + 1, path + (node["title"],))


def to_text(trees: list[dict], show_ids: bool = False) -> str:
    out = ["meat³ hardware report" + ("" if show_ids else "  (serial numbers, UUIDs, MAC addresses and other identifiers hidden)"), ""]
    for t in trees:
        for node, depth, _ in walk(t):
            ind = "  " * depth
            out.append(f"{ind}{'=' if depth == 0 else '-'} {node['title']}")
            if node.get("note"):
                out.append(f"{ind}  ({node['note']})")
            w = max([len(r[0]) for r in node["rows"]] + [0])
            for r in node["rows"]:
                out.append(f"{ind}  {LEVEL_MARK.get(r[3], '')}{r[0]:<{w}} : {shown(r, show_ids)}")
            if node.get("pre"):
                out += [f"{ind}  {l}" for l in node["pre"].splitlines()]
            out.append("")
    return "\n".join(out).rstrip() + "\n"


def to_html(trees: list[dict], show_ids: bool = False) -> str:
    e = html.escape
    out = ["<!DOCTYPE html><html><head><meta charset='utf-8'><title>meat³ hardware report</title><style>",
           "body{font:14px system-ui,sans-serif;margin:2em;max-width:1100px}h1{font-size:20px}h2{border-bottom:1px solid #888;margin-top:1.6em}",
           "h3{margin:1.2em 0 .2em}table{border-collapse:collapse}td{padding:1px 14px 1px 0;vertical-align:top}td.k{color:#666;white-space:nowrap}",
           "tr.warn td.v{color:#a60}tr.bad td.v{color:#c00;font-weight:bold}pre{background:#f4f4f4;padding:6px;overflow:auto}.note{color:#666;font-style:italic}",
           "</style></head><body><h1>meat³ hardware report</h1>"]
    if not show_ids:
        out.append("<p class='note'>Serial numbers, UUIDs, MAC addresses and other identifiers are hidden.</p>")
    for t in trees:
        for node, depth, _ in walk(t):
            h = min(depth + 2, 4)
            out.append(f"<h{h}>{e(node['title'])}</h{h}>")
            if node.get("note"):
                out.append(f"<p class='note'>{e(node['note'])}</p>")
            if node["rows"]:
                out.append("<table>")
                for r in node["rows"]:
                    out.append(f"<tr class='{r[3]}'><td class='k'>{e(r[0])}</td><td class='v'>{LEVEL_MARK.get(r[3], '')}{e(shown(r, show_ids))}</td></tr>")
                out.append("</table>")
            if node.get("pre"):
                out.append(f"<pre>{e(node['pre'])}</pre>")
    out.append("</body></html>")
    return "\n".join(out)


def row_text(node: dict, row: list, show_ids: bool) -> str:
    return f"{row[0]}: {shown(row, show_ids)}"


def search(trees: list[dict], needle: str, show_ids: bool = False) -> list[tuple[dict, tuple]]:
    """Nodes whose title or any (displayed) row matches; hidden identifiers never match."""
    n = needle.strip().lower()
    hits = []
    if not n:
        return hits
    for t in trees:
        for node, depth, path in walk(t):
            if n in node["title"].lower() or any(n in r[0].lower() or n in shown(r, show_ids).lower() for r in node["rows"]) \
                    or n in node.get("pre", "").lower():
                hits.append((node, path))
    return hits
