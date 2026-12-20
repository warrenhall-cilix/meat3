"""PCI: the real topology (root port -> bridges -> devices) from /sys/bus/pci/devices, with names from pci.ids.

Per device: ids, class, driver, link now and at maximum, IOMMU group, power state, NUMA node, BARs, MSI, SR-IOV,
AER counters, ASPM and the capability list (config space, which only root can read past the first 64 bytes).

The link is judged against what both ends can do (the lower of the device's own maximum and its parent's), so a
Gen4 drive behind a Gen5 root port is not flagged. A link below that gets a warning, with the reminder that GPUs
(and drives) lower their link when idle. RDNA cards have an internal PCIe switch: the endpoint's own link is the
card's internal one and says nothing about the slot. The slot link is the link above the topmost bridge of the card
itself; `meat3.backends.pcilink.slot_link` (when present) gives the verdict, `slot_of` here is the plain reading.
"""
from __future__ import annotations

import os
import re
import struct
from typing import Optional

from . import ids as idmod
from .util import Ctx, Node, bdf_ok, hexint, human_bytes, na

PCI_DIR = "/sys/bus/pci/devices"
GEN = {2.5: 1, 5.0: 2, 8.0: 3, 16.0: 4, 32.0: 5, 64.0: 6}
CAPS = {0x01: "Power management", 0x02: "AGP", 0x03: "VPD", 0x04: "Slot identification", 0x05: "MSI",
        0x06: "CompactPCI hot swap", 0x07: "PCI-X", 0x08: "HyperTransport", 0x09: "Vendor specific",
        0x0A: "Debug port", 0x0C: "Hot plug", 0x0D: "Bridge subsystem id", 0x10: "PCI Express", 0x11: "MSI-X",
        0x12: "SATA config", 0x13: "Advanced features", 0x14: "Enhanced allocation"}
EXT_CAPS = {0x01: "Advanced error reporting", 0x02: "Virtual channel", 0x03: "Device serial number",
            0x04: "Power budgeting", 0x05: "Root complex link", 0x0B: "Vendor specific", 0x0D: "ACS",
            0x0E: "ARI", 0x0F: "ATS", 0x10: "SR-IOV", 0x13: "PRI", 0x15: "Resizable BAR", 0x16: "Dynamic power allocation",
            0x18: "Latency tolerance reporting", 0x19: "Secondary PCIe", 0x1B: "PASID", 0x1E: "L1 PM substates",
            0x1F: "Precision time measurement", 0x23: "Data object exchange", 0x25: "Data link feature",
            0x26: "Physical layer 16 GT/s", 0x2A: "Physical layer 32 GT/s"}
PCIE_TYPE = {0: "endpoint", 1: "legacy endpoint", 4: "root port", 5: "upstream switch port",
             6: "downstream switch port", 7: "PCIe to PCI bridge", 8: "PCI to PCIe bridge", 9: "root complex endpoint",
             10: "root complex event collector"}


def parse_speed(t: Optional[str]) -> Optional[float]:
    m = re.match(r"\s*(\d+(?:\.\d+)?)\s*GT/s", t or "")
    return float(m.group(1)) if m else None


def parse_width(t: Optional[str]) -> Optional[int]:
    try:
        v = int((t or "").strip())
        return v if v > 0 else None
    except ValueError:
        return None


def fmt_link(speed: Optional[float], width: Optional[int]) -> str:
    if speed is None and width is None:
        return "?"
    g = GEN.get(speed) if speed else None
    s = "?" if speed is None else f"{speed:g} GT/s" + (f" (PCIe {g}.0)" if g else "")
    return f"{s} x{'?' if width is None else width}"


def parse_resource(text: Optional[str]) -> list[dict]:
    """BAR 0-5 and the ROM from the `resource` file: [{n, start, size, io, prefetch, is64, above4g}]."""
    out = []
    for n, line in enumerate((text or "").splitlines()[:7]):
        f = line.split()
        if len(f) < 3:
            continue
        try:
            a, b, fl = int(f[0], 16), int(f[1], 16), int(f[2], 16)
        except ValueError:
            continue
        if b <= a and a == 0:
            continue
        out.append({"n": n, "start": a, "size": b - a + 1, "io": bool(fl & 0x100), "prefetch": bool(fl & 0x2000),
                    "is64": bool(fl & 0x100000), "above4g": a >= 1 << 32 and not (fl & 0x100), "rom": n == 6})
    return out


