"""Shared pieces of the System page: the result tree, a read-only file reader that never raises, and the
context every collector gets (a root prefix for fixtures, plus the few privileged readers, replaceable in tests).

A collector returns a `Node`. A node has rows (label, value, flags) and children; every value is text.
Identifiers (serial numbers, UUIDs, MAC addresses, WWNs, ...) are rows with `sens=True`: the report and the GUI
hide them unless the user asks for them (see report.py). A reading that is missing is written as
"not available: <reason>", never left out silently and never raised.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import time
from typing import Callable, Optional

HIDDEN = "hidden (identifier)"


def na(why: str) -> str:
    return f"not available: {why}"


class Node:
    """One entry of the tree. rows: [label, value, sens, level] (level "", "warn" or "bad")."""

    def __init__(self, id: str, title: str, note: str = ""):
        self.id, self.title, self.note = id, title, note
        self.rows: list[list] = []
        self.children: list["Node"] = []
        self.pre = ""                      # preformatted block (drawings, long lists)

    def row(self, label: str, value, sens: bool = False, level: str = "") -> "Node":
        self.rows.append([label, "" if value is None else str(value), bool(sens), level])
        return self

    def opt(self, label: str, value, why: str = "not reported", sens: bool = False, level: str = "") -> "Node":
        """A row that says "not available: why" when the value is missing or empty."""
        if value is None or value == "":
            return self.row(label, na(why))
        return self.row(label, value, sens, level)

    def child(self, id: str, title: str, note: str = "") -> "Node":
        c = Node(f"{self.id}/{id}" if self.id else id, title, note)
        self.children.append(c)
        return c

    def add(self, node: "Node") -> "Node":
        self.children.append(node)
        return node

    def to_dict(self) -> dict:
        d = {"id": self.id, "title": self.title, "rows": self.rows, "children": [c.to_dict() for c in self.children]}
        if self.note:
            d["note"] = self.note
        if self.pre:
            d["pre"] = self.pre
        return d


class Ctx:
    """Where to read from and how. `root` is "/" on a real machine and a fixture directory in tests; the
    privileged readers are callables so a test can hand in canned bytes."""

    def __init__(self, root: str = "/", nvme_log: Optional[Callable] = None, smartctl: Optional[Callable] = None,
                 run: Optional[Callable] = None, statvfs: Optional[Callable] = None, is_root: Optional[bool] = None,
                 ethtool: Optional[Callable] = None, now: Optional[float] = None):
        self.root = root.rstrip("/") or "/"
        replay = self.root != "/"        # a fixture directory: privileged answers come from its _replay/ folder
        self.nvme_log = nvme_log or (self._replay_log if replay else (lambda dev, lid, size: None))   # (dev, log id, bytes) -> bytes | None
        self.smartctl = smartctl or (self._replay_json("smartctl") if replay else (lambda dev: None))  # dev -> smartctl -j dict | None
        self.run = run or (self._replay_run if replay else (lambda argv, timeout=10: None))       # optional read-only tools -> stdout | None
        self.statvfs = statvfs or (self._replay_statvfs if replay else _statvfs)
        self.ethtool = ethtool or (self._replay_json("ethtool", {}) if replay else (lambda ifname: {}))
        if is_root is None:
            is_root = replay or (hasattr(os, "geteuid") and os.geteuid() == 0)
        self.is_root = bool(is_root)
        self.now = now
        self.cache: dict = {}

    # -- canned answers for fixtures
    def _replay_file(self, *parts: str) -> Optional[str]:
        return read_text(os.path.join(self.root, "_replay", *parts))

    def _replay_log(self, dev: str, lid: int, size: int):
        try:
            with open(os.path.join(self.root, "_replay", "nvme", f"{os.path.basename(dev)}_{lid:02x}.bin"), "rb") as f:
                return f.read()
        except OSError:
            return None

    def _replay_json(self, kind: str, default=None):
        import json

        def f(dev: str):
            t = self._replay_file(kind, os.path.basename(dev) + ".json")
            try:
                return json.loads(t) if t else default
            except ValueError:
                return default
        return f

    def _replay_statvfs(self, path: str):
        import json
        try:
            m = json.loads(self._replay_file("statvfs.json") or "{}")
        except ValueError:
            return None
        rel = path[len(self.root):] if path.startswith(self.root) else path
        v = m.get(rel or "/")
        return tuple(v) if v else None

    def _replay_run(self, argv, timeout=10):
        return self._replay_file("run", os.path.basename(argv[0]) + ".txt")

    def p(self, path: str) -> str:
        return path if self.root == "/" else os.path.join(self.root, path.lstrip("/"))

    def rel(self, real: str) -> str:
        """A real path back to its path inside the root."""
        if self.root == "/":
            return real
        r = os.path.realpath(self.root)
        return real[len(r):] or "/" if real.startswith(r) else real

    def read(self, path: str) -> Optional[str]:
        return read_text(self.p(path))

    def read_why(self, path: str) -> tuple[Optional[str], str]:
        return read_why(self.p(path))

    def read_bytes(self, path: str, limit: int = 1 << 20) -> Optional[bytes]:
        try:
            with open(self.p(path), "rb") as f:
                return f.read(limit)
        except OSError:
            return None

    def ls(self, path: str) -> list[str]:
        try:
            return sorted(os.listdir(self.p(path)))
        except OSError:
            return []

    def exists(self, path: str) -> bool:
        return os.path.exists(self.p(path))

    def real(self, path: str) -> str:
        return os.path.realpath(self.p(path))

    def int(self, path: str, base: int = 10) -> Optional[int]:
        v = self.read(path)
        if not v:
            return None
        try:
            return int(v.split()[0], base)
        except ValueError:
            return None

    def tool(self, name: str) -> Optional[str]:
        """True-ish when an optional tool can be used: installed (live) or canned (fixture)."""
        if self.root == "/":
            return shutil.which(name)
        return name if self._replay_file("run", name + ".txt") is not None else None

    def once(self, key: str, fn: Callable):
        if key not in self.cache:
            self.cache[key] = fn()
        return self.cache[key]


def _statvfs(path: str):
    try:
        s = os.statvfs(path)
        return s.f_blocks * s.f_frsize, s.f_bavail * s.f_frsize
    except OSError:
        return None


def read_text(path: str) -> Optional[str]:
    try:
        with open(path, "r", errors="replace") as f:
            return f.read().strip()
    except (OSError, ValueError):
        return None


def read_why(path: str) -> tuple[Optional[str], str]:
    try:
        with open(path, "r", errors="replace") as f:
            return f.read().strip(), ""
    except FileNotFoundError:
        return None, "not present on this machine"
    except PermissionError:
        return None, "permission denied (needs root)"
    except OSError as e:
        return None, e.strerror or "read error"


def run_tool(argv: list[str], timeout: float = 10.0) -> Optional[str]:
    """Run an optional read-only tool; None on any failure. Callers pass fixed argv only."""
    if not shutil.which(argv[0]):
        return None
    try:
        p = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, stdin=subprocess.DEVNULL)
        return p.stdout if p.returncode == 0 else None
    except (OSError, subprocess.TimeoutExpired):
        return None


# ---- formatting
def human_bytes(n: Optional[float], binary: bool = True) -> str:
    if n is None:
        return ""
    base, units = (1024.0, ["B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB", "ZiB", "YiB"]) if binary else \
        (1000.0, ["B", "kB", "MB", "GB", "TB", "PB", "EB", "ZB", "YB"])
    v = float(n)
    for u in units:
        if abs(v) < base or u == units[-1]:
            return f"{v:.0f} {u}" if u == "B" or v == int(v) and v < 1000 else f"{v:.1f} {u}"
        v /= base
    return str(n)


def human_gb(n: float) -> str:
    """Disk sizes the way drives are sold (powers of ten)."""
    return human_bytes(n, binary=False)


def hexint(s: Optional[str]) -> Optional[int]:
    try:
        return int((s or "").strip(), 16)
    except ValueError:
        return None


def bdf_ok(name: str) -> bool:
    return bool(re.fullmatch(r"[0-9a-f]{4,8}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]", name, re.I))


def kv_lines(text: Optional[str], sep: str = ":") -> dict:
    out = {}
    for line in (text or "").splitlines():
        if sep in line:
            k, _, v = line.partition(sep)
            out.setdefault(k.strip(), v.strip())
    return out


def now_s() -> float:
    return time.time()
