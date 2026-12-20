"""Find the user's Steam libraries and the installed games in them, and guess each game's process names.

Pure standard library, no Qt, and read-only: nothing here writes a file or follows a symlink out of a library.
Used by the Wendy's Double Baconator tab's "Pick from Steam" dialog and by `meat3-baconator games` / `add-game`.

Steam keeps its data as Valve's text KeyValues ("key" "value" pairs, nested in braces). `parse_kv` reads that
tolerantly: it never raises, it keeps what it could read and reports what it skipped. Everything else collects
problems in a list instead of raising, so one broken manifest hides one game, not the list.
"""
from __future__ import annotations

import os
import re
from dataclasses import dataclass, field
from typing import Iterable, Optional

# ----------------------------------------------------------------------------- limits (bounded work)
MAX_FILE_BYTES = 4 * 1024 * 1024          # a manifest or libraryfolders.vdf larger than this is skipped
MAX_DEPTH_KV = 32                         # nesting limit of the KeyValues parser
MAX_LIBRARIES = 32
MAX_MANIFESTS = 5000                      # per library
MAX_FILES_PER_GAME = 600                  # directory entries examined per game while looking for executables
EXE_DEPTH = 3                             # sub-directory levels below the install directory that are searched
MAX_TOP_ENTRIES = 5000                    # entries read at the top of an install directory (not charged to the budget)
MAX_EXES = 8                              # candidates kept per game

# ----------------------------------------------------------------------------- where Steam lives
# relative to the home directory; the first existing one of a realpath wins (they are usually symlinks to one another)
STEAM_ROOTS = (
    ".steam/steam",
    ".steam/root",
    ".local/share/Steam",
    ".var/app/com.valvesoftware.Steam/.local/share/Steam",          # Flatpak
    "snap/steam/common/.local/share/Steam",                         # Snap
)

# ----------------------------------------------------------------------------- what is not a game (one table)
# Known app ids of tools, runtimes and redistributables, and name patterns for the ones with no stable id.
NOT_GAME_IDS = {
    "228980": "Steamworks Common Redistributables",
    "1070560": "Steam Linux Runtime 1.0 (scout)",
    "1391110": "Steam Linux Runtime 2.0 (soldier)",
    "1628350": "Steam Linux Runtime 3.0 (sniper)",
    "4183110": "Steam Linux Runtime 4.0",
    "1493710": "Proton Experimental",
    "2180100": "Proton Hotfix",
    "1887720": "Proton 7.0",
    "2348590": "Proton 8.0",
    "2805730": "Proton 9.0",
    "1245040": "Proton 5.0",
    "1420170": "Proton 5.13",
    "1580130": "Proton 6.3",
    "858280": "Proton 3.7 Beta",
    "930400": "Proton 3.16 Beta",
    "961940": "Proton 3.16",
    "1113280": "Proton 4.11",
    "1054830": "Proton 4.2",
    "1161040": "Proton BattlEye Runtime",
    "1826330": "Proton EasyAntiCheat Runtime",
    "250820": "SteamVR",
}
NOT_GAME_NAME_RE = re.compile(
    r"^(Proton\b|Steam Linux Runtime|Steamworks Common|SteamVR$|Steam Controller|Steam Deck|"
    r".*\b(Redistributable|Redist)s?\b|.*\bDedicated Server$|.*\bSDK$|.*\bSoundtrack$|.*\bBenchmark Tool$)", re.I)

# Names that are never the game itself, on a file basename (lower-cased, without the extension).
NOT_EXE_RE = re.compile(
    # whole tokens only (bounded by a separator or the ends), so Crashday.exe or Patch Quest.exe are kept
    r"(^|[\W_])("
    r"unins\d*|setup|install|installer|uninstall|uninstaller|"                  # installers
    r"crashhandler|crashreporter|crashreport|crashpad|crashsender|bugreport|bugreporter|bugsplat\w*|errorreporter|"
    r"unitycrashhandler\d*|unrealcefsubprocess|ue4prereqsetup\w*|"
    r"dxsetup|dxwebsetup|vcredist\w*|vc_redist\w*|dotnet\w*|oalinst|physx\w*|"
    r"launcher|updater|patcher|"                                                # launchers and updaters
    r"easyanticheat\w*|eac|battleye|beservice\w*|"
    r"cef|cefsubprocess|helper|webhelper|subprocess|"
    r"7z|wine|wineboot|winecfg|proton|python\d*|"
    r"notification_helper|ue4editor|"
    r"config|settings|benchmark"
    r")([\W_]|\d*$)"
    # CamelCase compounds that end in a helper word (DarktideLauncher, MyGameCrashHandler64)
    r"|\w(launcher|updater|crashhandler|crashreporter|setup)\d*$", re.I)