def parse_config(cfg: bytes) -> dict:
    """Capability list and the PCIe capability's fields from raw config space. Never raises."""
    r = {"caps": [], "ext": [], "pcie": {}, "full": len(cfg) > 256}
    try:
        if len(cfg) < 64 or not (struct.unpack_from("<H", cfg, 6)[0] & 0x10):
            return r
        ptr, seen = cfg[0x34] & 0xFC, set()
        while ptr and ptr not in seen and ptr + 2 <= len(cfg):
            seen.add(ptr)
            cid, nxt = cfg[ptr], cfg[ptr + 1] & 0xFC
            r["caps"].append(CAPS.get(cid, f"capability 0x{cid:02x}"))
            if cid == 0x10 and ptr + 0x14 <= len(cfg):
                fl = struct.unpack_from("<H", cfg, ptr + 2)[0]
                devctl = struct.unpack_from("<H", cfg, ptr + 8)[0]
                lcap = struct.unpack_from("<I", cfg, ptr + 0xC)[0]
                lctl = struct.unpack_from("<H", cfg, ptr + 0x10)[0]
                names = {0: "none", 1: "L0s", 2: "L1", 3: "L0s and L1"}
                r["pcie"] = {"type": PCIE_TYPE.get((fl >> 4) & 0xF, "?"), "mps": 128 << ((devctl >> 5) & 7),
                             "mrrs": 128 << ((devctl >> 12) & 7), "aspm_support": names[(lcap >> 10) & 3],
                             "aspm_enabled": names[lctl & 3]}
            ptr = nxt
        if len(cfg) > 0x100:
            off, seen = 0x100, set()
            while off and off not in seen and off + 4 <= len(cfg):
                seen.add(off)
                h = struct.unpack_from("<I", cfg, off)[0]
                if h in (0, 0xFFFFFFFF):
                    break
                r["ext"].append(EXT_CAPS.get(h & 0xFFFF, f"extended capability 0x{h & 0xFFFF:04x}"))
                off = (h >> 20) & 0xFFC
    except (struct.error, IndexError):
        pass
    return r


def scan(ctx: Ctx) -> dict:
    """bdf -> device facts, parent links resolved from the sysfs path (never from bus numbers)."""
    def build():
        db = idmod.load(ctx)
        devs: dict[str, dict] = {}
        for name in ctx.ls(PCI_DIR):
            if not bdf_ok(name):
                continue
            real = ctx.real(f"{PCI_DIR}/{name}")
            parts = real.split(os.sep)
            i = next((n for n, p in enumerate(parts) if re.fullmatch(r"pci[0-9a-f]{4,8}:[0-9a-f]{2}", p)), None)
            chain = [p for p in parts[i + 1:] if bdf_ok(p)] if i is not None else [name]
            code = hexint(ctx.read(f"{PCI_DIR}/{name}/class"))
            d = {"bdf": name, "real": real, "root": parts[i] if i is not None else "", "chain": chain,
                 "parent": chain[-2] if len(chain) > 1 else None,
                 "vid": hexint(ctx.read(f"{PCI_DIR}/{name}/vendor")), "did": hexint(ctx.read(f"{PCI_DIR}/{name}/device")),
                 "svid": hexint(ctx.read(f"{PCI_DIR}/{name}/subsystem_vendor")),
                 "sdid": hexint(ctx.read(f"{PCI_DIR}/{name}/subsystem_device")), "code": code,
                 "speed": parse_speed(ctx.read(f"{PCI_DIR}/{name}/current_link_speed")),
                 "width": parse_width(ctx.read(f"{PCI_DIR}/{name}/current_link_width")),
                 "max_speed": parse_speed(ctx.read(f"{PCI_DIR}/{name}/max_link_speed")),
                 "max_width": parse_width(ctx.read(f"{PCI_DIR}/{name}/max_link_width")),
                 "driver": os.path.basename(ctx.real(f"{PCI_DIR}/{name}/driver")) if ctx.exists(f"{PCI_DIR}/{name}/driver") else ""}
            d["vendor_name"] = idmod.vendor_name(db, d["vid"])
            d["name"] = idmod.device_name(db, d["vid"], d["did"])
            d["class_name"] = idmod.class_name(db, code)
            d["is_gpu"] = code is not None and (code >> 16) == 0x03
            devs[name] = d
        for d in devs.values():                       # other functions of a GPU card (HDMI audio) share its link
            d["gpu_fn"] = d["is_gpu"] or any(o["is_gpu"] for o in devs.values() if o["bdf"].rsplit(".", 1)[0] == d["bdf"].rsplit(".", 1)[0])
        return devs
    return ctx.once("pci", build)


