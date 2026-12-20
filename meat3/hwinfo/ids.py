"""pci.ids and usb.ids: readable names for numeric ids. Missing files give the numeric ids back."""
from __future__ import annotations

import os
from typing import Optional

from .util import Ctx

PCI_IDS = ["/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids", "/usr/share/pci.ids",
           "/var/lib/pciutils/pci.ids", "/usr/share/pciids/pci.ids"]
USB_IDS = ["/usr/share/hwdata/usb.ids", "/usr/share/misc/usb.ids", "/usr/share/usb.ids", "/var/lib/usbutils/usb.ids"]


class IdDb:
    def __init__(self):
        self.vendors: dict[int, str] = {}
        self.devices: dict[tuple, str] = {}
        self.subsys: dict[tuple, str] = {}
        self.classes: dict[tuple, str] = {}
        self.source = ""

    @property
    def loaded(self) -> bool:
        return bool(self.vendors)


def _parse(text: str, db: IdDb, usb: bool) -> None:
    vid = did = None
    cls = sub = None
    in_class = False
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        tabs = len(line) - len(line.lstrip("\t"))
        body = line.strip()
        try:
            if tabs == 0:
                in_class, vid = False, None
                if body.startswith("C ") and len(body) > 5:
                    in_class = True
                    cls = int(body[2:4], 16)
                    db.classes[(cls,)] = body[5:].strip()
                elif _hex4(body[:4]) and body[4:6] == "  ":
                    vid = int(body[:4], 16)
                    db.vendors[vid] = body[6:].strip()
            elif tabs == 1:
                if in_class:
                    sub = int(body[:2], 16)
                    db.classes[(cls, sub)] = body[4:].strip()
                elif vid is not None and _hex4(body[:4]):
                    did = int(body[:4], 16)
                    db.devices[(vid, did)] = body[6:].strip()
            elif tabs == 2:
                if in_class:
                    db.classes[(cls, sub, int(body[:2], 16))] = body[4:].strip()
                elif not usb and vid is not None and did is not None and _hex4(body[:4]) and body[4] == " ":
                    parts = body.split(None, 2)
                    db.subsys[(vid, did, int(parts[0], 16), int(parts[1], 16))] = parts[2] if len(parts) > 2 else ""
        except (ValueError, IndexError):
            continue


def _hex4(s: str) -> bool:
    return len(s) == 4 and all(c in "0123456789abcdef" for c in s.lower())


def load(ctx: Ctx, usb: bool = False) -> IdDb:
    def build():
        db = IdDb()
        for p in (USB_IDS if usb else PCI_IDS):
            t = ctx.read(p)
            if t:
                _parse(t, db, usb)
                db.source = p
                break
        return db
    return ctx.once("usbids" if usb else "pciids", build)


def vendor_name(db: IdDb, vid: Optional[int]) -> str:
    if vid is None:
        return "?"
    return db.vendors.get(vid, f"0x{vid:04x}")


def device_name(db: IdDb, vid: Optional[int], did: Optional[int]) -> str:
    if vid is None or did is None:
        return "?"
    return db.devices.get((vid, did), f"device 0x{did:04x}")


def class_name(db: IdDb, code: Optional[int]) -> str:
    """code = the 24-bit class code of /sys/.../class."""
    if code is None:
        return "?"
    base, sub, pi = (code >> 16) & 0xFF, (code >> 8) & 0xFF, code & 0xFF
    return db.classes.get((base, sub, pi)) or db.classes.get((base, sub)) or db.classes.get((base,)) \
        or _BASE.get(base) or f"class 0x{code:06x}"


_BASE = {0x01: "Mass storage controller", 0x02: "Network controller", 0x03: "Display controller",
         0x04: "Multimedia controller", 0x05: "Memory controller", 0x06: "Bridge", 0x07: "Communication controller",
         0x08: "Generic system peripheral", 0x09: "Input device controller", 0x0C: "Serial bus controller",
         0x0D: "Wireless controller", 0x11: "Signal processing controller"}


def short_name(name: str) -> str:
    """pci.ids names are 'Navi 48 [Radeon RX 9070/9070 XT/9070 GRE]': the bracket is the product name."""
    if " [" in name and name.rstrip().endswith("]"):
        return name[name.rindex(" [") + 2:-1]
    return name
