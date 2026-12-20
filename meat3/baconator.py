"""meat3-baconator: command line for Wendy's Double Baconator (the WDB Vulkan layer driving two GPUs).

    meat3-baconator on | off | toggle       # the master switch "Wendy's Double Baconator: On / Off"
    meat3-baconator hold-clocks on|off      # hold both cards at full clock while the switch is On (more heat, fan noise)
    meat3-baconator status [--json]         # the switch, layer, GPUs, pairing, settings, launch options, running games
    meat3-baconator launch                  # print the Steam launch options
    meat3-baconator set mode=afr pattern=abab games=Game.exe,Other.exe same_device=false
    meat3-baconator games [--json]          # installed Steam games and the program name guessed for each
    meat3-baconator add-game "Name" | APPID # add a Steam game's program to the games list
    meat3-baconator profile list            # per-game profiles (a game's own settings over the global ones)
    meat3-baconator profile set "Name" | APPID | Game.exe  mode=mirror pattern=aab processes=Game.exe enabled=yes
    meat3-baconator profile set 1361210 dep_profile=@rules.txt    # a dependency profile (docs/baconator.md); =none removes it
    meat3-baconator profile rm "Name" | APPID | Game.exe
    meat3-baconator session on|off          # WDB_ENABLE / WDB_CONFIG for every listed game, from your next login
    meat3-baconator doctor                  # check manifest, library, GPUs, pairing and wdb.conf; exit 1 on a problem
    options: --socket PATH (or MEAT3_SOCKET)

Settings live in meat3d (section "baconator" of its config); this tool only asks the daemon to change them, so
`set` needs write permission and the Experimental notice accepted. The layer reads its settings once, when a
game starts, so a change takes effect at the next game start.
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import re
import socket
import stat
import sys
from typing import Optional

from meat3.core import baconator as core
from meat3.core import clockhold
from meat3.osd import baconator as helper
from meat3.osd import steamlib

SOCK = "/run/meat3/meat3.sock"
CONFIG_FILE = helper.DEFAULT_CONFIG_FILE
LAUNCH_OPTIONS = helper.launch_options(CONFIG_FILE)
MANIFEST = core.MANIFEST_NAME
# typed from the daemon's own defaults, so a setting added there is parsed right here too
BOOL_KEYS = {k for k, v in core.DEFAULTS.items() if isinstance(v, bool)}
LIST_KEYS = {k for k, v in core.DEFAULTS.items() if isinstance(v, list)}
EXTRA_SPLIT = core.EXTRA_SPLIT
ROOT_UID = 0                                # meat3d runs as root; the tests point this at themselves
# ELF e_machine for the machines the layer is built for
ELF_MACHINE = {"x86_64": 0x3E, "amd64": 0x3E, "aarch64": 0xB7, "arm64": 0xB7}


# ----------------------------------------------------------------------------- daemon client
class DaemonError(Exception):
    pass


def call(path: str, req: dict) -> dict:
    """One request on a fresh connection; any transport problem becomes DaemonError."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    try:
        s.connect(path)
        f = s.makefile("rw")
        f.write(json.dumps(req) + "\n")
        f.flush()
        line = f.readline()
        if not line:
            raise DaemonError("the daemon closed the connection")
        r = json.loads(line)
    except (OSError, ValueError) as e:
        raise DaemonError(f"cannot talk to meat3d at {path}: {e}") from e
    finally:
        s.close()
    if not isinstance(r, dict):
        raise DaemonError("unexpected reply from the daemon")
    return r


def fetch(path: str) -> dict:
    """The baconator_get body; DaemonError when the daemon is down or too old to know the command."""
    r = call(path, {"cmd": "baconator_get"})
    if not r.get("ok"):
        raise DaemonError(str(r.get("msg") or "baconator_get refused"))
    return r


