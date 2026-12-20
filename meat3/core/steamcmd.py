"""What meat3-fg needs to know about the command Steam gives it (`meat3-fg %command%`). Qt-free, stdlib only.

Steam's command is <its wrappers> -- .../_v2-entry-point --verb=... -- .../proton waitforexitandrun GAME.exe [options]."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
from typing import Optional

# Online games whose operators ban players for code that hooks into the game, by Steam app id. Needed besides the scan below: ARC Raiders
# has no tell-tale file name in its folder (checked 2026-12-19). Not complete, and cannot be: the page tells the user so.
ONLINE = {
    "1808500": "ARC Raiders", "1361210": "Warhammer 40,000: Darktide", "2694490": "Path of Exile 2", "238960": "Path of Exile",
    "730": "Counter-Strike 2", "570": "Dota 2", "440": "Team Fortress 2", "1172470": "Apex Legends", "252490": "Rust",
    "578080": "PUBG", "1085660": "Destiny 2", "271590": "Grand Theft Auto V", "3240220": "Grand Theft Auto V Enhanced",
    "1245620": "Elden Ring", "359550": "Rainbow Six Siege", "381210": "Dead by Daylight", "236390": "War Thunder",
    "230410": "Warframe", "976730": "Halo: The Master Chief Collection", "553850": "Helldivers 2", "2767030": "Marvel Rivals",
    "2073850": "The Finals", "594650": "Hunt: Showdown", "221100": "DayZ", "2357570": "Overwatch 2", "1938090": "Call of Duty",
    "1517290": "Battlefield 2042", "2807960": "Battlefield 6"}
_GUARD = re.compile(r"easyanticheat|start_protected_game|battleye|^beservice|^equ8|xigncode|gameguard|nprotect|punkbuster|^vg[ck]\.(exe|sys)$", re.I)
SCAN_DEPTH, SCAN_MAX = 6, 60000


def parse(cmd: list) -> Optional[dict]:
    """{"pre", "proton", "verb", "game", "rest"}, or None when the command does not start a Windows game through Proton."""
    for i, a in enumerate(cmd):
        if os.path.basename(a) == "proton" and i + 2 < len(cmd) and cmd[i + 2].lower().endswith(".exe"):
            cut = next((k for k, b in enumerate(cmd[:i]) if os.path.basename(b) == "_v2-entry-point"), None)
            return {"pre": list(cmd[:i if cut is None else cut]), "proton": a, "verb": cmd[i + 1], "game": cmd[i + 2], "rest": list(cmd[i + 3:])}
    return None


def without_container(p: dict) -> list:
    """The command without Steam's runtime container: the capture layer and the socket to the viewer are the host's."""
    return p["pre"] + [p["proton"], p["verb"], p["game"]] + p["rest"]


def game_dir(game: str) -> str:
    m = re.match(r"(.*/steamapps/common/[^/]+)/", game)
    return m.group(1) if m else os.path.dirname(os.path.abspath(game))


def cheat_protection(app_id: str, game: str) -> str:
    """Why this game must not be hooked into, or "". A folder too large to look through counts as unknown, and unknown as no."""
    if app_id in ONLINE:
        return f"{ONLINE[app_id]} is an online game: frame generation could get you banned"
    top = game_dir(game)
    seen = 0
    for root, dirs, files in os.walk(top):
        if root[len(top):].count(os.sep) >= SCAN_DEPTH:
            dirs[:] = []
        for n in dirs + files:
            if _GUARD.search(n):
                return f"{os.path.basename(top)} has cheat protection ({n}): frame generation could get you banned"
        seen += len(files)
        if seen > SCAN_MAX:
            return f"{os.path.basename(top)} is too large to check for cheat protection"
    return ""


def has_motion_vectors(game: str) -> bool:
    """The d4r files that hand out the motion vectors sit next to the exe. A path that does not exist here is not judged."""
    return not os.path.isfile(game) or os.path.isdir(os.path.join(os.path.dirname(os.path.abspath(game)), "d4r"))


def _vulkaninfo(args: list, run) -> list:
    """vulkaninfo's text, one piece per card. [] without the program."""
    if not shutil.which("vulkaninfo"):
        return []
    env = {k: v for k, v in os.environ.items() if not k.startswith(("VK_", "DRI_PRIME", "MESA_VK"))}
    env["DISABLE_MANGOHUD"] = "1"
    try:
        text = run(["vulkaninfo"] + args, capture_output=True, text=True, timeout=15, env=env).stdout or ""
    except Exception:
        return []
    return re.split(r"^GPU\d+:\s*$", text, flags=re.M)[1:]