def bars(ctx: Ctx, bdf: str) -> list[dict]:
    return parse_resource(ctx.read(f"{PCI_DIR}/{bdf}/resource"))


def on_card_chain(devs: dict, d: dict) -> list[str]:
    """Bridges of the card itself above a GPU: same PCI vendor as the GPU, never the root port."""
    chain = d["chain"][:-1]
    on_card = []
    for b in reversed(chain[1:]):                      # never the root port (chain[0])
        pd = devs.get(b)
        if pd and pd["vid"] == d["vid"]:
            on_card.append(b)
        else:
            break
    return list(reversed(on_card))


def slot_of(devs: dict, d: dict) -> Optional[dict]:
    """The slot link of a GPU, past its own on-card bridges. None when the GPU sits on the root complex."""
    if len(d["chain"]) < 2:
        return None
    card = on_card_chain(devs, d)
    top = devs.get(card[0]) if card else d
    up = devs.get(top["parent"]) if top and top["parent"] else None
    if not up:
        return None
    caps_s = [x for x in (up["max_speed"], top["max_speed"]) if x]
    caps_w = [x for x in (up["max_width"], top["max_width"]) if x]
    return {"bridge": up["bdf"], "card_bridges": card, "cur_speed": up["speed"], "cur_width": up["width"],
            "cap_speed": min(caps_s) if len(caps_s) == 2 else None,
            "cap_width": min(caps_w) if len(caps_w) == 2 else None}


def slot_verdict(ctx: Ctx, d: dict) -> Optional[str]:
    """The careful slot-link verdict of `meat3.backends.pcilink.slot_link` (ok / unverified / degraded / unknown / n/a), when
    that module is part of this tree. It reads the real /sys itself, so it is used on a live machine only."""
    if ctx.root != "/":
        return None
    try:
        from meat3.backends import pcilink
    except ImportError:
        return None
    try:
        busy = ctx.read(f"{PCI_DIR}/{d['bdf']}/gpu_busy_percent")
        r = pcilink.slot_link(d["real"], float(busy) if busy and busy.replace(".", "").isdigit() else None)
        return f"{r['verdict']}" + (f": {r['why']}" if r.get("why") else "")
    except Exception as e:
        return na(f"pcilink failed ({e})")


def _judge_link(devs: dict, d: dict) -> tuple[str, str]:
    """(level, text) for the link row of a device. Judged against what both ends support."""
    cs, cw, ms, mw = d["speed"], d["width"], d["max_speed"], d["max_width"]
    if None in (cs, cw, ms, mw):
        return "", ""
    par = devs.get(d["parent"]) if d["parent"] else None
    capw, caps = mw, ms
    if par and par["max_speed"] and par["max_width"] and (par["code"] or 0) >> 8 == 0x0604:
        caps, capw = min(ms, par["max_speed"]), min(mw, par["max_width"])
    if d["parent"] is None:
        return "", ""                                  # a root port: its link is judged on the device below it
    if cw < capw:
        return "warn", f"width below what both ends support ({fmt_link(caps, capw)}): slot sharing, bifurcation or a poor contact"
    if cs < caps:
        if d.get("gpu_fn"):
            return "warn", ("speed below maximum: GPUs lower the link when idle; check under load. "
                            "Cards with an internal switch (RDNA) show their internal link here, not the slot's")
        return "warn", f"speed below what both ends support ({fmt_link(caps, capw)}); drives and bridges lower it to save power"
    return "", ""


