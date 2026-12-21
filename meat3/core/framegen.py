"""Frame generation settings and the builders for its launch wrapper. No Qt, no subprocess work at import time."""
from __future__ import annotations

import copy
import json
import glob
import os
import re
import shutil
import tempfile
from typing import Optional

ROOTS = ("/usr/local/lib/meat3-fg", "/usr/lib/meat3/wdb")      # packaging/framegen.sh; the Arch package


def place(env: str, name: str, roots=ROOTS) -> str:
    """Where a part of the frame generation set is: the environment variable (for testing an uninstalled build), else the first
    place that has it, else where the installer would put it."""
    own = os.environ.get(env)
    if own:
        return own
    found = [p for p in (os.path.join(r, name) for r in roots) if os.path.exists(p)]
    return found[0] if found else os.path.join(roots[0], name)


VIEWER = place("MEAT3_FG_VIEWER", "twviewer")
LAYER_DIR = place("MEAT3_FG_LAYER_DIR", "layers")
BRIDGE = place("MEAT3_FG_BRIDGE", "fgbridge")          # AMD generator: the frame bridge
HELPER_DIR = place("MEAT3_FG_HELPER_DIR", "fghelper")  # AMD generator: fghelper.exe and its DLLs
XPASS = place("MEAT3_FG_XPASS", "xpass")
KWIN_SCRIPT = place("MEAT3_FG_KWIN_SCRIPT", "fgh-above.js")

GENERATORS = ("builtin", "amd")

_BOOLS = ("enabled", "use_mv", "warp", "reflex", "vrr_off", "osd_generated", "cap_to_refresh")
_STRS = ("fg_pci", "game_pci", "output")
_INTS = {"mult": (2, 25), "quality": (0, 3)}
_TOP = ("enabled", "fg_pci", "game_pci", "output", "mult", "quality", "use_mv", "warp", "reflex", "vrr_off", "osd_generated", "cap_to_refresh", "generator", "dlss", "games")
_GAME_KEYS = tuple(k for k in _TOP if k not in ("games", "osd_generated")) + ("title",)

FG_OSD_ROWS = (("Generated fps", 1), ("Shown fps", 2))   # label, line of the OSD text file

VIEWER_ENV_DROP = ("VK_LAYER_PATH", "VK_INSTANCE_LAYERS", "WDB_TW_LAYER", "WDB_TW_EXPORT", "WDB_TW_MV", "DRI_PRIME",
                   "MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE", "VKD3D_FILTER_DEVICE_NAME", "DXVK_FILTER_DEVICE_NAME",
                   "DXVK_FILTER_DEVICE_UUID",
                   "VK_IMPLICIT_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH", "LOW_LATENCY_LAYER",
                   "LOW_LATENCY_LAYER_REFLEX")


def _xdg(var: str, fallback: str) -> str:
    v = os.environ.get(var, "")
    return v if v and os.path.isabs(v) else os.path.expanduser(fallback)


def config_path() -> str:
    return os.path.join(_xdg("XDG_CONFIG_HOME", "~/.config"), "meat3", "framegen.json")


def data_dir() -> str:
    return os.path.join(_xdg("XDG_DATA_HOME", "~/.local/share"), "meat3")


def state_dir() -> str:
    return os.path.join(_xdg("XDG_STATE_HOME", "~/.local/state"), "meat3")


def defaults() -> dict:
    return {"enabled": False, "fg_pci": "", "game_pci": "", "output": "", "mult": 2, "quality": 2,
            "use_mv": False, "warp": False, "reflex": False, "vrr_off": True, "osd_generated": False, "cap_to_refresh": True, "generator": "builtin",
            "dlss": {"enabled": False}, "games": {}}


def fg_osd_file() -> str:
    """The text file the frame generator writes its fps into (/tmp: /run is not visible inside Steam's container)."""
    return "/tmp/meat3-fg-%d/osd.txt" % os.getuid()


