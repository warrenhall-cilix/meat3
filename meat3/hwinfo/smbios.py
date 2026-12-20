"""SMBIOS / DMI table parser (DMTF DSP0134), read from /sys/firmware/dmi/tables/DMI (root only) with the
world-readable /sys/class/dmi/id files as the fallback for the board, BIOS and system strings.

Only the structure types the System page shows are decoded: 0 BIOS, 1 System, 2 Baseboard, 3 Chassis,
4 Processor, 9 System slot, 16 Physical memory array, 17 Memory device. Never touches I2C or the SPD chips:
the firmware has already read them, this only reads what it wrote into the table.
"""
from __future__ import annotations

import struct
from typing import Optional

from .util import Ctx

MEM_TYPE = {1: "Other", 2: "Unknown", 3: "DRAM", 4: "EDRAM", 5: "VRAM", 6: "SRAM", 7: "RAM", 8: "ROM", 9: "Flash",
            0xA: "EEPROM", 0xF: "SDRAM", 0x10: "SGRAM", 0x11: "RDRAM", 0x12: "DDR", 0x13: "DDR2", 0x14: "DDR2 FB-DIMM",
            0x18: "DDR3", 0x19: "FBD2", 0x1A: "DDR4", 0x1B: "LPDDR", 0x1C: "LPDDR2", 0x1D: "LPDDR3", 0x1E: "LPDDR4",
            0x1F: "Logical non-volatile device", 0x20: "HBM", 0x21: "HBM2", 0x22: "DDR5", 0x23: "LPDDR5", 0x24: "HBM3"}
FORM = {1: "Other", 2: "Unknown", 3: "SIMM", 4: "SIP", 5: "Chip", 6: "DIP", 7: "ZIP", 8: "Proprietary card",
        9: "DIMM", 0xA: "TSOP", 0xB: "Row of chips", 0xC: "RIMM", 0xD: "SODIMM", 0xE: "SRIMM", 0xF: "FB-DIMM",
        0x10: "Die"}
ECC = {1: "Other", 2: "Unknown", 3: "None", 4: "Parity", 5: "Single-bit ECC", 6: "Multi-bit ECC", 7: "CRC"}
CHASSIS = {1: "Other", 2: "Unknown", 3: "Desktop", 4: "Low profile desktop", 5: "Pizza box", 6: "Mini tower",
           7: "Tower", 8: "Portable", 9: "Laptop", 0xA: "Notebook", 0xB: "Handheld", 0xC: "Docking station",
           0xD: "All in one", 0xE: "Sub notebook", 0xF: "Space-saving", 0x10: "Lunch box", 0x11: "Main server chassis",
           0x17: "Rack mount chassis", 0x1C: "Blade", 0x1F: "Convertible", 0x20: "Detachable"}
SLOT_WIDTH = {1: "other", 2: "unknown", 3: "x8 bit", 4: "16 bit", 5: "32 bit", 6: "64 bit", 7: "128 bit",
              8: "x1", 9: "x2", 0xA: "x4", 0xB: "x8", 0xC: "x12", 0xD: "x16", 0xE: "x32"}
SLOT_USE = {1: "other", 2: "unknown", 3: "available", 4: "in use", 5: "unavailable"}
SLOT_PCIE = {0xA5: "PCI Express", 0xA6: "PCI Express", 0xA7: "PCI Express", 0xA8: "PCI Express", 0xA9: "PCI Express",
             0xA1: "PCI Express", 0x06: "PCI", 0x0A: "PCI-X", 0x07: "PCMCIA"}


class Struct:
    def __init__(self, typ: int, handle: int, data: bytes, strings: list[str]):
        self.type, self.handle, self.data, self.strings = typ, handle, data, strings

    def u8(self, o: int) -> Optional[int]:
        return self.data[o] if o < len(self.data) else None

    def u16(self, o: int) -> Optional[int]:
        return struct.unpack_from("<H", self.data, o)[0] if o + 2 <= len(self.data) else None

    def u32(self, o: int) -> Optional[int]:
        return struct.unpack_from("<I", self.data, o)[0] if o + 4 <= len(self.data) else None

    def u64(self, o: int) -> Optional[int]:
        return struct.unpack_from("<Q", self.data, o)[0] if o + 8 <= len(self.data) else None

    def s(self, o: int) -> str:
        i = self.u8(o)
        if not i or i > len(self.strings):
            return ""
        return self.strings[i - 1].strip()


def parse_tables(blob: bytes) -> list[Struct]:
    """Walk the structure table. A truncated or odd table ends the walk; it never raises."""
    out, pos, n = [], 0, len(blob)
    while pos + 4 <= n:
        typ, ln, handle = blob[pos], blob[pos + 1], struct.unpack_from("<H", blob, pos + 2)[0]
        if ln < 4 or pos + ln > n:
            break
        p = pos + ln
        strings: list[str] = []
        while p < n and blob[p] != 0:                  # the string set: NUL-terminated strings, then one more NUL
            z = blob.find(b"\x00", p)
            z = n if z < 0 else z
            strings.append(blob[p:z].decode("utf-8", "replace"))
            p = z + 1
        out.append(Struct(typ, handle, blob[pos:pos + ln], strings))
        if typ == 127:
            break
        pos = p + 1 if strings else p + 2
    return out


def of_type(structs: list[Struct], t: int) -> list[Struct]:
    return [s for s in structs if s.type == t]