# ----------------------------------------------------------------------------- formatting
def _num(v, fmt: str = "{:.1f}") -> str:
    return fmt.format(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else "—"


def _age(s) -> str:
    if not isinstance(s, (int, float)) or isinstance(s, bool) or s < 0:
        return "—"
    s = int(s)
    if s < 60:
        return f"{s}s"
    if s < 3600:
        return f"{s // 60}m{s % 60:02d}s"
    return f"{s // 3600}h{s % 3600 // 60:02d}m"


def _clean(v, n: int = 60) -> str:
    """Daemon text for a terminal: no control characters (C0, C1 such as CSI U+009B, bidi overrides), bounded."""
    return "".join(c if c.isprintable() else "?" for c in str(v)[:n])


def show_value(v) -> str:
    if isinstance(v, bool):
        return "yes" if v else "no"
    if isinstance(v, list):
        return ", ".join(_clean(x, 80) for x in v) or "(none)"
    if v in ("", None):
        return "(automatic)" if v == "" else "—"
    return _clean(v, 80)


GAME_COLS = [("Program", 18), ("Mode", 6), ("AFR", 4), ("fps A", 6), ("fps B", 6), ("HO p50/p99 ms", 14),
             ("Fail", 5), ("Skip%", 6), ("Age p50/p99 ms", 15), ("Uneven%", 8), ("Device B", 9), ("Up", 7),
             ("Profile", 12)]


def game_row(g: dict) -> str:
    ho = f"{_num(g.get('handover_ms_p50'))}/{_num(g.get('handover_ms_p99'))}"
    fail = g.get("handover_fail")
    age = f"{_num(g.get('age_p50_ms'))}/{_num(g.get('age_p99_ms'))}"
    cells = [_clean(g.get("exe") or g.get("pid"), 17), _clean(g.get("mode") or "—", 6), _clean(g.get("afr") or "—", 4),
             _num(g.get("fps_a")), _num(g.get("fps_b")), ho, str(fail) if isinstance(fail, int) else "—",
             _num(g.get("skipped_pct")), age, _num(g.get("pace_uneven_pct")), _clean(g.get("b_state") or "—", 9),
             _age(g.get("since_s")), _clean(g.get("profile") or "global", 12)]
    return "".join(f"{c:<{w}}" for c, (_n, w) in zip(cells, GAME_COLS)).rstrip()


def _has(g: dict, *keys: str) -> bool:
    return any(isinstance(g.get(k), (int, float, str)) and not isinstance(g.get(k), bool) and g.get(k) != ""
               for k in keys)


def detail_lines(g: dict) -> list[str]:
    """The Stage 2b figures that do not fit the table, one dim line each; a figure the layer has not logged is left out."""
    out: list[str] = []
    parts = []
    if _has(g, "transport"):
        parts.append(f"transport {_clean(g['transport'], 12)}")
    if _has(g, "depth"):
        parts.append(f"depth {_num(g.get('depth'), '{:.0f}')}" + (f", {_num(g.get('queued_avg'))} queued" if _has(g, "queued_avg") else ""))
    if _has(g, "mb_frame"):
        parts.append(f"{_num(g.get('mb_frame'), '{:.1f}')} MB/frame handed over"
                     + (f", {_num(g.get('mb_s'), '{:.0f}')} MB/s" if _has(g, "mb_s") else ""))
    if _has(g, "pace_hold_ms"):
        parts.append(f"pacer hold p99 {_num(g.get('pace_hold_ms'))} ms")
    if _has(g, "both_pct"):
        top = f" ({_clean(g['both_top'], 20)} {_num(g.get('both_top_pct'), '{:.0f}')}%)" if g.get("both_top") else ""
        parts.append(f"{_num(g.get('both_pct'))}% of the work on both cards{top}")
    if _has(g, "dep_mb_frame"):
        parts.append(f"{_num(g.get('dep_mb_frame'))} MB/frame persistent (recon)")
    if _has(g, "pace_policy"):
        parts.append(f"pacer evens {'image-complete times' if g.get('pace_policy') == 'image' else 'release times'}"
                     + (f", on-screen unevenness {_num(g.get('img_uneven_pct'))}%" if _has(g, "img_uneven_pct") else ""))
    elif _has(g, "img_uneven_pct"):
        parts.append(f"on-screen unevenness {_num(g.get('img_uneven_pct'))}%")
    if _has(g, "gate_site"):
        parts.append(f"gate site {_clean(g['gate_site'], 12)}"
                     + (f", {_num(g.get('gate_delayed_pct'))}% of frames delayed" if _has(g, "gate_delayed_pct") else ""))
    if _has(g, "sync_mb_frame"):
        parts.append(f"{_num(g.get('sync_mb_frame'))} MB"
                     + (f" in {_num(g.get('sync_ms_frame'))} ms" if _has(g, "sync_ms_frame") else "")
                     + " synchronised per frame")
    if _has(g, "gpu_a_name"):
        how = f" ({_clean(g['gpu_a_how'], 20)})" if _has(g, "gpu_a_how") else ""
        parts.append(f"GPU A: {_clean(g['gpu_a_name'], 40)}{how}")
    if _has(g, "hud_nvml"):
        parts.append(f"HUD NVML {_clean(g['hud_nvml'], 30)}")
    cur = ""
    for p in parts:                                     # wrapped so a narrow terminal shows all of it
        if cur and len(cur) + len(p) > 80:
            out.append("      " + cur)
            cur = ""
        cur = f"{cur}; {p}" if cur else p
    if cur:
        out.append("      " + cur)
    split = [(n, g.get(f"age_{k}_ms")) for n, k in (("render", "render"), ("waiting", "queue"), ("copy", "xfer"),
                                                     ("hold", "hold"), ("other", "other"))]
    split = [f"{n} {_num(v)}" for n, v in split if isinstance(v, (int, float)) and not isinstance(v, bool)]
    if split:
        out.append("      frame age (ms) = " + " + ".join(split) + "  (first submit to present, as the layer sees it)")
    return out


def status_lines(body: dict) -> list[tuple[str, str]]:
    """(style, text) lines for the status view; style is head, text, dim, ok, warn or accent.

    Shared by the CLI and the TUI so both say the same thing; every daemon string is cleaned of control bytes."""
    out: list[tuple[str, str]] = [("head", "Wendy's Double Baconator")]
    sw = body.get("switch") if isinstance(body.get("switch"), dict) else {}
    if sw.get("on"):
        out.append(("ok", f"  Switch     {_clean(sw.get('line') or 'On', 100)}   (meat3-baconator off)"))
    else:
        out.append(("warn", f"  Switch     {_clean(sw.get('line') or 'Off', 100)}   (meat3-baconator on)"))
    clocks = body.get("clocks") if isinstance(body.get("clocks"), dict) else {}
    if clocks:
        hold = bool((body.get("settings") or {}).get("hold_clocks")) if isinstance(body.get("settings"), dict) else False
        out.append(("ok" if clocks.get("active") else "text",
                    f"  Clocks     {_clean(clocks.get('line') or '—', 100)}   "
                    f"(meat3-baconator hold-clocks {'off' if hold else 'on'})"))
        out.extend(("dim", "    " + _clean(t, 160)) for t in clockhold.status_rows_text(clocks))
    lay = body.get("layer") if isinstance(body.get("layer"), dict) else {}
    if lay.get("installed"):
        ver = f", version {_clean(lay['version'], 30)}" if lay.get("version") else ""
        out.append(("ok", f"  Layer      installed{ver}  {_clean(lay.get('library') or '—', 90)}"))
    else:
        out.append(("warn", "  Layer      not installed (run the meat3 installer with --baconator, see docs/baconator.md)"))
    if body.get("accepted"):
        out.append(("text", "  Notice     Experimental notice accepted"))
    else:
        out.append(("warn", "  Notice     Experimental notice not accepted: accept it in the GUI (Experimental tab) first"))
    if not body.get("can_write", True):
        out.append(("dim", "  Access     read-only for this user (changes need write permission on the daemon)"))
    gpus = [g for g in body.get("gpus") or [] if isinstance(g, dict)]
    pair = body.get("pair") if isinstance(body.get("pair"), dict) else {}
    out.append(("text", "  GPUs       " + ("none found" if not gpus else f"{len(gpus)} found")))
    for g in gpus:
        # two identical cards share one name: the role (card A / card B) and the address tell them apart
        tags = core.gpu_roles(g, pair) + [t for t, k in (("boot", "boot_vga"), ("integrated", "integrated")) if g.get(k)]
        out.append(("text", f"    {_clean(g.get('pci'), 14):<14} {_clean(g.get('name') or '?', 40):<40} "
                            f"{_clean(g.get('driver') or '', 12)} {' '.join(tags)}".rstrip()))
    if pair:
        out.append(("ok" if pair.get("ok") else "warn",
                    f"  Pairing    {'ok' if pair.get('ok') else 'problem'}: {_clean(pair.get('reason') or '—', 100)}"))
        out.append(("dim", f"             A {_clean(pair.get('a') or '—', 14)}   B {_clean(pair.get('b') or '—', 14)}"))
        if pair.get("a_how") in _A_HOW:
            out.append(("warn" if pair.get("a_ambiguous") else "dim",
                        f"             A is {_A_HOW[pair['a_how']]}" + ("; set gpu_a to choose" if pair.get("a_ambiguous") else "")))
    st = body.get("settings") if isinstance(body.get("settings"), dict) else {}
    out.append(("text", "  Settings"))
    for k in sorted(st):
        out.append(("text", f"    {_clean(k, 16):<16} {show_value(st[k])}"))
    profiles = body.get("profiles") if isinstance(body.get("profiles"), dict) else {}
    if profiles:
        out.append(("text", "  Profiles   (per game, over the settings above; change: meat3-baconator profile set)"))
        for key in sorted(profiles)[:64]:
            prof = profiles[key] if isinstance(profiles[key], dict) else {}
            out.append(("text", "    " + profile_text(key, prof)))
    out.append(("text", "  Launch options (Steam: game > Properties > Launch options)"))
    out.append(("accent", "    " + _clean(body.get("launch_options") or LAUNCH_OPTIONS, 200)))
    out.append(("text", ""))
    games = [g for g in body.get("games") or [] if isinstance(g, dict)]
    out.append(("head", "Running now"))
    if not games:
        out.append(("dim", "  nothing running with the layer loaded"))
        return out
    out.append(("dim", "  " + "".join(f"{n:<{w}}" for n, w in GAME_COLS).rstrip()))
    for g in games:
        bad = g.get("b_state") in ("degraded", "lost") or (isinstance(g.get("handover_fail"), int) and g["handover_fail"] > 0)
        out.append(("warn" if bad else "text", "  " + game_row(g)))
        out.extend(("dim", t) for t in detail_lines(g))
        if "with_it" in g:
            why = f": {_clean(g.get('why'), 100)}" if g.get("why") else ""
            out.append(("dim", f"      {'with it' if g['with_it'] else 'without it'}{why}"))
        elif g.get("afr") == "off" and g.get("off_reason"):
            out.append(("dim", f"      AFR off: {_clean(g['off_reason'], 100)}"))
    return out


# ----------------------------------------------------------------------------- set
def _truthy(text: str) -> bool:
    t = text.strip().lower()
    if t in ("1", "true", "yes", "on"):
        return True
    if t in ("0", "false", "no", "off"):
        return False
    raise ValueError(f"not a yes/no value: {text!r}")


def parse_settings(pairs: list[str]) -> dict:
    """key=value words -> the settings dict of baconator_set; ValueError on a word that cannot be typed."""
    out: dict = {}
    for word in pairs:
        key, eq, val = word.partition("=")
        key = key.strip()
        if not eq or not key:
            raise ValueError(f"expected key=value, got {word!r}")
        if key in BOOL_KEYS:
            try:
                out[key] = _truthy(val)
            except ValueError as e:
                raise ValueError(f"{key}: {e}") from None
        elif key in LIST_KEYS:
            parts = EXTRA_SPLIT.split(val) if key == "extra" else val.split(",")
            out.setdefault(key, [])
            out[key] += [p.strip() for p in parts if p.strip()]      # repeating a key adds to the list
        else:
            out[key] = val.strip()
    return out


# ----------------------------------------------------------------------------- doctor
def manifest_dirs(env: Optional[dict] = None) -> list[str]:
    """Where the Vulkan loader looks for implicit layer manifests (loader spec, Linux)."""
    env = os.environ if env is None else env
    home = env.get("HOME") or os.path.expanduser("~")
    data_home = env.get("XDG_DATA_HOME") or os.path.join(home, ".local/share")
    dirs = ["/etc/vulkan/implicit_layer.d", "/usr/local/etc/vulkan/implicit_layer.d"]
    cfg_dirs = (env.get("XDG_CONFIG_DIRS") or "/etc/xdg").split(":")
    dirs += [os.path.join(d, "vulkan/implicit_layer.d") for d in cfg_dirs if d]
    data_dirs = (env.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":")
    dirs += [os.path.join(d, "vulkan/implicit_layer.d") for d in data_dirs if d]
    dirs.append(os.path.join(data_home, "vulkan/implicit_layer.d"))
    seen: list[str] = []
    for d in dirs:
        if d not in seen:
            seen.append(d)
    return seen


def find_manifest(dirs: list[str]) -> Optional[str]:
    for d in dirs:
        p = os.path.join(d, MANIFEST)
        if os.path.isfile(p):
            return p
    return None


def elf_problem(path: str, machine: Optional[str] = None) -> Optional[str]:
    """None when path is a little-endian 64-bit ELF shared object for this machine, else why not."""
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError as e:
        return f"cannot read it: {e.strerror or e}"
    if len(head) < 20 or head[:4] != b"\x7fELF":
        return "not an ELF file"
    if head[4] != 2 or head[5] != 1:
        return "not a 64-bit little-endian ELF"
    if int.from_bytes(head[16:18], "little") != 3:
        return "not a shared object"
    want = ELF_MACHINE.get((machine or platform.machine()).lower())
    got = int.from_bytes(head[18:20], "little")
    if want is not None and got != want:
        return f"built for another machine (e_machine {got:#x}, this one wants {want:#x})"
    return None


def library_path(manifest: str) -> tuple[Optional[str], str]:
    """(library file named by the manifest, error text). Relative paths with a slash are relative to the manifest."""
    try:
        with open(manifest, "rb") as f:
            doc = json.loads(f.read(65536))
        lib = doc["layer"]["library_path"]
    except (OSError, ValueError, KeyError, TypeError) as e:
        return None, f"cannot read library_path from it ({e.__class__.__name__})"
    if not isinstance(lib, str) or not lib:
        return None, "library_path is empty"
    if "/" in lib and not os.path.isabs(lib):
        lib = os.path.normpath(os.path.join(os.path.dirname(manifest), lib))
    return lib, ""


# A doctor check that passes with this prefix on its hint is a warning: shown, not counted as a failure.
WARNING = "warning: "
_A_HOW = {"knob": "set by gpu_a", "only_discrete": "the only discrete GPU",
          "connected_display": "the discrete GPU that drives a display (most connected connectors)",
          "boot_vga_discrete": "the boot display device among several discrete GPUs",
          "first_discrete": "the lowest PCI address among several discrete GPUs",
          "boot_vga": "no discrete GPU: the boot display device", "first": "no discrete GPU: the first device"}


def gpu_a_check(gpus: list, pair: dict) -> tuple[bool, str, str]:
    """Which card the layer will take as GPU A and why (the daemon's pair: a_how, a_candidates). A warning (ok,
    with a hint) when several discrete GPUs compete and gpu_a is not set: the layer then chooses by its rule and
    logs a WARN, which is right for two identical cards but may not be the card the games run on."""
    a = pair.get("a") if isinstance(pair.get("a"), str) else ""
    if not a:
        return (False, "GPU A: none", "no GPU in the inventory for the layer to use")
    names = {g.get("pci"): g.get("name") for g in gpus if isinstance(g, dict)}
    how = pair.get("a_how") if isinstance(pair.get("a_how"), str) else ""
    cand = [c for c in pair.get("a_candidates") or [] if isinstance(c, str)]
    what = f"GPU A: {_clean(names.get(a) or 'GPU', 60)} ({_clean(a, 14)})"
    if how in _A_HOW:
        what += f", {_A_HOW[how]}"
    if pair.get("a_ambiguous"):
        return (True, what + f"; candidates {_clean(', '.join(cand), 120)}",
                WARNING + "several discrete GPUs and gpu_a is automatic: choose one with "
                "meat3-baconator set gpu_a=<pci> (or Card A in the GUI)")
    return (True, what, "")


def doctor_checks(sock: str, dirs: Optional[list[str]] = None) -> list[tuple[bool, str, str]]:
    """(ok, what was checked, hint when not ok)."""
    out: list[tuple[bool, str, str]] = []
    body: Optional[dict] = None
    try:
        body = fetch(sock)
        out.append((True, "daemon answers baconator_get", ""))
    except DaemonError as e:
        out.append((False, f"daemon: {_clean(e, 160)}",
                    "start it with: sudo systemctl start meat3d (an older meat3d does not know baconator_get: update meat3)"))
    mf = find_manifest(dirs if dirs is not None else manifest_dirs())
    if mf is None:
        out.append((False, f"layer manifest {MANIFEST} not found in the Vulkan loader search path",
                    "install the layer: re-run the meat3 installer with --baconator (docs/baconator.md)"))
    else:
        out.append((True, f"layer manifest {mf}", ""))
        lib, err = library_path(mf)
        if lib is None:
            out.append((False, f"layer library: {err}", "re-install the layer (the manifest is damaged)"))
        elif not os.path.isfile(lib):
            out.append((False, f"layer library {lib} is missing", "re-install the layer: the manifest points at a file that is not there"))
        else:
            why = elf_problem(lib)
            out.append((why is None, f"layer library {lib}" + ("" if why is None else f": {why}"),
                        "rebuild or re-install the layer for this machine"))
    if body is not None:
        gpus = [g for g in body.get("gpus") or [] if isinstance(g, dict)]
        out.append((len(gpus) >= 1, f"{len(gpus)} GPU(s) in the inventory", "no GPU found: is the amdgpu driver loaded?"))
        pair = body.get("pair") if isinstance(body.get("pair"), dict) else {}
        out.append(gpu_a_check(gpus, pair))
        out.append((bool(pair.get("ok")), f"pairing: {_clean(pair.get('reason') or 'no verdict', 120)}",
                    "alternate-frame rendering needs two identical GPUs; choose them under GPU A / GPU B, "
                    "or set same_device=true to test with one card"))
        conf = _clean(body.get("config_file") or CONFIG_FILE, 200)
    else:
        conf = CONFIG_FILE
    try:
        with open(conf, "rb") as f:
            f.read(1)
        out.append((True, f"settings file {conf} is readable", ""))
    except OSError as e:
        out.append((False, f"settings file {conf}: {e.strerror or e}",
                    "meat3d writes it at start and after every change: check that the daemon runs and that /tmp/meat3 is visible to you"))
        return out
    why = owner_problem(conf, ROOT_UID)
    out.append((why is None, "settings file and its directory belong to root" if why is None else why,
                "someone other than meat3d made them: restart meat3d (it moves such a directory aside and makes a "
                "new one), and look at who made it"))
    return out


def owner_problem(path: str, root_uid: int = 0) -> Optional[str]:
    """None when path and its directory are root's and nobody else can write them (what meat3d makes), else why.
    Every user's game reads this file, so whoever owns it decides their layer settings."""
    for p in (os.path.dirname(path) or ".", path):
        try:
            st = os.lstat(p)
        except OSError as e:
            return f"{p}: {e.strerror or e}"
        if stat.S_ISLNK(st.st_mode):
            return f"{p} is a symbolic link"
        if st.st_uid != root_uid:
            return f"{p} belongs to uid {st.st_uid}, not root"
        if st.st_mode & 0o022:
            return f"{p} can be written by others (mode {stat.S_IMODE(st.st_mode):o})"
    return None


# ----------------------------------------------------------------------------- commands
def cmd_status(args) -> int:
    body = fetch(args.socket)
    if args.json:
        print(json.dumps(body, indent=2, sort_keys=True))
    else:
        for _style, text in status_lines(body):
            print(text)
    return 0


def cmd_launch(args) -> int:
    try:
        line = fetch(args.socket).get("launch_options") or LAUNCH_OPTIONS
    except DaemonError:
        line = LAUNCH_OPTIONS                  # the line is fixed, so it is still right with the daemon down
    print(line)
    return 0


def cmd_set(args) -> int:
    try:
        settings = parse_settings(args.pairs)
    except ValueError as e:
        print(f"meat3-baconator: {e}", file=sys.stderr)
        return 2
    r = call(args.socket, {"cmd": "baconator_set", "settings": settings})
    if not r.get("ok"):
        print(f"refused: {_clean(r.get('msg') or 'no reason given', 300)}", file=sys.stderr)
        return 1
    print("saved: " + ", ".join(f"{k}={show_value(v)}" for k, v in sorted(settings.items()))
          + " (takes effect at the next game start)")
    if "games" in settings:
        # the same rule as the GUI: no session file without a games list
        try:
            if helper.drop_if_unlisted(r.get("settings") if isinstance(r.get("settings"), dict) else settings):
                print(f"session file removed: {helper.env_file()} (the games list is empty, so it would load the "
                      "layer into every Vulkan program; takes effect at your next login)")
        except OSError as e:
            print(f"meat3-baconator: the games list is empty but the session file could not be removed: {e}",
                  file=sys.stderr)
            return 1
    return 0


# ----------------------------------------------------------------------------- Steam games (games / add-game)
def game_rows(scan: "steamlib.Scan") -> list[dict]:
    """What the picker lists: one dict per installed game, with the daemon's verdict on its program name."""
    rows = []
    for g in scan.games:
        d = g.as_dict()
        exe = d["executables"][0] if d["executables"] else ""
        d["problem"] = "no program found in the install folder"
        if exe:
            try:
                core.validate({"games": [exe]})
                d["problem"] = ""
            except ValueError as e:
                d["problem"] = str(e)
        rows.append(d)
    return rows


def cmd_games(args) -> int:
    scan = steamlib.scan()
    rows = game_rows(scan)
    if args.json:
        print(json.dumps({"libraries": scan.libraries, "games": rows, "problems": scan.problems}, indent=2))
        return 0
    if not scan.roots:
        print("no Steam library found (looked in ~/.steam/steam, ~/.local/share/Steam and the Flatpak folder)")
        return 0
    for d in rows:
        names = ", ".join(d["executables"][:3]) or "-"
        print(f"{d['appid']:>8}  {_clean(d['name'], 48):<48}  {names}" + (f"   ({d['problem']})" if d["problem"] else ""))
    print(f"{len(rows)} game(s) in {len(scan.libraries)} librar{'y' if len(scan.libraries) == 1 else 'ies'}")
    return 0


def cmd_add_game(args) -> int:
    word = " ".join(args.game).strip()
    scan = steamlib.scan()
    hits = steamlib.resolve(scan.games, word)
    if not scan.roots:
        print("meat3-baconator: no Steam library found; use `set games=Name.exe` with the program name", file=sys.stderr)
        return 1
    if not hits:
        print(f"meat3-baconator: no installed Steam game matches {word!r} (see `meat3-baconator games`)", file=sys.stderr)
        return 1
    if len(hits) > 1:
        print(f"meat3-baconator: {word!r} matches {len(hits)} games, name one or give its app id:", file=sys.stderr)
        for g in hits[:10]:
            print(f"  {g.appid:>8}  {g.name}", file=sys.stderr)
        return 1
    g = hits[0]
    if not g.exe_names:
        print(f"meat3-baconator: found {g.name} but no program in its install folder; "
              "use `set games=Name.exe` with the name the Running table shows", file=sys.stderr)
        return 1
    exe = g.exe_names[0]
    try:
        core.validate({"games": [exe]})
    except ValueError as e:
        print(f"meat3-baconator: {g.name}: the daemon would refuse {exe!r} ({e})", file=sys.stderr)
        return 1
    body = fetch(args.socket)
    cur = list((body.get("settings") or {}).get("games") or [])
    if exe.casefold() in {x.casefold() for x in cur}:
        print(f"{exe} ({g.name}) is already in the games list")
        return 0
    sub = argparse.Namespace(socket=args.socket, pairs=["games=" + ",".join(cur + [exe])])
    print(f"{g.name}: {exe}" + (f" (other candidates: {', '.join(g.exe_names[1:4])})" if len(g.exe_names) > 1 else ""))
    return cmd_set(sub)


# ----------------------------------------------------------------------------- per-game profiles
PROFILE_OVERRIDES = tuple(core.PROFILE_KNOBS)


def _dep_profile_word(val: str):
    """dep_profile=@file reads the rules from a file (at most DEP_PROFILE_MAX_BYTES), dep_profile=none (or global,
    or empty) removes the game's profile, anything else is the text itself with \\n for a line end."""
    if val.lower() in ("", "none", "global", "default"):
        return None
    if val.startswith("@"):
        try:
            with open(os.path.expanduser(val[1:]), "rb") as f:
                raw = f.read(core.DEP_PROFILE_MAX_BYTES + 1)
        except OSError as e:
            raise ValueError(f"dep_profile: cannot read {val[1:]!r}: {e.strerror or e}") from None
        if len(raw) > core.DEP_PROFILE_MAX_BYTES:
            raise ValueError(f"dep_profile: {val[1:]!r} is over {core.DEP_PROFILE_MAX_BYTES} bytes")
        return raw.decode("utf-8", "replace")
    return val.replace("\\n", "\n")


def parse_profile(pairs: list[str]) -> dict:
    """key=value words -> the profile patch of baconator_profile_set. A setting given as `global` (or empty) goes
    back to the global one."""
    out: dict = {}
    for word in pairs:
        key, eq, val = word.partition("=")
        key, val = key.strip(), val.strip()
        if not eq or not key:
            raise ValueError(f"expected key=value, got {word!r}")
        if key == "enabled":
            try:
                out[key] = _truthy(val)
            except ValueError as e:
                raise ValueError(f"{key}: {e}") from None
        elif key == "processes":
            out[key] = [p.strip() for p in val.split(",") if p.strip()]
        elif key == "dep_profile":
            out[key] = _dep_profile_word(val)
        elif key in PROFILE_OVERRIDES and val.lower() in ("", "global", "default"):
            out[key] = None
        else:
            out[key] = val
    return out


def profile_target(word: str, profiles: dict, scan_fn=None) -> tuple:
    """(key, defaults for a new profile) for the user's word: an existing profile's key, else an installed Steam game
    (name or app id: key = app id, processes = the program found in its folder), else an executable name.
    ValueError when the word names nothing usable."""
    word = word.strip()
    if word in profiles:
        return word, {}
    low = {k.casefold(): k for k in profiles}
    if word.casefold() in low:
        return low[word.casefold()], {}
    scan = (scan_fn or steamlib.scan)()
    hits = steamlib.resolve(scan.games, word)
    if len(hits) > 1:
        raise ValueError(f"{word!r} matches {len(hits)} games, name one or give its app id: " +
                         ", ".join(f"{g.appid} {g.name}" for g in hits[:6]))
    if hits:
        g = hits[0]
        if g.appid in profiles:
            return g.appid, {}
        return core.profile_key(g.appid), {"name": g.name, "processes": list(g.exe_names[:1])}
    key = core.profile_key(word)
    return key, {"name": key, "processes": [key]}


def profile_text(key: str, prof: dict) -> str:
    on = prof.get("enabled", True) and prof.get("mode") != "off"
    over = [f"{k}={_clean(prof[k], 32)}" for k in PROFILE_OVERRIDES if k in prof]
    if prof.get("dep_profile"):
        over.append(f"dep_profile={len(str(prof['dep_profile']).splitlines())} lines")
    over = ", ".join(over) or "global settings"
    procs = prof.get("processes") if isinstance(prof.get("processes"), list) else []
    name = _clean(prof.get("name") or "", 40)
    return (f"{_clean(key, 12):>12}  {name:<40}  {_clean(','.join(str(p) for p in procs), 40):<40}  "
            f"{'on ' if on else 'off'}  {over}")


def cmd_profile(args) -> int:
    r = call(args.socket, {"cmd": "baconator_profile_list"})
    if not r.get("ok"):
        raise DaemonError(str(r.get("msg") or "baconator_profile_list refused (a meat3d older than profiles?)"))
    profiles = r.get("profiles") if isinstance(r.get("profiles"), dict) else {}
    if args.action == "list":
        if args.json:
            print(json.dumps(profiles, indent=2, sort_keys=True))
            return 0
        if not profiles:
            print("no per-game profiles: every game uses the global settings")
            return 0
        for key in sorted(profiles):
            print(profile_text(key, profiles[key]))
        return 0
    word = " ".join(args.game).strip() if args.action == "rm" else args.game[0]
    pairs = [] if args.action == "rm" else args.game[1:]
    try:
        patch = parse_profile(pairs)
        key, defaults = profile_target(word, profiles)
    except ValueError as e:
        print(f"meat3-baconator: {e}", file=sys.stderr)
        return 2
    if args.action == "rm":
        req = {"cmd": "baconator_profile_del", "key": key}
    else:
        if not defaults.get("processes", True) and "processes" not in patch:
            print(f"meat3-baconator: found {defaults.get('name') or key} but no program in its install folder; "
                  "give processes=Name.exe", file=sys.stderr)
            return 2
        req = {"cmd": "baconator_profile_set", "key": key, "profile": {**defaults, **patch}}
    r = call(args.socket, req)
    if not r.get("ok"):
        print(f"refused: {_clean(r.get('msg') or 'no reason given', 300)}", file=sys.stderr)
        return 1
    if args.action == "rm":
        print(f"profile {key} removed (takes effect at the next game start)")
    else:
        prof = (r.get("profiles") or {}).get(key) or req["profile"]
        print("saved: " + profile_text(key, prof) + " (takes effect at the next game start)")
    return 0


def cmd_session(args) -> int:
    want = args.state == "on"
    if not want:
        # removing the file needs nothing from the daemon, and is the way out when the daemon is down
        try:
            path = helper.set_global(False)
        except OSError as e:
            print(f"meat3-baconator: {e}", file=sys.stderr)
            return 1
        print(f"session file removed: {path} (takes effect at your next login)")
        return 0
    body = fetch(args.socket)
    if want and not (body.get("settings") or {}).get("games"):
        print("refused: the games list is empty, so the layer would load into every Vulkan program of the session. "
              "Set games first (meat3-baconator set games=Name.exe).", file=sys.stderr)
        return 1
    try:
        path = helper.set_global(True, str(body.get("config_file") or CONFIG_FILE))
    except (OSError, ValueError) as e:
        print(f"meat3-baconator: {e}", file=sys.stderr)
        return 1
    print(f"session file written: {path} (takes effect at your next login)")
    return 0


def session_after_on(body: dict) -> list:
    """After the switch went On: write the session file and give the running session the variables when a games list
    exists (never without one: the switch loads the layer only into listed games). Lines to print."""
    games = bool((body.get("settings") or {}).get("games"))
    cfg = str(body.get("config_file") or CONFIG_FILE)
    out, applied = [], []
    if games:
        try:
            if not helper.global_enabled():
                out.append(f"session file written: {helper.set_global(True, cfg)}")
            applied = helper.apply_to_session(cfg)
            if applied:
                out.append("the running session has the variables now (" + ", ".join(applied) + ")")
        except (OSError, ValueError) as e:
            out.append(f"the session file could not be written: {e}")
    advice = helper.session_advice(helper.session_state(cfg), applied, games)
    if advice:
        out.append(advice)
    return out


def cmd_switch(args) -> int:
    if args.cmd == "toggle":
        sw = fetch(args.socket).get("switch") or {}
        want = not sw.get("on")
    else:
        want = args.cmd == "on"
    r = call(args.socket, {"cmd": "baconator_switch", "on": want})
    if not r.get("ok"):
        print(f"refused: {_clean(r.get('msg') or 'no reason given', 300)}", file=sys.stderr)
        return 1
    line = _clean((r.get("switch") or {}).get("line") or ("On" if want else "Off"), 200)
    print(f"Wendy's Double Baconator: {line}")
    if r.get("msg"):
        print(_clean(r["msg"], 300))
    if want:
        for ln in session_after_on(r):
            print(ln)
    return 0


def cmd_hold_clocks(args) -> int:
    want = args.state == "on"
    r = call(args.socket, {"cmd": "baconator_set", "settings": {"hold_clocks": want}})
    if not r.get("ok"):
        print(f"refused: {_clean(r.get('msg') or 'no reason given', 300)}", file=sys.stderr)
        return 1
    print(f"Hold GPU clocks while active: {'on' if want else 'off'}"
          + (" (more heat and fan noise while the switch is On; restored when it goes Off)" if want else ""))
    clocks = r.get("clocks") if isinstance(r.get("clocks"), dict) else {}
    if clocks.get("line"):
        print(_clean(clocks["line"], 200))
    for t in clockhold.status_rows_text(clocks):
        print("  " + _clean(t, 200))
    return 0


def cmd_doctor(args) -> int:
    bad = 0
    for ok, what, hint in doctor_checks(args.socket):
        # ok with a WARNING hint: printed with its hint, but not a failure
        warn = ok and hint.startswith(WARNING)
        print(f"{('warn   ' if warn else 'ok     ') if ok else 'problem'}  {what}")
        if not ok:
            bad += 1
        if not ok or warn:
            print(f"         hint: {hint[len(WARNING):] if warn else hint}")
    return 1 if bad else 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="meat3-baconator", description=__doc__.split("\n\n")[0])
    ap.add_argument("--socket", default=os.environ.get("MEAT3_SOCKET", SOCK))
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name, text in (("on", "turn Wendy's Double Baconator on (listed games use both GPUs)"),
                       ("off", "turn it off: running games drop to one GPU, new games start without it"),
                       ("toggle", "turn it on when off, off when on")):
        sub.add_parser(name, help=text).set_defaults(fn=cmd_switch)
    p = sub.add_parser("status", help="the switch, layer, GPUs, pairing, settings and running games")
    p.add_argument("--json", action="store_true", help="print the daemon's reply as JSON")
    p.set_defaults(fn=cmd_status)
    sub.add_parser("launch", help="print the Steam launch options").set_defaults(fn=cmd_launch)
    p = sub.add_parser("hold-clocks", help="hold both cards at full clock while the switch is On (more heat, fan noise)")
    p.add_argument("state", choices=("on", "off"))
    p.set_defaults(fn=cmd_hold_clocks)
    p = sub.add_parser("set", help="change settings: key=value ... (lists are comma separated)")
    p.add_argument("pairs", nargs="+", metavar="key=value")
    p.set_defaults(fn=cmd_set)
    p = sub.add_parser("session", help="load the layer in every listed game from your next login")
    p.add_argument("state", choices=("on", "off"))
    p.set_defaults(fn=cmd_session)
    p = sub.add_parser("games", help="list the installed Steam games and the program name guessed for each")
    p.add_argument("--json", action="store_true", help="print JSON")
    p.set_defaults(fn=cmd_games)
    p = sub.add_parser("add-game", help="add an installed Steam game (name or app id) to the games list")
    p.add_argument("game", nargs="+", metavar="name-or-appid")
    p.set_defaults(fn=cmd_add_game)
    p = sub.add_parser("profile", help="per-game profiles: list | set <game> key=value ... | rm <game>")
    p.add_argument("action", choices=("list", "set", "rm"))
    p.add_argument("game", nargs="*", metavar="game [key=value ...]")
    p.add_argument("--json", action="store_true", help="list: print JSON")
    p.set_defaults(fn=cmd_profile)
    sub.add_parser("doctor", help="check the install; exit status 1 when a check fails").set_defaults(fn=cmd_doctor)
    args = ap.parse_args(argv)
    if args.cmd == "profile" and args.action != "list" and not args.game:
        ap.error(f"profile {args.action}: name the game (Steam name or app id, or the program name)")
    try:
        return args.fn(args)
    except DaemonError as e:
        print(f"meat3-baconator: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