def vulkan_names(run=subprocess.run) -> dict:
    """{(vendor, device): deviceName} as the drivers name the cards, e.g. ("0x1002", "0x7550")."""
    out = {}
    for block in _vulkaninfo(["--summary"], run):
        d = dict(re.findall(r"^\s*(vendorID|deviceID|deviceName)\s*=\s*(.+?)\s*$", block, re.M))
        if len(d) == 3:
            out[(d["vendorID"].lower(), d["deviceID"].lower())] = d["deviceName"]
    return out


def vulkan_uuids(run=subprocess.run) -> dict:
    """{PCI address: deviceUUID as 32 hex digits}, the only thing that tells two identical cards apart for DXVK."""
    out = {}
    for block in _vulkaninfo([], run):
        d = dict(re.findall(r"^\s*(pciDomain|pciBus|pciDevice|pciFunction|deviceUUID)\s*=\s*([0-9a-fA-F-]+)\s*$", block, re.M))
        if len(d) == 5:
            pci = "%04x:%02x:%02x.%x" % tuple(int(d[k]) for k in ("pciDomain", "pciBus", "pciDevice", "pciFunction"))
            out[pci] = d["deviceUUID"].replace("-", "").lower()
    return out


def name_filter(gpus: list, game_pci: str, names: dict) -> str:
    """The name DXVK and vkd3d should keep, so that a game cannot land on another kind of card (an integrated GPU). "" when every card
    is of the same kind, or the names are not known."""
    ident = lambda g: (str(g.get("vendor", "")).lower(), str(g.get("device", "")).lower())      # noqa: E731
    mine = next((ident(g) for g in gpus if g.get("pci") == game_pci), None)
    if mine is None or all(ident(g) == mine for g in gpus) or mine not in names:
        return ""
    return names[mine] if all(names[mine] not in n for k, n in names.items() if k != mine) else ""


def cards_with_same_id(prefix: str) -> bool:
    """Has Wine given two cards one LUID in this prefix (STEAM_COMPAT_DATA_PATH)? vkd3d-proton then takes the first of them, so a DX12
    game lands on the wrong card. It comes from a start in which one card was hidden (MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1)
    and stays in the prefix afterwards (seen 2026-12-19)."""
    ids, key = {}, ""
    try:
        with open(os.path.join(prefix, "pfx", "system.reg"), errors="replace") as f:
            for line in f:
                if line.startswith("["):
                    m = re.match(r"\[(.*Enum\\\\PCI\\\\VEN_[^\\]+\\\\\w+)\\\\Properties\\\\\{60B193CB-5276-4D0F-96FC-F173ABAD3EC6\}\\\\0002\]", line, re.I)
                    key = m.group(1) if m else ""
                elif key and line.startswith("@="):
                    ids[key] = line.strip()
    except OSError:
        return False
    per_set: dict = {}
    for k, v in ids.items():
        per_set.setdefault(k.split("\\\\Enum")[0], []).append(v)
    return any(len(set(v)) < len(v) for v in per_set.values())


def game_environment(environ: dict) -> dict:
    """The environment for a game started without the container, from the one Steam gave."""
    env = dict(environ)
    host = env.get("SYSTEM_LD_LIBRARY_PATH")        # Steam's own library path is for its runtime and breaks the desktop's tools
    if host:
        env["LD_LIBRARY_PATH"] = host
    else:
        env.pop("LD_LIBRARY_PATH", None)
    if env.get("WAYLAND_DISPLAY"):
        env.setdefault("PROTON_ENABLE_WAYLAND", "1")
    for line in env.get("MEAT3_FG_EXTRA_ENV", "").splitlines():     # only when frame generation really starts; what is set already wins
        k, eq, v = line.partition("=")
        if eq and k.strip():
            env.setdefault(k.strip(), v)
    return env