NOT_EXE_PATTERNS_TEXT = ("installers and uninstallers, crash and bug reporters, launchers, updaters and patchers, "
                         "anti-cheat services, web and CEF helpers, redistributable installers, configuration tools")


# ----------------------------------------------------------------------------- KeyValues parser
def parse_kv(text: str, problems: Optional[list] = None) -> dict:
    """Valve text KeyValues -> nested dict (keys lower-cased). Never raises.

    Handles quoted strings with the escapes \\n \\t \\\\ \\" , unquoted tokens, // comments, a BOM, any whitespace,
    and `"key" { ... }` nesting. A repeated key keeps the last value. Garbage is skipped and noted in `problems`.
    """
    if problems is None:
        problems = []
    if not isinstance(text, str):
        problems.append("not text")
        return {}
    if text.startswith("﻿"):
        text = text[1:]
    n = len(text)
    pos = 0

    def skip_ws() -> None:
        nonlocal pos
        while pos < n:
            c = text[pos]
            if c.isspace():
                pos += 1
            elif c == "/" and text.startswith("//", pos):
                e = text.find("\n", pos)
                pos = n if e < 0 else e + 1
            else:
                break

    def token() -> Optional[tuple]:
        """('s', string) | ('{',) | ('}',) | None at the end. An unterminated string yields what it had."""
        nonlocal pos
        skip_ws()
        if pos >= n:
            return None
        c = text[pos]
        if c in "{}":
            pos += 1
            return (c,)
        if c == '"':
            pos += 1
            out = []
            while pos < n:
                c = text[pos]
                if c == "\\" and pos + 1 < n:
                    out.append({"n": "\n", "t": "\t", "\\": "\\", '"': '"'}.get(text[pos + 1], text[pos + 1]))
                    pos += 2
                elif c == '"':
                    pos += 1
                    return ("s", "".join(out))
                else:
                    out.append(c)
                    pos += 1
            problems.append("unterminated string")
            return ("s", "".join(out))
        start = pos
        while pos < n and not text[pos].isspace() and text[pos] not in '{}"':
            pos += 1
        return ("s", text[start:pos])

    def block(depth: int, top: bool) -> dict:
        out: dict = {}
        while True:
            t = token()
            if t is None:
                if not top:
                    problems.append("missing closing brace")
                return out
            if t[0] == "}":
                if top:
                    problems.append("unexpected closing brace")
                    continue
                return out
            if t[0] == "{":
                problems.append("brace without a key")
                if depth < MAX_DEPTH_KV:
                    block(depth + 1, False)
                continue
            key = t[1].lower()
            if key.startswith("[") and key.endswith("]"):
                problems.append(f"conditional {key!r} ignored")
                continue
            v = token()
            if v is None:
                problems.append(f"key {key!r} has no value")
                return out
            if v[0] == "{":
                if depth >= MAX_DEPTH_KV:
                    problems.append("nesting too deep")
                    return out
                out[key] = block(depth + 1, False)
            elif v[0] == "}":
                problems.append(f"key {key!r} has no value")
                if top:
                    continue
                return out
            else:
                if v[1].startswith("[") and v[1].endswith("]"):      # "key" [$WIN32] "value": drop the condition
                    problems.append(f"conditional {v[1]!r} ignored")
                    v2 = token()
                    if v2 is None or v2[0] != "s":
                        continue
                    v = v2
                out[key] = v[1]

    return block(0, True)


def _read_text(path: str, problems: list) -> Optional[str]:
    try:
        with open(path, "rb") as f:
            raw = f.read(MAX_FILE_BYTES + 1)
    except OSError as e:
        problems.append(f"{path}: {e.strerror or e}")
        return None
    if len(raw) > MAX_FILE_BYTES:
        problems.append(f"{path}: larger than {MAX_FILE_BYTES // 1024} KiB, skipped")
        return None
    return raw.decode("utf-8", "replace")


# ----------------------------------------------------------------------------- data
@dataclass
class Exe:
    name: str                 # what the process name will be, e.g. Darktide.exe
    rel: str                  # path inside the install directory
    size: int
    kind: str                 # "windows" or "native"


@dataclass
class Game:
    appid: str
    name: str
    installdir: str           # as the manifest names it
    path: str                 # absolute install directory ("" when it does not exist)
    library: str              # the library folder that holds it
    size: int = 0             # SizeOnDisk, bytes
    last_played: int = 0      # unix seconds, 0 when unknown
    exes: list = field(default_factory=list)       # Exe, largest first

    @property
    def kind(self) -> str:
        return self.exes[0].kind if self.exes else "unknown"

    @property
    def exe_names(self) -> list:
        out: list = []
        for e in self.exes:
            if e.name not in out:
                out.append(e.name)
        return out

    def as_dict(self) -> dict:
        return {"appid": self.appid, "name": self.name, "installdir": self.installdir, "path": self.path,
                "library": self.library, "size": self.size, "last_played": self.last_played, "kind": self.kind,
                "executables": self.exe_names}


