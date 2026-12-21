"""Motion data from a game that has DLSS or XeSS, without touching the game's folder. Qt-free, stdlib only.

The kit is d4r's release (OptiScaler as dxgi.dll, the d3d12 shim, d4r/; meat3/core/mvfetch.py gets it). On top of it come meat3's
patched d4r/nvngx.dll and the user's own NVIDIA files. bubblewrap lays all of it over the one folder the game's exe is in, for this game's processes only and until they end. What the game itself writes into that folder meanwhile is kept under
meat3's own data folder; its saves and settings live in the Proton prefix and are not affected."""
from __future__ import annotations

import os
import shutil

import subprocess

from meat3.core import dlss, framegen, steamcmd

KIT = os.environ.get("MEAT3_FG_KIT") or ""      # a complete folder for testing; nothing of the installed set is added to it
MOTION = framegen.place("MEAT3_FG_MOTION", "motion")    # d4r/nvngx.dll with our patch, from meat3's own kit
KIT_FILES = ("dxgi.dll", "d3d12.dll", "d3d12core.dll", "OptiScaler.ini", "d4r/nvcuda.dll", "d4r/nvngx.dll", "d4r/nvngx_dlss.dll", "d4r/ngx/_nvngx.dll")
USER_FILES = {"nvngx_dlss.dll": "d4r/nvngx_dlss.dll", "_nvngx.dll": "d4r/ngx/_nvngx.dll", "nvngx_dlssd.dll": "d4r/nvngx_dlssd.dll"}
DOWNLOAD = "the motion data files are not downloaded yet: press \"Download motion data\" in meat3's Framenator tab"
_UPSCALERS = ("libxess.dll", "nvngx_dlss.dll", "sl.interposer.dll")

# Games this was really run with, and what has to be chosen in their own video settings. The Witcher 3: with DLSS the 3D world stays
# black (the game leaves out slSetConstants), with FSR or XeSS every frame comes with its motion data, unless the
# game's own frame generation is on (then one in five comes without) (2026-12-19).
TESTED = {"292030": {"name": "The Witcher 3", "choose": "FSR or XeSS, the game's own frame generation off"}}


# How a game has to be started when it is not simply Steam's command with the kit laid over. Subnautica 2 was only ever run like this: its
# real exe instead of the starter, these arguments (without them the two reserved-resources paths break the picture on the pair),
# every file of the d4r release, and not pinned to a card by UUID. Through this route it has not been run yet, so it is not in TESTED.
RECIPES = {"1962700": {
    "name": "Subnautica 2", "exe": "Subnautica2/Binaries/Win64/Subnautica2-Win64-Shipping.exe", "fsr": True, "pin": False,
    "args": ["-nosplash", "-ini:Engine:" + ",".join("[SystemSettings]:r." + v + "=0" for v in (
        "Nanite.Streaming.ReservedResources", "GPUScene.UseReservedResources", "Shadow.Virtual.AllocatePagePoolAsReservedResource",
        "SparseVolumeTexture.Streaming.UseReservedResources"))],
    "env": {"PROTONFIXES_DISABLE": "1"}}}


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


def user_kit() -> str:
    """Where the tab's button puts the kit (no root needed)."""
    return os.path.join(framegen.data_dir(), "fg-kit")


def kit_dir() -> str:
    """The d4r release in use, or ""."""
    if KIT:
        return KIT
    return next((d for d in (framegen.place("", "kit"), user_kit()) if os.path.isfile(os.path.join(d, "dxgi.dll"))), "")


def layers(app_id: str, user: str = "") -> list:
    """The folders laid over the game's, lowest first."""
    kit = kit_dir()
    out = [kit] if kit else []
    if kit and not KIT:
        if RECIPES.get(app_id, {}).get("fsr") and os.path.isdir(kit + "-fsr"):
            out.append(kit + "-fsr")
        if os.path.isfile(os.path.join(MOTION, "d4r/nvngx.dll")):
            out.append(MOTION)
    return out + ([user] if user else [])


