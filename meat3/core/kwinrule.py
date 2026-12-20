"""The KWin window rule that keeps the frame-generation window (AMD's helper or the built-in viewer) above a fullscreen game.

KWin stacks an active fullscreen window above keep-above windows; only a rule that forces the helper into the "overlay"
layer puts it on top while the game stays in real fullscreen. The rules live in the user's kwinrulesrc. This module only
ever touches its own group and its own entry in `[General] Order=`; every other byte of the file is kept.

A file in the older layout (`[General] count=` / `rules=`) is refused, not converted: writing those keys made KWin rewrite
the file and drop another rule on the test machine (2026-12-14)."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile

GROUP = "wdbfgh"
RULE = (("Description", "meat3 frame generation window above fullscreen games"), ("layer", "overlay"), ("layerrule", "2"),
        ("wmclass", "^(fghelper|twviewer)"), ("wmclassmatch", "3"))     # 3: regular expression
BACKUP_SUFFIX = ".meat3-backup"


def path() -> str:
    """The session's kwinrulesrc. MEAT3_FG_KWINRULES overrides (a trial copy of meat3 runs with its own XDG_CONFIG_HOME)."""
    p = os.environ.get("MEAT3_FG_KWINRULES")
    if p:
        return p
    return os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"), "kwinrulesrc")


def _groups(text: str) -> list:
    """[(name or None for the text before the first group, [lines with their line ends])] in file order."""
    out = [(None, [])]
    for line in text.splitlines(keepends=True):
        m = re.match(r"\[(.*)\]\s*$", line)
        if m:
            out.append((m.group(1), [line]))
        else:
            out[-1][1].append(line)
    return out


def _key(line: str):
    return line.split("=", 1)[0].strip() if "=" in line and not line.lstrip().startswith(("#", ";")) else None


def _order(lines: list):
    for i, line in enumerate(lines):
        if _key(line) == "Order":
            return i, [x for x in line.split("=", 1)[1].strip().split(",") if x]
    return None, []


def _old_layout(groups: list) -> bool:
    return any(_key(line) in ("count", "rules") for name, lines in groups if name == "General" for line in lines)


def _join(groups: list) -> str:
    return "".join("".join(lines) for _, lines in groups)


def installed(text: str) -> bool:
    groups = _groups(text)
    has = any(name == GROUP for name, _ in groups)
    in_order = any(GROUP in _order(lines)[1] for name, lines in groups if name == "General")
    return has and in_order


def with_rule(text: str) -> str:
    """The file's text with our rule in it. ValueError for a layout this module will not edit."""
    groups = _groups(text)
    if _old_layout(groups):
        raise ValueError("kwinrulesrc uses the old count/rules layout")
    if sum(1 for name, _ in groups if name == "General") > 1:
        raise ValueError("kwinrulesrc has more than one [General] group")
    if text and not text.endswith("\n"):
        groups[-1][1].append("\n")
    groups = [(n, l) for n, l in groups if n != GROUP]          # ours is always rewritten whole
    gen = next((l for n, l in groups if n == "General"), None)
    if gen is None:
        if _join(groups).strip():
            groups.append((None, ["\n"]))
        groups.append(("General", ["[General]\n", f"Order={GROUP}\n"]))
    else:
        i, names = _order(gen)
        if GROUP not in names:
            line = "Order=" + ",".join(names + [GROUP]) + "\n"
            if i is None:
                gen.insert(1, line)
            else:
                gen[i] = line
    body = ["[%s]\n" % GROUP] + ["%s=%s\n" % kv for kv in RULE]
    if not _join(groups).endswith("\n\n"):
        groups.append((None, ["\n"]))
    groups.append((GROUP, body))
    return _join(groups)


def without_rule(text: str) -> str:
    groups = _groups(text)
    if _old_layout(groups):
        raise ValueError("kwinrulesrc uses the old count/rules layout")
    kept = []
    for name, lines in groups:
        if name == GROUP:
            while kept and kept[-1][1] and kept[-1][1][-1].strip() == "" and len(kept[-1][1]) > 1:
                kept[-1][1].pop()                               # the blank line we put in front of our group
            continue
        if name == "General":
            i, names = _order(lines)
            if i is not None and GROUP in names:
                names = [x for x in names if x != GROUP]
                lines = list(lines)
                lines[i] = "Order=" + ",".join(names) + "\n"
        kept.append((name, lines))
    return _join(kept)


def _write(p: str, text: str) -> None:
    d = os.path.dirname(p) or "."
    os.makedirs(d, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".kwinrulesrc.", dir=d)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as f:
            f.write(text)
        if os.path.exists(p):
            shutil.copymode(p, tmp)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def _read(p: str) -> str:
    try:
        with open(p, encoding="utf-8", newline="") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def reconfigure() -> bool:
    """Ask the running KWin to read its rules again. False when that could not be done."""
    if not shutil.which("qdbus6"):
        return False
    try:
        r = subprocess.run(["qdbus6", "org.kde.KWin", "/KWin", "org.kde.KWin.reconfigure"], capture_output=True, text=True,
                           timeout=10)
        return r.returncode == 0
    except Exception:
        return False


def _change(fn, backup: bool) -> str:
    """'' when the file already was as wanted, 'changed' when it was rewritten. ValueError / OSError otherwise."""
    p = path()
    old = _read(p)
    new = fn(old)
    if new == old:
        return ""
    if backup and old and not os.path.exists(p + BACKUP_SUFFIX):
        shutil.copy2(p, p + BACKUP_SUFFIX)      # once: the file as it was before meat3 first touched it
    _write(p, new)
    reconfigure()
    return "changed"


def install() -> str:
    return _change(with_rule, True)


def remove() -> str:
    return _change(without_rule, False)


def status() -> str:
    return "installed" if installed(_read(path())) else "absent"