@dataclass
class Scan:
    roots: list = field(default_factory=list)          # Steam installs found
    libraries: list = field(default_factory=list)      # library folders (each holds steamapps/)
    games: list = field(default_factory=list)          # Game, sorted by name
    skipped: list = field(default_factory=list)        # (appid, name, why) for tools and runtimes
    problems: list = field(default_factory=list)       # text, for the user; never fatal


# ----------------------------------------------------------------------------- finding libraries
def find_roots(home: Optional[str] = None) -> list:
    home = home or os.environ.get("HOME") or os.path.expanduser("~")
    out: list = []
    seen: set = set()
    for rel in STEAM_ROOTS:
        p = os.path.join(home, rel)
        try:
            if not os.path.isdir(p):
                continue
            real = os.path.realpath(p)
        except OSError:
            continue
        if real not in seen:
            seen.add(real)
            out.append(real)
    return out


def library_folders(root: str, problems: Optional[list] = None) -> list:
    """The root itself plus every folder libraryfolders.vdf lists (old "1" "path" and new "1" { "path" } forms)."""
    if problems is None:
        problems = []
    libs = [root]
    for rel in ("steamapps/libraryfolders.vdf", "config/libraryfolders.vdf"):
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        text = _read_text(path, problems)
        if text is None:
            continue
        sub: list = []
        data = parse_kv(text, sub)
        problems += [f"{rel}: {p}" for p in sub]
        top = data.get("libraryfolders", data)
        if not isinstance(top, dict):
            continue
        for k, v in top.items():
            if not k.isdigit():
                continue
            p = v.get("path") if isinstance(v, dict) else v
            if isinstance(p, str) and p.strip():
                libs.append(p.strip())
        break
    out: list = []
    seen: set = set()
    for p in libs:
        if not os.path.isabs(p):
            problems.append(f"library folder {p!r} is not an absolute path, skipped")
            continue
        try:
            real = os.path.realpath(p)
            if not os.path.isdir(os.path.join(real, "steamapps")):
                if p != root:
                    problems.append(f"library folder {p} has no steamapps directory, skipped")
                continue
        except OSError:
            continue
        if real not in seen:
            seen.add(real)
            out.append(real)
        if len(out) >= MAX_LIBRARIES:
            break
    return out


# ----------------------------------------------------------------------------- games
def not_a_game(appid: str, name: str) -> str:
    """Why this is a tool or runtime ("" when it looks like a game)."""
    if appid in NOT_GAME_IDS:
        return NOT_GAME_IDS[appid]
    if NOT_GAME_NAME_RE.match(name or ""):
        return "tool or runtime"
    return ""


def _int(v, default: int = 0) -> int:
    try:
        return max(0, int(str(v).strip()))
    except (TypeError, ValueError):
        return default


def parse_manifest(text: str, problems: Optional[list] = None) -> Optional[dict]:
    """appmanifest text -> {appid, name, installdir, size, last_played}, or None when it is not a usable manifest."""
    state = parse_kv(text, problems if problems is not None else [])
    a = state.get("appstate")
    if not isinstance(a, dict):
        return None
    appid = str(a.get("appid", "")).strip()
    name = str(a.get("name", "") or "").strip()
    inst = str(a.get("installdir", "") or "").strip()
    if not appid.isdigit() or not inst:
        return None
    return {"appid": appid, "name": name or inst, "installdir": inst, "size": _int(a.get("sizeondisk")),
            "last_played": _int(a.get("lastplayed"))}


def _safe_child(base: str, rel: str) -> Optional[str]:
    """base/rel when it stays inside base after resolving, else None (a manifest's installdir is untrusted)."""
    if not rel or os.path.isabs(rel) or ".." in rel.replace("\\", "/").split("/"):
        return None
    p = os.path.join(base, rel)
    try:
        if not os.path.realpath(p).startswith(os.path.realpath(base) + os.sep):
            return None
    except OSError:
        return None
    return p