def _dev_node(ctx: Ctx, devs: dict, d: dict, db: idmod.IdDb) -> Node:
    bdf = d["bdf"]
    n = Node(f"pci/{bdf}", f"{bdf}  {idmod.short_name(d['name'])}")
    base = f"{PCI_DIR}/{bdf}"
    n.row("Name", d["name"])
    n.row("Vendor", f"{d['vendor_name']} [{d['vid']:04x}]" if d["vid"] is not None else na("no vendor file"))
    n.row("Device id", f"{d['did']:04x}" if d["did"] is not None else na("no device file"))
    if d["svid"] is not None and d["sdid"] is not None and (d["svid"] or d["sdid"]):
        sub = db.subsys.get((d["vid"], d["did"], d["svid"], d["sdid"]), "")
        n.row("Subsystem", f"{idmod.vendor_name(db, d['svid'])} [{d['svid']:04x}:{d['sdid']:04x}]" + (f" {sub}" if sub else ""))
    n.row("Class", f"{d['class_name']} [{d['code']:06x}]" if d["code"] is not None else na("no class file"))
    rev = ctx.read(f"{base}/revision")
    n.opt("Revision", rev and rev.replace("0x", ""), "no revision file")
    n.row("Driver", d["driver"] or "none bound")
    n.row("Slot path", " > ".join(d["chain"]))
    # link
    cur, mx = fmt_link(d["speed"], d["width"]), fmt_link(d["max_speed"], d["max_width"])
    if d["speed"] is None and d["max_speed"] is None:
        n.row("Link", "no PCIe link (not a PCIe function, or the kernel does not report it)")
    else:
        lv, why = _judge_link(devs, d)
        n.row("Link now", cur + (f"  - {why}" if why else ""), level=lv)
        n.row("Link maximum", mx)
        if d["is_gpu"]:
            slot = slot_of(devs, d)
            if slot and slot["card_bridges"]:
                n.row("Slot link", f"{fmt_link(slot['cur_speed'], slot['cur_width'])} now, "
                      f"{fmt_link(slot['cap_speed'], slot['cap_width'])} at most (link above {slot['card_bridges'][0]}, "
                      f"the card's own bridge); the endpoint's link above is internal to the card")
            elif slot:
                n.row("Slot link", f"{fmt_link(slot['cur_speed'], slot['cur_width'])} now, "
                      f"{fmt_link(slot['cap_speed'], slot['cap_width'])} at most")
            v = slot_verdict(ctx, d)
            if v:
                n.row("Slot link verdict (pcilink)", v, level="bad" if v.startswith("degraded") else "")
    grp = ctx.real(f"{base}/iommu_group") if ctx.exists(f"{base}/iommu_group") else ""
    n.opt("IOMMU group", os.path.basename(grp), "no IOMMU group (IOMMU off or not supported)")
    numa = ctx.read(f"{base}/numa_node")
    n.opt("NUMA node", None if numa in (None, "-1") else numa, "single node or not reported")
    irq = ctx.read(f"{base}/irq")
    if irq not in (None, "0"):
        n.row("IRQ", irq)
    msi = ctx.ls(f"{base}/msi_irqs")
    if msi:
        n.row("MSI / MSI-X vectors", len(msi))
    ps = ctx.read(f"{base}/power_state")
    rt = ctx.read(f"{base}/power/runtime_status")
    n.opt("Power state", ps and f"{ps}" + (f" (runtime: {rt})" if rt else ""), "not reported")
    d3 = ctx.read(f"{base}/d3cold_allowed")
    if d3 is not None:
        n.row("D3cold allowed", "yes" if d3 == "1" else "no")
    rm = ctx.read(f"{base}/reset_method")
    n.opt("Reset methods", rm, "no reset method reported")
    if ctx.exists(f"{base}/sriov_totalvfs"):
        n.row("SR-IOV", f"{ctx.read(f'{base}/sriov_numvfs') or '0'} of {ctx.read(f'{base}/sriov_totalvfs')} virtual functions")
    # AER
    for kind in ("correctable", "nonfatal", "fatal"):
        t = ctx.read(f"{base}/aer_dev_{kind}")
        if t:
            tot = next((int(l.split()[-1]) for l in t.splitlines() if l.startswith("TOTAL_ERR") and l.split()[-1].isdigit()), None)
            bad = {l.split()[0]: l.split()[-1] for l in t.splitlines() if l.split()[-1:] and l.split()[-1].isdigit()
                   and int(l.split()[-1]) and not l.startswith("TOTAL_")}
            n.row(f"AER {kind} errors", f"{tot if tot is not None else '?'}" + (f"  ({', '.join(f'{k} {v}' for k, v in bad.items())})" if bad else ""),
                  level=("bad" if kind != "correctable" else "warn") if tot else "")
    # BARs
    bl = bars(ctx, bdf)
    for b in bl:
        kind = "ROM" if b["rom"] else f"BAR{b['n']}"
        what = "I/O" if b["io"] else ("64-bit " if b["is64"] else "32-bit ") + ("prefetchable " if b["prefetch"] else "") + "memory"
        n.row(kind, f"{human_bytes(b['size'])}, {what}, at 0x{b['start']:x}" + ("  (above 4 GiB)" if b["above4g"] else ""))
    # config space
    cfg = ctx.read_bytes(f"{base}/config", 4096)
    if cfg and len(cfg) <= 64:
        n.row("Capabilities", na("config space is readable only to root past the first 64 bytes"))
    elif cfg and len(cfg) > 64:
        pc = parse_config(cfg)
        if pc["pcie"]:
            p = pc["pcie"]
            n.row("PCIe port type", p["type"])
            n.row("ASPM", f"supported: {p['aspm_support']}; enabled: {p['aspm_enabled']}")
            n.row("Max payload / read request", f"{p['mps']} B / {p['mrrs']} B")
        n.row("Capabilities", ", ".join(pc["caps"]) or "none")
        if pc["full"]:
            n.row("Extended capabilities", ", ".join(pc["ext"]) or "none")
        else:
            n.row("Extended capabilities", na("config space is readable only to root past the first 64 bytes"))
    else:
        n.row("Capabilities", na("config space not readable"))
    return n