def fps_cap(s: dict, refresh_hz: float) -> int:
    """The game's frame rate cap so real + generated frames stay within the refresh rate; 0 = no cap."""
    if not s.get("cap_to_refresh"):
        return 0
    if isinstance(refresh_hz, bool) or not isinstance(refresh_hz, (int, float)) or not refresh_hz > 0:
        return 0
    mult = 2 if s.get("generator") == "amd" else int(s.get("mult", 2))
    return max(1, int(refresh_hz / mult + 1e-6))


def _isint(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def _check_keys(raw: dict, allowed: tuple, where: str, out: dict, warns: list, dflt: Optional[dict]) -> None:
    for k, v in raw.items():
        if k not in allowed:
            warns.append(f"{where}unknown key '{k}' dropped")
        elif k in ("games", "dlss", "title"):
            continue
        elif k in _BOOLS:
            if isinstance(v, bool):
                out[k] = v
            else:
                warns.append(f"{where}'{k}' must be true or false; using default")
        elif k == "generator":
            if v in GENERATORS:
                out[k] = v
            else:
                warns.append(f"{where}'generator' must be one of {', '.join(GENERATORS)}; using default")
        elif k in _STRS:
            if isinstance(v, str):
                out[k] = v.strip()
            else:
                warns.append(f"{where}'{k}' must be text; using default")
        elif k in _INTS:
            if _isint(v):
                lo, hi = _INTS[k]
                if not lo <= v <= hi:
                    warns.append(f"{where}'{k}' clamped to {lo}..{hi}")
                out[k] = max(lo, min(hi, v))
            else:
                warns.append(f"{where}'{k}' must be a whole number; using default")


def _dlss(v, where: str, warns: list) -> dict:
    if not isinstance(v, dict):
        warns.append(f"{where}'dlss' must be an object; using default")
        return {"enabled": False}
    for k in v:
        if k != "enabled":
            warns.append(f"{where}unknown key 'dlss.{k}' dropped")
    en = v.get("enabled", False)
    if not isinstance(en, bool):
        warns.append(f"{where}'dlss.enabled' must be true or false; using default")
        en = False
    return {"enabled": en}


def _dlss_rule(s: dict, where: str, warns: list) -> None:
    if not s["dlss"]["enabled"]:
        for k in ("use_mv", "reflex"):
            if s[k]:
                s[k] = False
                warns.append(f"{where}'{k}' needs DLSS; turned off")


_AMD_NEEDS_MV = "AMD's generator needs the game's motion vectors, which need DLSS; using the built-in generator"


def normalise(raw) -> tuple:
    s, warns = defaults(), []
    if not isinstance(raw, dict):
        if raw is not None:
            warns.append("settings must be a JSON object; using defaults")
        return s, warns
    _check_keys(raw, _TOP, "", s, warns, None)
    if "dlss" in raw:
        s["dlss"] = _dlss(raw["dlss"], "", warns)
    _dlss_rule(s, "", warns)
    if s["generator"] == "amd" and not s["use_mv"]:
        s["generator"] = "builtin"
        warns.append(_AMD_NEEDS_MV)
    games = raw.get("games", {})
    if not isinstance(games, dict):
        warns.append("'games' must be an object; using default")
        games = {}
    for appid, g in games.items():
        where = f"game {appid}: "
        if not isinstance(g, dict):
            warns.append(where + "must be an object; dropped")
            continue
        o = {}
        _check_keys(g, _GAME_KEYS, where, o, warns, None)
        if "games" in g:
            pass  # reported as unknown by _check_keys
        if "dlss" in g:
            o["dlss"] = _dlss(g["dlss"], where, warns)
        if "title" in g:
            if isinstance(g["title"], str):
                o["title"] = g["title"]
            else:
                warns.append(where + "'title' must be text; dropped")
        # the DLSS rule against the effective DLSS state of this game
        eff = o.get("dlss", s["dlss"])["enabled"]
        if not eff:
            for k in ("use_mv", "reflex"):
                if o.get(k):
                    o[k] = False
                    warns.append(f"{where}'{k}' needs DLSS; turned off")
        if o.get("generator", s["generator"]) == "amd" and not (eff and o.get("use_mv", s["use_mv"])):
            o["generator"] = "builtin"
            warns.append(where + _AMD_NEEDS_MV)
        s["games"][str(appid)] = o
    return s, warns


def load(path: Optional[str] = None) -> tuple:
    """(settings, warnings). A missing file gives the defaults without a warning."""
    p = path or config_path()
    try:
        with open(p, "r", encoding="utf-8") as f:
            raw = json.load(f)
    except FileNotFoundError:
        return defaults(), []
    except (OSError, ValueError) as e:
        s = defaults()
        return s, [f"cannot read {p}: {e}"]
    return normalise(raw)


def save(settings: dict, path: Optional[str] = None) -> str:
    s, _ = normalise(settings)
    p = path or config_path()
    d = os.path.dirname(p) or "."
    os.makedirs(d, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".framegen-", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(s, f, indent=2, sort_keys=True)
            f.write("\n")
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    return p


def for_game(settings: dict, appid) -> dict:
    out = copy.deepcopy({k: v for k, v in settings.items() if k != "games"})
    over = (settings.get("games") or {}).get(str(appid))
    if isinstance(over, dict):
        for k, v in over.items():
            if k not in ("games", "title"):
                out[k] = copy.deepcopy(v)
    if not out.get("dlss", {}).get("enabled"):
        out["use_mv"] = out["reflex"] = False
    if out.get("generator") == "amd" and not out.get("use_mv"):
        out["generator"] = "builtin"
    return out


def choose_cards(settings: dict, gpus: list) -> tuple:
    """(fg_pci, game_pci, problems). gpus as meat3.core.baconator.sysfs_gpus() returns them
    (`pci`, `integrated`, `connectors`: the count of connected display connectors)."""
    problems = []
    cards = {g["pci"]: g for g in gpus if isinstance(g, dict) and g.get("pci")}
    disc = sorted(p for p, g in cards.items() if not g.get("integrated"))

    def conn(p):
        n = cards[p].get("connectors")
        return n if _isint(n) and n > 0 else 0

    fg_want, game_want = settings.get("fg_pci", ""), settings.get("game_pci", "")
    fg = game = ""
    if fg_want:
        if fg_want in cards:
            fg = fg_want
        else:
            problems.append(f"frame generation card {fg_want} does not exist")
    if game_want:
        if game_want in cards:
            game = game_want
        else:
            problems.append(f"game card {game_want} does not exist")
    if len(disc) < 2:
        problems.append("frame generation needs two discrete GPUs; found %d" % len(disc))
    if not fg and not fg_want:
        pool = [p for p in disc if p != game] or disc
        if pool:
            fg = sorted(pool, key=lambda p: (-conn(p), p))[0]
    if not game and not game_want:
        others = [p for p in disc if p != fg]
        if others:
            game = others[0]
    if fg and game and fg == game:
        problems.append(f"the frame generation card and the game card are the same ({fg})")
    return fg, game, problems


def game_env(s: dict, fg_pci: str, game_pci: str, *, layer_dir: str, gpu_name_filter: str = "",
             rocr_index=None, lll_dir: Optional[str] = None, fps_cap: int = 0,
             gpu_uuid: str = "", dxvk_config: str = "", pin: bool = False) -> dict:
    dlss = s.get("dlss", {}).get("enabled", False)
    env = {"DRI_PRIME": "pci-" + game_pci.replace(":", "_").replace(".", "_"),
           "MESA_VK_WSI_PRESENT_MODE": "mailbox",
           "VK_LAYER_PATH": layer_dir,
           "VK_INSTANCE_LAYERS": "VK_LAYER_WDB_afr_tw",
           "WDB_TW_LAYER": "1",
           "WDB_TW_EXPORT": "1"}
    if gpu_name_filter:
        env["VKD3D_FILTER_DEVICE_NAME"] = gpu_name_filter
        env["DXVK_FILTER_DEVICE_NAME"] = gpu_name_filter
    if gpu_uuid and (pin or not dlss):       # DRI_PRIME only sorts the cards: The Witcher 3 took the other one of two identical cards
        env["DXVK_FILTER_DEVICE_UUID"] = gpu_uuid       # (Subnautica 2 is proven without this and stays so;
        # with the cards unfiltered The Witcher 3 saw no monitor on its card and fell back to 1080p: pin)
    if dlss:
        env["PROTON_FORCE_NVAPI"] = "1"
        env["DXVK_NVAPI_GPU_ARCH"] = "AD100"
        env["SHOW_ALL_GPUS"] = "1"
        if rocr_index is not None:
            env["ROCR_VISIBLE_DEVICES"] = str(rocr_index)
    if s.get("use_mv"):
        env["WDB_TW_MV"] = "1"
        env["D4R_WDB_TAP"] = "1"
    if s.get("reflex"):
        env["LOW_LATENCY_LAYER"] = "1"
        env["LOW_LATENCY_LAYER_REFLEX"] = "1"
    if s.get("reflex") and lll_dir:
        env["VK_ADD_IMPLICIT_LAYER_PATH"] = os.path.join(lll_dir, "share", "vulkan", "implicit_layer.d")
    if fps_cap > 0:
        env["DXVK_FRAME_RATE"] = env["VKD3D_FRAME_RATE"] = str(int(fps_cap))
        # The DXVK of Proton 11 no longer reads DXVK_FRAME_RATE. What the user set comes last, so that it wins.
        ours = f"dxgi.maxFrameRate={int(fps_cap)};d3d9.maxFrameRate={int(fps_cap)}"
        env["DXVK_CONFIG"] = f"{ours};{dxvk_config}" if dxvk_config else ours
    return env


def game_args(s: dict) -> list:
    return ["-graphicsadapter=0"] if s.get("dlss", {}).get("enabled") and os.environ.get("MEAT3_FG_LAYERED") != "1" else []


def without_motion(s: dict) -> dict:
    """The settings for a game that has no motion vectors for us: the built-in generator, and nothing that hangs on DLSS. A multiplier
    chosen while AMD's generator was on was never in use (that one is always 2x), so it is 2 then."""
    return dict(s, generator="builtin", use_mv=False, reflex=False, warp=False, dlss=dict(s.get("dlss") or {}, enabled=False),
                mult=2 if s.get("generator") == "amd" else s.get("mult", 2))


def viewer_argv(s: dict, fg_pci: str, *, viewer: str, display: int = 0, follow_title: str = "", osd_file: str = "") -> list:
    argv = [viewer, "--pci", fg_pci, "--display", str(display), "--fg", "me", "--fg-mult", str(s["mult"]),
            "--fg-quality", str(s["quality"]), "--mv", "on" if s.get("use_mv") else "off"]
    if follow_title:
        argv += ["--follow-title", follow_title]
    if s.get("warp"):
        argv.append("--fg-warp")
    if not s.get("cap_to_refresh", True):
        argv.append("--unlocked")
    if osd_file:
        argv += ["--osd-file", osd_file]
    return argv


def amd_files(helper_dir: str, prefix_dir: str, model: str = "") -> list:
    """The files AMD's generator needs and whether each is present. model: what find_model() gave."""
    def has(*paths):
        return any(os.path.isfile(p) for p in paths)
    h = lambda n: os.path.join(helper_dir, n)
    return [
        {"name": "fghelper.exe", "present": has(h("fghelper.exe")),
         "purpose": "meat3's helper program"},
        {"name": "amd_fidelityfx_loader_dx12.dll", "present": has(h("amd_fidelityfx_loader_dx12.dll")),
         "purpose": "AMD FidelityFX loader"},
        {"name": "amd_fidelityfx_framegeneration_dx12.dll", "present": has(h("amd_fidelityfx_framegeneration_dx12.dll")),
         "purpose": "AMD frame generation library"},
        {"name": "amdxcffx64.dll",
         "present": bool(model) or has(_prefix_model(prefix_dir), h(MODEL)),
         "purpose": "AMD's trained FSR 4 model"},
    ]


MODEL = "amdxcffx64.dll"        # AMD's trained FSR 4 model


def _prefix_model(prefix_dir: str) -> str:
    return os.path.join(prefix_dir or "", "pfx", "drive_c", "windows", "system32", MODEL)


def _steam_root(env) -> str:
    return env.get("STEAM_COMPAT_CLIENT_INSTALL_PATH") or os.path.expanduser("~/.local/share/Steam")


def _steam_protons(env) -> list:
    """Valve's own Protons that bring the model (Proton Experimental), in every Steam library."""
    from meat3.core import steam
    roots = (_steam_root(env),) + (() if env.get("STEAM_COMPAT_CLIENT_INSTALL_PATH") else steam.ROOTS)
    return [d for lib in steam.libraries(roots) for d in sorted(glob.glob(os.path.join(glob.escape(lib), "steamapps", "common", "Proton*")))
            if os.path.isfile(os.path.join(d, "contrib", MODEL))]


def find_model(env, proton_dir: str, helper_dir: str, prefix_dir: str) -> str:
    """Path of amdxcffx64.dll, or "". GE-Proton does not fetch it for the helper (its fixes do not run there: "Skipping upscaler setup"
    in fg-helper.log, 2026-12-20), so a Proton Experimental anywhere in Steam serves every Proton."""
    for p in [os.path.join(helper_dir, MODEL), _prefix_model(prefix_dir), os.path.join(proton_dir or "/nonexistent", "contrib", MODEL)] \
            + [os.path.join(d, "contrib", MODEL) for d in _steam_protons(env)]:
        if os.path.isfile(p):
            return p
    return ""


def helper_run_dir(helper_dir: str, model: str) -> str:
    """The folder the helper runs in. It writes its log and shader cache there and looks for the model next to itself, so an
    installed (read-only) set is run from a folder of the user's; link_helper() fills that."""
    if not model or (os.path.dirname(model) == helper_dir and os.access(helper_dir, os.W_OK)):
        return helper_dir
    return os.path.join(state_dir(), "fghelper")


def link_helper(helper_dir: str, model: str, run_dir: str) -> None:
    if run_dir == helper_dir:
        return
    os.makedirs(run_dir, exist_ok=True)
    want = {n: os.path.join(helper_dir, n) for n in os.listdir(helper_dir) if n.lower().endswith((".exe", ".dll"))}
    want[MODEL] = model
    for n, src in want.items():
        dst = os.path.join(run_dir, n)
        if os.path.islink(dst) and os.readlink(dst) == src:
            continue
        tmp = dst + ".new"
        if os.path.lexists(tmp):
            os.unlink(tmp)
        os.symlink(src, tmp)
        os.replace(tmp, dst)


def has_fsr4(proton_dir: str) -> bool:
    """Can AMD's trained model run in this Proton? Proton Experimental ships it, GE-Proton knows it (find_model() gives it the file);
    in plain Proton 11 the helper refuses to run."""
    if os.path.isfile(os.path.join(proton_dir, "contrib", "amdxcffx64.dll")):
        return True
    try:
        with open(os.path.join(proton_dir, "proton"), errors="replace") as f:
            return "PROTON_FSR4_UPGRADE" in f.read()
    except OSError:
        return False


def find_proton(env) -> str:
    """The Proton directory to run the helper with, or ''. Not simply the game's: that one need not have AMD's model."""
    tools = [d for d in (env.get("STEAM_COMPAT_TOOL_PATHS") or "").split(":") if d]
    newest = lambda p: [int(n) for n in re.findall(r"\d+", os.path.basename(p))]      # noqa: E731
    ge = sorted(glob.glob(os.path.join(glob.escape(_steam_root(env)), "compatibilitytools.d", "GE-Proton*")), key=newest, reverse=True)
    new_ge = [d for d in ge if newest(d)[:1] >= [11]]       # 11 is what the helper was tested with
    for d in [env.get("MEAT3_FG_PROTON") or ""] + tools + new_ge + _steam_protons(env) + ge:
        if d and os.path.isfile(os.path.join(d, "proton")) and has_fsr4(d):
            return d
    return ""


def bridge_argv(fg_pci: str, *, bridge: str = BRIDGE) -> list:
    return [bridge, "--pci", fg_pci]


def helper_argv(proton_dir: str, *, helper_dir: str = HELPER_DIR, osd_file: str = "") -> list:
    argv = ["python3", os.path.join(proton_dir, "proton"), "run", os.path.join(helper_dir, "fghelper.exe"),
            "--live", "--window", "0,0"]
    if osd_file:
        argv += ["--osd-file", "Z:" + osd_file.replace("/", "\\")]
    if os.environ.get("MEAT3_FG_HUDMASK") != "0":    # keep a fixed crosshair out of the generated motion; "0" turns it off
        argv.append("--hud-mask")
    if os.environ.get("MEAT3_FG_HUDDUMP") == "1":    # trial switch: record the middle of the screen next to the helper
        argv += ["--hud-dump", "Z:" + os.path.join(helper_dir, "huddump.raw").replace("/", "\\")]
    return argv


# The helper is a second Proton program started from inside the game's launch environment. What Steam, the user's launch
# options and meat3 itself set for the GAME must not reach it: with PROTON_FORCE_NVAPI and the rest inherited, AMD's loader
# gave the analytic 3.1.6 generator instead of the trained one (rig, 2026-12-14).
HELPER_ENV_DROP_PREFIXES = ("PROTON_", "DXVK_", "VKD3D_", "D4R_", "WDB_", "WINE", "STEAM_COMPAT_", "ROCR_", "MANGOHUD",
                            "MESA_VK_", "LOW_LATENCY_", "SteamApp", "SteamGame", "SteamOverlay", "ENABLE_VK", "LD_PRELOAD")
HELPER_ENV_KEEP = ("STEAM_COMPAT_CLIENT_INSTALL_PATH",)


def helper_base_env(base_env) -> dict:
    """base_env without the game's graphics and Proton settings; helper_env() is laid over the result."""
    return {k: v for k, v in base_env.items()
            if k in HELPER_ENV_KEEP or not (k in VIEWER_ENV_DROP or k == "SHOW_ALL_GPUS"
                                            or k.startswith(HELPER_ENV_DROP_PREFIXES))}


def helper_env(fg_pci: str, *, prefix_dir: str, base_env) -> dict:
    return {"STEAM_COMPAT_DATA_PATH": prefix_dir,
            "STEAM_COMPAT_CLIENT_INSTALL_PATH": base_env.get("STEAM_COMPAT_CLIENT_INSTALL_PATH")
            or os.path.expanduser("~/.local/share/Steam"),
            "SteamAppId": "0", "SteamGameId": "0", "PROTONFIXES_DISABLE": "1",
            "DRI_PRIME": "pci-" + fg_pci.replace(":", "_").replace(".", "_"),
            "FSR4_UPGRADE": "1", "MLFG_UPGRADE": "1", "DISABLE_MANGOHUD": "1"}


def osd_on_helper(base_env) -> tuple:
    """(variables for the helper, variables for the game) that move MangoHud from the game's picture to the helper's window.
    Drawn in the game it goes through the generator with the scene and smears; on the helper it is drawn after generation. Its fps
    then counts shown frames, generated ones included. ({}, {}) when the game would have no MangoHud."""
    if base_env.get("MANGOHUD") != "1" or base_env.get("DISABLE_MANGOHUD"):
        return {}, {}
    helper = {"MANGOHUD": "1"}
    if base_env.get("MANGOHUD_CONFIGFILE"):
        helper["MANGOHUD_CONFIGFILE"] = base_env["MANGOHUD_CONFIGFILE"]
    if base_env.get("MANGOHUD_CONFIG"):      # without the log file options: the log belongs to the game
        helper["MANGOHUD_CONFIG"] = ",".join(o for o in base_env["MANGOHUD_CONFIG"].split(",")
                                             if o.split("=")[0] not in ("output_folder", "autostart_log", "log_interval", "log_duration"))
    return helper, {"DISABLE_MANGOHUD": "1"}


def osd_on_viewer(base_env, osd_file: str) -> tuple:
    """As osd_on_helper, for the built-in viewer (with both MangoHuds on, their texts lie on top of each other), plus the "Generated fps"
    rows. A MANGOHUD_CONFIGFILE is left as it is: the OSD tab writes the rows into it."""
    viewer, game = osd_on_helper(base_env)
    if viewer and osd_file and not viewer.get("MANGOHUD_CONFIGFILE"):
        rows = [o for label, n in FG_OSD_ROWS for o in (f"custom_text={label}", f"exec=sed -n '{n}s/[^0-9]*//p' {osd_file}")]      # no ":" or ",": both end an option here
        viewer["MANGOHUD_CONFIG"] = ",".join(["legacy_layout=0", viewer.get("MANGOHUD_CONFIG") or "read_cfg"] + rows)
    return viewer, game


INSTALL = ("Some parts of frame generation are not installed on this PC yet. Press \"Install missing parts\" in the Framenator tab, "
           "or run: sudo /opt/meat3/update.sh")
GET_MODEL = ("AMD's FSR 4 model is missing. It comes with \"Proton Experimental\", which is free: press \"Get Proton Experimental\" in the "
             "Framenator tab, or install it in Steam (Library, Tools)")


def _program(path: str) -> bool:
    return os.path.isfile(path) and os.access(path, os.X_OK)


def missing_parts(amd: bool, *, viewer: str = VIEWER, layer_dir: str = LAYER_DIR, bridge: str = BRIDGE, helper_dir: str = HELPER_DIR) -> list:
    """Paths of meat3's own parts (and AMD's two DLLs, which the installer fetches) that are not there."""
    out = []
    if amd:
        out += [] if _program(bridge) else [bridge]
        out += [os.path.join(helper_dir, f["name"]) for f in amd_files(helper_dir, "") if not f["present"] and f["name"] != MODEL]
    elif not _program(viewer):
        out.append(viewer)
    try:
        has_manifest = any(n.endswith(".json") for n in os.listdir(layer_dir))
    except OSError:
        has_manifest = False
    return out if has_manifest else out + [os.path.join(layer_dir, "*.json")]


def preflight(s: dict, *, gpus: list, viewer: str, layer_dir: str, dlss_dir: str, which=shutil.which,
              bridge: str = BRIDGE, helper_dir: str = HELPER_DIR, prefix_dir: Optional[str] = None,
              proton_dir: str = "", model: str = "") -> list:
    """What keeps frame generation from starting, each as one thing the user can do. [] = ready."""
    from meat3.core import dlss
    out = []
    if not s.get("enabled"):
        out.append("Frame generation is turned off")
    out += choose_cards(s, gpus)[2]
    amd = s.get("generator") == "amd" and bool(s.get("use_mv"))
    if missing_parts(amd, viewer=viewer, layer_dir=layer_dir, bridge=bridge, helper_dir=helper_dir):
        out.append(INSTALL)
    if amd:
        has_model = amd_files(helper_dir, prefix_dir or os.path.join(state_dir(), "fghelper-prefix"), model)[-1]["present"]
        if not has_model or not proton_dir:
            out.append(GET_MODEL)
    if s.get("dlss", {}).get("enabled"):
        ok = any(r["ok"] for r in dlss.installed(dlss_dir) if r["name"] == "nvngx_dlss.dll")
        if not ok:
            out.append("NVIDIA's nvngx_dlss.dll is not added yet. Add your copy under \"DLSS\" in the Framenator tab")
    return out
