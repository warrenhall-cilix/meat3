"""What meat3 needs from Steam: the installed games and two steam:// links. Reads Steam's files, never writes them.

Qt-free, stdlib only. The launch option itself is pasted by the user: Steam keeps it in memory and overwrites its file on exit.
"""
from __future__ import annotations

import glob
import os
import re
import shutil
import subprocess
from typing import Optional

ROOTS = ("~/.local/share/Steam", "~/.steam/steam", "~/.steam/root", "~/.var/app/com.valvesoftware.Steam/.local/share/Steam")
_PAIR = re.compile(r'^\s*"((?:[^"\\]|\\.)*)"\s+"((?:[^"\\]|\\.)*)"', re.M)
_NOT_A_GAME = re.compile(r"^(Proton\b|Steam Linux Runtime|Steamworks Common|SteamVR$)", re.I)


def _pairs(path: str) -> list:
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return [(k.lower(), re.sub(r"\\(.)", r"\1", v)) for k, v in _PAIR.findall(f.read())]
    except OSError:
        return []


def libraries(roots=ROOTS) -> list:
    out = []
    for root in roots:
        root = os.path.realpath(os.path.expanduser(root))
        for p in [root] + [v for k, v in _pairs(os.path.join(root, "steamapps", "libraryfolders.vdf")) if k == "path"]:
            p = os.path.realpath(p)
            if p not in out and os.path.isdir(os.path.join(p, "steamapps")):
                out.append(p)
    return out


def installed_games(roots=ROOTS) -> list:
    """[{"appid": "1962700", "name": "Subnautica 2"}], by name; Proton and Steam's own runtimes left out."""
    found = {}
    for lib in libraries(roots):
        for acf in glob.glob(os.path.join(glob.escape(lib), "steamapps", "appmanifest_*.acf")):
            d = {}
            for k, v in _pairs(acf):
                d.setdefault(k, v)
            if d.get("appid", "").isdigit() and d.get("name") and not _NOT_A_GAME.match(d["name"]):
                found[d["appid"]] = d["name"]
    return [{"appid": a, "name": n} for a, n in sorted(found.items(), key=lambda t: t[1].lower())]


def launch_option(environ=os.environ) -> tuple:
    """(text for Steam's launch options, problem or ""). Steam runs it through a shell, so the program must be found there."""
    own = environ.get("MEAT3_FG_LAUNCH_OPTION")
    if own:
        prog = own.split(" ")[0]
        return own, "" if os.access(prog, os.X_OK) else f"{prog} is missing"
    return "meat3-fg %command%", "" if shutil.which("meat3-fg") else "meat3-fg is not installed here, so Steam cannot start it"


PROTON_EXPERIMENTAL = "1493710"


def open_link(what: str, appid: str) -> str:
    """what: "gameproperties", "rungameid" or "install". Returns a problem or ""."""
    if what not in ("gameproperties", "rungameid", "install") or not str(appid).isdigit():
        return "not a Steam game"
    steam = shutil.which("steam")
    if not steam:
        return "Steam was not found"
    try:
        subprocess.Popen([steam, f"steam://{what}/{appid}"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    except OSError as e:
        return f"could not call Steam: {e.strerror or e}"
    return ""
