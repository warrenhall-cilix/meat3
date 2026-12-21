"""Starts curfix.exe (wdb/tools/curfix) inside the running game's own Wine session, so the game gets its own cursor on Wine's
Wayland driver. Qt-free, stdlib only. Never fatal: without it the desktop's arrow stays until the pointer has left the game once."""
from __future__ import annotations

import os
import re
import subprocess

from meat3.core.framegen import place

CURFIX = place("MEAT3_FG_CURFIX", "curfix.exe")
_NTDLL = re.compile(rb"(/\S.*)/lib(?:64)?/wine/x86_64-unix/ntdll\.so")
_DROP = ("LD_PRELOAD", "VK_", "ENABLE_", "WDB_", "MANGOHUD", "WINESERVERSOCKET", "WINEDLLOVERRIDES")


def _read(path: str) -> bytes:
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return b""


def find_session(app_id: str, proc: str = "/proc"):
    """(wine program, environment) of a Wine process of that Steam game which uses the Wayland driver, or None."""
    for pid in sorted((p for p in os.listdir(proc) if p.isdigit()), key=int, reverse=True):
        env = dict(e.split("=", 1) for e in os.fsdecode(_read(f"{proc}/{pid}/environ")).split("\0") if "=" in e)
        if not app_id or env.get("SteamAppId") != app_id or not env.get("WINEPREFIX") or env.get("WINE_GRAPHICS_DRIVER") != "wayland":
            continue
        m = _NTDLL.search(_read(f"{proc}/{pid}/maps"))
        if not m:
            continue
        for name in ("wine64", "wine"):
            wine = os.path.join(os.fsdecode(m.group(1)), "bin", name)
            if os.access(wine, os.X_OK):        # not so for a game inside Steam's container: its paths are not ours
                env = {k: v for k, v in env.items() if not k.startswith(_DROP)}
                env["DISABLE_MANGOHUD"] = "1"
                return wine, env
    return None


def run(app_id: str, stop, log_path: str, exe: str = CURFIX, wait_s: float = 90, find=find_session) -> bool:
    """Wait for the game's Wine session, then run curfix.exe in it; `stop` (threading.Event) ends both. True when it was started."""
    if not os.path.isfile(exe):
        return False
    waited = 0.0
    while not stop.is_set() and waited < wait_s:
        found = find(app_id)
        if found:
            log = "Z:" + log_path.replace("/", "\\")
            p = subprocess.Popen([found[0], exe, log], env=found[1], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL)
            while p.poll() is None and not stop.wait(0.5):
                pass
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()
            return True
        stop.wait(1.0)
        waited += 1.0
    return False