def decode_bios(s: Struct) -> dict:
    rom = s.u8(0x09)
    return {"vendor": s.s(0x04), "version": s.s(0x05), "date": s.s(0x08),
            "rom_kb": (rom + 1) * 64 if rom is not None else None,
            "release": f"{s.u8(0x14)}.{s.u8(0x15)}" if s.u8(0x14) not in (None, 0xFF) else ""}


def decode_system(s: Struct) -> dict:
    u = s.data[8:24] if len(s.data) >= 24 else b""
    uuid = ""
    if u and u != b"\x00" * 16 and u != b"\xff" * 16:
        a, b, c = struct.unpack_from("<IHH", u)
        uuid = f"{a:08x}-{b:04x}-{c:04x}-{u[8:10].hex()}-{u[10:16].hex()}"
    return {"manufacturer": s.s(0x04), "product": s.s(0x05), "version": s.s(0x06), "serial": s.s(0x07),
            "uuid": uuid, "sku": s.s(0x19), "family": s.s(0x1A)}


def decode_board(s: Struct) -> dict:
    return {"manufacturer": s.s(0x04), "product": s.s(0x05), "version": s.s(0x06), "serial": s.s(0x07),
            "asset": s.s(0x08)}


def decode_chassis(s: Struct) -> dict:
    t = s.u8(0x05)
    return {"manufacturer": s.s(0x04), "type": CHASSIS.get((t or 0) & 0x7F, f"type {t}"), "version": s.s(0x06),
            "serial": s.s(0x07)}


def decode_processor(s: Struct) -> dict:
    return {"socket": s.s(0x04), "manufacturer": s.s(0x07), "version": s.s(0x10), "max_mhz": s.u16(0x14),
            "current_mhz": s.u16(0x16), "cores": s.u8(0x23), "enabled": s.u8(0x24), "threads": s.u8(0x25),
            "upgrade": s.u8(0x19)}


def decode_slot(s: Struct) -> dict:
    t = s.u8(0x05)
    return {"designation": s.s(0x04), "type": SLOT_PCIE.get(t, f"type 0x{t:02x}" if t is not None else ""),
            "width": SLOT_WIDTH.get(s.u8(0x06), ""), "usage": SLOT_USE.get(s.u8(0x07), "")}


def decode_array(s: Struct) -> dict:
    cap = s.u32(0x07)
    kb = cap
    if cap == 0x80000000:
        ext = s.u64(0x0F)
        kb = (ext or 0) // 1024
    return {"ecc": ECC.get(s.u8(0x06), "?"), "max_gib": (kb or 0) / (1024 * 1024) if kb is not None else None,
            "slots": s.u16(0x0D)}


def decode_memory(s: Struct) -> dict:
    """Type 17. Size field: 0 = empty slot, 0xFFFF unknown, 0x7FFF = see the extended size, bit 15 = KiB."""
    raw = s.u16(0x0C)
    mib: Optional[int] = None
    if raw is None or raw == 0:
        mib = 0
    elif raw == 0xFFFF:
        mib = None
    elif raw == 0x7FFF:
        mib = (s.u32(0x1C) or 0) & 0x7FFFFFFF
    elif raw & 0x8000:
        mib = (raw & 0x7FFF) // 1024
    else:
        mib = raw
    speed, conf = s.u16(0x15), s.u16(0x20)
    if speed == 0xFFFF and s.u32(0x54) is not None:
        speed = s.u32(0x54)
    if conf == 0xFFFF and s.u32(0x58) is not None:
        conf = s.u32(0x58)
    attr = s.u8(0x1B)
    tw, dw = s.u16(0x08), s.u16(0x0A)
    mv = lambda o: (lambda v: None if v in (None, 0) else v)(s.u16(o))
    return {"locator": s.s(0x10), "bank": s.s(0x11), "size_mib": mib, "type": MEM_TYPE.get(s.u8(0x12), "?"),
            "form": FORM.get(s.u8(0x0E), "?"), "speed": None if speed in (None, 0, 0xFFFF) else speed,
            "configured_speed": None if conf in (None, 0, 0xFFFF) else conf, "manufacturer": s.s(0x17),
            "serial": s.s(0x18), "asset": s.s(0x19), "part": s.s(0x1A), "rank": (attr & 0x0F) if attr else None,
            "total_width": tw, "data_width": dw, "min_mv": mv(0x22), "max_mv": mv(0x24), "conf_mv": mv(0x26),
            "technology": s.u8(0x28), "firmware": s.s(0x2B) if len(s.data) > 0x2B else ""}


def load(ctx: Ctx) -> tuple[Optional[list[Struct]], str, str]:
    """(structures, smbios version, why not). The table file is root-only; without it the caller falls back
    to /sys/class/dmi/id."""
    def build():
        blob, why = None, ""
        try:
            with open(ctx.p("/sys/firmware/dmi/tables/DMI"), "rb") as f:
                blob = f.read(4 << 20)
        except FileNotFoundError:
            why = "no SMBIOS table on this machine"
        except PermissionError:
            why = "permission denied (the table is root-only)"
        except OSError as e:
            why = e.strerror or "read error"
        ver = ""
        ep = ctx.read_bytes("/sys/firmware/dmi/tables/smbios_entry_point", 64)
        if ep and ep[:5] == b"_SM3_" and len(ep) >= 9:
            ver = f"{ep[7]}.{ep[8]}"
        elif ep and ep[:4] == b"_SM_" and len(ep) >= 8:
            ver = f"{ep[6]}.{ep[7]}"
        return (parse_tables(blob), ver, "") if blob else (None, ver, why)
    return ctx.once("smbios", build)
