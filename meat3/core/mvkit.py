"""Motion data from a game that has DLSS or XeSS, without touching the game's folder. Qt-free, stdlib only.

The kit is a folder with the d4r files (OptiScaler as dxgi.dll, the d3d12 shim, d4r/). bubblewrap lays it over the one folder the game's
exe is in, for this game's processes only and until they end. What the game itself writes into that folder meanwhile is kept under
meat3's own data folder; its saves and settings live in the Proton prefix and are not affected."""
from __future__ import annotations

import os
import shutil

from meat3.core import steamcmd

KIT = os.environ.get("MEAT3_FG_KIT") or "/usr/local/lib/meat3-fg/kit"
KIT_FILES = ("dxgi.dll", "d3d12.dll", "d3d12core.dll", "OptiScaler.ini", "d4r/nvngx.dll", "d4r/nvngx_dlss.dll")
_UPSCALERS = ("libxess.dll", "nvngx_dlss.dll", "sl.interposer.dll")

# Games this was really run with, and what has to be chosen in their own video settings. The Witcher 3: with DLSS the 3D world stays
# black (the game leaves out slSetConstants), with FSR or XeSS every frame comes with its motion data, unless the
# game's own frame generation is on (then one in five comes without) (2026-12-19).
TESTED = {"292030": {"name": "The Witcher 3", "choose": "FSR or XeSS, the game's own frame generation off"}}


def exe_dir(game: str) -> str:
    """The folder below the game's own that holds both an exe and an upscaler, or an Unreal game's Win64 folder. "" when unclear."""
    top = steamcmd.game_dir(game)
    direct, unreal, upscaler = [], [], False
    for root, dirs, files in os.walk(top):
        if root[len(top):].count(os.sep) >= steamcmd.SCAN_DEPTH + 2:
            dirs[:] = []
        low = [f.lower() for f in files]
        has = any(u in low for u in _UPSCALERS)
        upscaler = upscaler or has
        if any(f.endswith("-win64-shipping.exe") for f in low):
            unreal.append(root)
        elif has and any(f.endswith(".exe") for f in low):
            direct.append(root)
    found = unreal if upscaler and unreal else direct
    return found[0] if len(found) == 1 else ""


def problem(app_id: str, game: str) -> str:
    """Why this game cannot give us its motion data, or ""."""
    if app_id not in TESTED and os.environ.get("MEAT3_FG_UNTESTED") != "1":
        return "meat3 cannot get this game's motion data yet"
    if not shutil.which("bwrap"):
        return "bubblewrap (bwrap) is not installed"
    missing = [f for f in KIT_FILES if not os.path.isfile(os.path.join(KIT, f))]
    if missing:
        return f"the motion data files are missing ({missing[0]})"
    if not exe_dir(game):
        return "meat3 did not find where this game keeps DLSS or XeSS"
    return ""


def wrap(app_id: str, game: str, data_dir: str, cwd: str) -> list:
    """What goes in front of the Proton command."""
    target = exe_dir(game)
    base = os.path.join(data_dir, "fg-games", app_id or "unknown")
    upper, work = os.path.join(base, "upper"), os.path.join(base, "work")
    os.makedirs(upper, exist_ok=True)
    os.makedirs(work, exist_ok=True)
    return ["bwrap", "--dev-bind", "/", "/", "--overlay-src", target, "--overlay-src", KIT, "--overlay", upper, work, target,
            "--chdir", cwd, "--"]