def user_layer(dlss_dir: str, to: str) -> str:
    """The user's NVIDIA files in the places d4r looks for them, as a folder of links (or copies); "" when there are none."""
    have = {r["name"] for r in dlss.installed(dlss_dir) if r["ok"]} & set(USER_FILES)
    for name, rel in USER_FILES.items():
        src, dst = os.path.join(dlss_dir, name), os.path.join(to, rel)
        if name in have and os.path.exists(dst) and (os.path.samefile(src, dst) or (os.path.getsize(src), int(os.path.getmtime(src)))
                                                     == (os.path.getsize(dst), int(os.path.getmtime(dst)))):
            continue
        if os.path.lexists(dst):
            os.unlink(dst)
        if name in have:
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            try:
                os.link(src, dst)
            except OSError:
                shutil.copy2(src, dst)
    return to if have else ""


def missing(dlss_dir: str = "") -> list:
    """What the user still has to do before any game can give its motion data, in plain words."""
    out = []
    kit, dlls = kit_dir(), dlss.installed(dlss_dir or dlss.dlss_dir())
    if not kit:
        out.append(DOWNLOAD)
    elif not KIT and not os.path.isfile(os.path.join(MOTION, "d4r/nvngx.dll")):
        out.append("a part of meat3's frame generation is missing: press \"Install missing parts\" in meat3's Framenator tab")
    for name in ("nvngx_dlss.dll", "_nvngx.dll"):
        if not (any(r["ok"] and r["name"] == name for r in dlls) or (KIT and os.path.isfile(os.path.join(KIT, USER_FILES[name])))):
            out.append(f"NVIDIA's {name} is not added yet: add your copy under \"DLSS\" in meat3's Framenator tab")
    if not shutil.which("bwrap"):
        out.append("the program bubblewrap is not installed: install the package \"bubblewrap\"")
    elif not _bwrap_overlay():
        out.append("the installed bubblewrap is too old: version 0.11 or newer is needed")
    return out


def _bwrap_overlay() -> bool:
    try:
        r = subprocess.run(["bwrap", "--help"], capture_output=True, text=True, timeout=5)
        return "--overlay-src" in r.stdout + r.stderr
    except Exception:
        return True         # cannot tell: the start itself will


def problem(app_id: str, game: str) -> str:
    """Why this game cannot give us its motion data, or ""."""
    if app_id not in TESTED and os.environ.get("MEAT3_FG_UNTESTED") != "1":
        return "meat3 cannot get this game's motion data yet"
    todo = missing()
    if todo:
        return todo[0]
    kits = layers(app_id)
    gone = [f for f in KIT_FILES if f not in USER_FILES.values() and not any(os.path.isfile(os.path.join(d, f)) for d in kits)]
    if gone:
        return f"the motion data files are incomplete ({gone[0]}): remove them and download them again in meat3's Framenator tab"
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
    out = ["bwrap", "--dev-bind", "/", "/", "--overlay-src", target]
    for d in layers(app_id, user_layer(dlss.dlss_dir(data_dir), os.path.join(data_dir, "fg-nvidia"))):
        out += ["--overlay-src", d]
    return out + ["--overlay", upper, work, target, "--chdir", cwd, "--"]


def recipe(app_id: str, game: str) -> dict:
    """{"game", "cwd", "args", "env", "pin"} for a game of RECIPES whose exe is where it is expected, else {}."""
    r = RECIPES.get(app_id)
    exe = os.path.join(steamcmd.game_dir(game), r["exe"]) if r else ""
    if not exe or not os.path.isfile(exe):
        return {}
    return {"game": "./" + os.path.basename(exe), "cwd": os.path.dirname(exe), "args": list(r["args"]), "env": dict(r["env"]), "pin": r["pin"]}