def collect(ctx: Ctx) -> Node:
    devs = scan(ctx)
    db = idmod.load(ctx)
    root = Node("pci", "PCI tree")
    if not devs:
        root.row("PCI", na("no /sys/bus/pci/devices (no PCI bus on this machine, or sysfs not mounted)"))
        return root
    root.note = ("The topology as the kernel enumerated it. Links are judged against what both ends can do. "
                 "GPUs lower their link when idle, and cards with an internal PCIe switch (RDNA) show that "
                 "internal link on the endpoint: the slot link is on the bridge above the card's own bridges.")
    if not db.loaded:
        root.row("Names", "pci.ids not found: showing numeric ids (install hwdata or pciids)", level="warn")
    nodes = {b: _dev_node(ctx, devs, d, db) for b, d in devs.items()}
    roots: dict[str, Node] = {}
    for b in sorted(devs):
        d = devs[b]
        par = d["parent"]
        if par and par in nodes:
            nodes[par].add(nodes[b])
        else:
            rn = roots.get(d["root"]) or roots.setdefault(d["root"], Node(f"pci/{d['root']}", f"Root complex {d['root']}"))
            rn.add(nodes[b])
    for rn in roots.values():
        root.add(rn)
    low = [b for b, d in devs.items() if _judge_link(devs, d)[0]]
    root.row("Devices", len(devs))
    root.row("Links below maximum", ", ".join(low) if low else "none",
             level="warn" if low else "")
    return root
