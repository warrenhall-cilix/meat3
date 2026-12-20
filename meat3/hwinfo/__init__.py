"""System page data (HWiNFO-style hardware information), read-only.

`collect(section, ctx)` returns one section as a tree (dict). Sections are a fixed list; the daemon serves them
through the `hwinfo_get` request, and `python3 -m meat3.hwinfo` prints them locally (no daemon, no install:
without root the privileged values say "not available").
"""
from __future__ import annotations

import importlib
import time
import traceback
from typing import Optional

from .util import Ctx, Node, na

# (id, title, module, function, seconds the result may be reused; 0 = read once until Refresh)
SECTIONS = [
    ("summary", "Summary", "machine", "collect_summary", 0),
    ("cpu", "CPU", "machine", "collect_cpu", 0),
    ("memory", "Memory", "machine", "collect_memory", 10),
    ("board", "Motherboard and BIOS", "machine", "collect_board", 0),
    ("pci", "PCI tree", "pci", "collect", 5),
    ("storage", "Storage", "disks", "collect", 10),
    ("gpu", "GPUs", "gpu", "collect_gpus", 5),
    ("displays", "Displays", "gpu", "collect_displays", 10),
    ("usb", "USB", "devices", "collect_usb", 10),
    ("network", "Network", "devices", "collect_network", 10),
    ("audio", "Audio", "devices", "collect_audio", 30),
    ("inputs", "Input, Bluetooth, cameras", "devices", "collect_inputs", 30),
    ("system", "System and firmware", "system", "collect_system", 10),
]
SECTION_IDS = tuple(s[0] for s in SECTIONS)
_by_id = {s[0]: s for s in SECTIONS}


def section_title(sid: str) -> str:
    return _by_id[sid][1]


def collect(sid: str, ctx: Optional[Ctx] = None) -> dict:
    """One section as a dict tree. Never raises: an error in a collector becomes a row saying so."""
    if sid not in _by_id:
        raise KeyError(sid)
    ctx = ctx or Ctx()
    _, title, mod, fn, _ttl = _by_id[sid]
    try:
        node = getattr(importlib.import_module(f"{__name__}.{mod}"), fn)(ctx)
    except Exception as e:          # a bug or an odd file must not take the page down
        node = Node(sid, title)
        node.row(title, na(f"could not read this section ({type(e).__name__}: {e})"), level="bad")
        node.pre = traceback.format_exc(limit=3)
    d = node.to_dict()
    d["id"], d["title"] = sid, title
    return d


class Cache:
    """What the daemon keeps: each section's result for its time-to-live (0 = until a refresh is asked for), and a
    lock per section so two clients never run the same slow read twice at once."""

    MIN_REFRESH_S = 2.0          # a client asking for Refresh in a loop gets the last result, not a new read

    def __init__(self, ctx_factory=Ctx):
        import threading
        self.ctx_factory = ctx_factory
        self.items: dict[str, tuple[float, dict]] = {}
        self.locks = {s: threading.Lock() for s in SECTION_IDS}
        self.static_ctx: Optional[Ctx] = None
        self.lock = threading.Lock()

    def get(self, sid: str, refresh: bool = False) -> dict:
        if sid not in _by_id:
            raise KeyError(sid)
        ttl = _by_id[sid][4]
        with self.locks[sid]:
            hit = self.items.get(sid)
            age = time.monotonic() - hit[0] if hit else None
            if hit and (age < self.MIN_REFRESH_S or not refresh and (ttl == 0 or age < ttl)):
                return hit[1]
            with self.lock:                       # one Ctx for the static parts (SMBIOS, ids files) across sections
                if self.static_ctx is None:
                    self.static_ctx = self.ctx_factory()
                ctx = self.static_ctx
                if refresh and sid == "summary":  # Refresh of the first page also re-reads the static facts
                    self.static_ctx = ctx = self.ctx_factory()
            for k in ("pci", "cpufacts", "cpuinfo"):   # topology and dynamic reads are redone on every real read
                ctx.cache.pop(k, None)
            data = collect(sid, ctx)
            self.items[sid] = (time.monotonic(), data)
            return data