def _is_elf(path: str) -> bool:
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def guess_executables(install_dir: str, max_files: int = MAX_FILES_PER_GAME) -> list:
    """Executables that will show up as the process name, largest first. Windows .exe files at the top level and up to
    EXE_DEPTH directories down; native ELF files when there is no .exe. Symlinks are never followed, at most
    `max_files` directory entries are looked at, nothing is written."""
    exes: list = []
    elfs: list = []
    budget = [max_files]
    try:
        if os.path.islink(install_dir) or not os.path.isdir(install_dir):
            return []
    except OSError:
        return []

    queue = [(install_dir, "", 0)]
    while queue:                                    # breadth first: shallow candidates win the budget
        d, rel, depth = queue.pop(0)
        try:
            with os.scandir(d) as it:
                entries = sorted(it, key=lambda e: e.name)
        except OSError:
            continue
        for n, e in enumerate(entries):
            if depth == 0:                          # the top level is read first and has its own, larger cap
                if n >= MAX_TOP_ENTRIES:
                    break
            else:
                if budget[0] <= 0:
                    break
                budget[0] -= 1
            try:
                if e.is_symlink():
                    continue
                if e.is_dir(follow_symlinks=False):
                    if depth < EXE_DEPTH:
                        queue.append((e.path, f"{rel}{e.name}/", depth + 1))
                    continue
                if not e.is_file(follow_symlinks=False):
                    continue
                base, ext = os.path.splitext(e.name)
                is_exe = ext.lower() == ".exe"
                st = e.stat(follow_symlinks=False)
            except OSError:
                continue
            r = f"{rel}{e.name}"
            if is_exe:
                if not NOT_EXE_RE.search(base) and st.st_size > 0:
                    exes.append(Exe(e.name, r, st.st_size, "windows"))
            elif st.st_mode & 0o111 and ext.lower() not in (".so", ".sh", ".dll", ".py", ".txt", ".json") \
                    and ".so." not in e.name and not NOT_EXE_RE.search(base) and st.st_size > 0 and _is_elf(e.path):
                elfs.append(Exe(e.name, r, st.st_size, "native"))
        if budget[0] <= 0 and depth > 0:
            queue.clear()

    def key(x):                                     # UE: <Project>-Win64-Shipping.exe is the process; then size
        return (0 if re.search(r"-(win64|wingdk|win32)-shipping$", x.name[:-4], re.I) else 1, -x.size, x.rel)

    exes.sort(key=key)
    elfs.sort(key=lambda x: (-x.size, x.rel))
    return (exes + elfs)[:MAX_EXES]               # Windows first; a native build is offered too


def scan_library(library: str, problems: Optional[list] = None, skipped: Optional[list] = None,
                 with_exes: bool = True) -> list:
    if problems is None:
        problems = []
    apps = os.path.join(library, "steamapps")
    games: list = []
    try:
        names = sorted(n for n in os.listdir(apps) if n.startswith("appmanifest_") and n.endswith(".acf"))
    except OSError as e:
        problems.append(f"{apps}: {e.strerror or e}")
        return games
    for fn in names[:MAX_MANIFESTS]:
        path = os.path.join(apps, fn)
        text = _read_text(path, problems)
        if text is None:
            continue
        sub: list = []
        m = parse_manifest(text, sub)
        if m is None:
            problems.append(f"{fn}: not a usable app manifest" + (f" ({sub[0]})" if sub else ""))
            continue
        why = not_a_game(m["appid"], m["name"])
        if why:
            if skipped is not None:
                skipped.append((m["appid"], m["name"], why))
            continue
        common = os.path.join(apps, "common")
        d = _safe_child(common, m["installdir"])
        path_ = d if d and os.path.isdir(d) and not os.path.islink(d) else ""
        g = Game(m["appid"], m["name"], m["installdir"], path_, library, m["size"], m["last_played"])
        if path_ and with_exes:
            g.exes = guess_executables(path_)
        games.append(g)
    return games


def scan(home: Optional[str] = None, with_exes: bool = True) -> Scan:
    """Everything in one call; this is what the GUI thread and the CLI run. Never raises."""
    r = Scan()
    try:
        r.roots = find_roots(home)
        libs: list = []
        for root in r.roots:
            for lib in library_folders(root, r.problems):
                if lib not in libs:
                    libs.append(lib)
        r.libraries = libs
        seen: set = set()
        for lib in libs:
            for g in scan_library(lib, r.problems, r.skipped, with_exes):
                if g.appid not in seen:
                    seen.add(g.appid)
                    r.games.append(g)
    except Exception as e:          # noqa: BLE001 - the contract is "never raise"; report and return what we have
        r.problems.append(f"unexpected error while scanning: {e}")
    r.games.sort(key=lambda g: (g.name.lower(), g.appid))
    return r


def resolve(games: Iterable, query: str) -> list:
    """Games matching a user's word: an exact app id, else an exact name (case-insensitive), else a name that
    contains the text. An empty list means no match; more than one means ambiguous."""
    q = (query or "").strip()
    if not q:
        return []
    games = list(games)
    if q.isdigit():
        hit = [g for g in games if g.appid == q]
        if hit:
            return hit
    low = q.lower()
    hit = [g for g in games if g.name.lower() == low]
    if hit:
        return hit
    return [g for g in games if low in g.name.lower()]
