"""USB tree, network adapters, audio devices, and input devices / Bluetooth / cameras / radios.

Read-only, from sysfs and /proc. The ethtool queries (driver, firmware version, offloads) are reads; Wi-Fi details
come from `iw` only if it is installed. Identifiers (MAC addresses, SSIDs, BSSIDs, USB serial numbers, Bluetooth
and input unique ids) are flagged for hiding."""
from __future__ import annotations

import os
import re
from typing import Optional

from . import ids as idmod
from . import pci as pcimod
from .util import Ctx, Node, hexint, human_bytes, na


# ------------------------------------------------------------------ USB
USB_CLASS = {0: "per interface", 1: "audio", 2: "communications", 3: "HID", 5: "physical", 6: "image", 7: "printer", 8: "mass storage",
             9: "hub", 10: "CDC data", 11: "smart card", 13: "content security", 14: "video", 0xE0: "wireless controller",
             0xEF: "miscellaneous", 0xFF: "vendor specific"}


def _usb_node(ctx: Ctx, name: str, db: idmod.IdDb) -> Node:
    b = f"/sys/bus/usb/devices/{name}"
    vid, pid = hexint(ctx.read(f"{b}/idVendor")), hexint(ctx.read(f"{b}/idProduct"))
    prod = ctx.read(f"{b}/product") or (db.devices.get((vid, pid)) if db.loaded and vid is not None else None) or "USB device"
    maker = ctx.read(f"{b}/manufacturer") or (idmod.vendor_name(db, vid) if db.loaded else "")
    n = Node(f"usb/{name}", f"{name}  {prod}")
    n.row("Product", prod)
    n.opt("Manufacturer", maker, "not reported")
    n.row("Ids (vendor:product)", f"{vid:04x}:{pid:04x}" if vid is not None and pid is not None else na("no id files"))
    if db.loaded and vid is not None:
        n.row("Names from usb.ids", f"{idmod.vendor_name(db, vid)} / {db.devices.get((vid, pid), 'unknown product')}")
    sp = ctx.read(f"{b}/speed")
    n.opt("Speed", sp and {"1.5": "1.5 Mbit/s (low)", "12": "12 Mbit/s (full)", "480": "480 Mbit/s (USB 2.0)", "5000": "5 Gbit/s (USB 3.0)",
                           "10000": "10 Gbit/s (USB 3.1)", "20000": "20 Gbit/s"}.get(sp, f"{sp} Mbit/s"), "not reported")
    n.opt("USB version", ctx.read(f"{b}/version"), "not reported")
    cl = hexint(ctx.read(f"{b}/bDeviceClass"))
    n.opt("Class", cl is not None and USB_CLASS.get(cl, f"0x{cl:02x}"), "not reported")
    n.opt("Max power", ctx.read(f"{b}/bMaxPower"), "not reported")
    n.opt("Serial number", ctx.read(f"{b}/serial"), "the device has none", sens=True)
    drv = sorted({os.path.basename(ctx.real(f"{b}/{i}/driver")) for i in ctx.ls(b) if i.startswith(name + ":") and ctx.exists(f"{b}/{i}/driver")})
    n.row("Drivers (interfaces)", ", ".join(drv) or "none bound")
    rs = ctx.read(f"{b}/power/runtime_status")
    if rs:
        n.row("Power state", rs)
    return n


def collect_usb(ctx: Ctx) -> Node:
    root = Node("usb", "USB")
    db = idmod.load(ctx, usb=True)
    names = [x for x in ctx.ls("/sys/bus/usb/devices") if re.fullmatch(r"usb\d+|\d+-[\d.]+", x)]
    if not names:
        root.row("USB", na("no USB bus in /sys/bus/usb/devices"))
        return root
    if not db.loaded:
        root.row("Names", "usb.ids not found: product strings from the devices are shown", level="warn")
    nodes = {n: _usb_node(ctx, n, db) for n in names}
    for n in sorted(names, key=lambda x: [int(p) for p in re.findall(r"\d+", x)]):
        if n.startswith("usb"):
            root.add(nodes[n])
        else:
            bus, _, path = n.partition("-")
            parent = f"usb{bus}" if "." not in path else f"{bus}-{path.rsplit('.', 1)[0]}"
            (nodes.get(parent) or root).add(nodes[n])
    root.row("Devices", len([n for n in names if not n.startswith("usb")]))
    return root


# ------------------------------------------------------------------ network
BANDS = [(2400, 2500, "2.4 GHz"), (5150, 5895, "5 GHz"), (5925, 7125, "6 GHz")]


def parse_iw_link(text: str) -> dict:
    out = {"connected": False}
    for line in (text or "").splitlines():
        s = line.strip()
        if s.startswith("Connected to"):
            out["connected"], out["bssid"] = True, s.split()[2]
        elif s.startswith("SSID:"):
            out["ssid"] = s[5:].strip()
        elif s.startswith("freq:"):
            try:
                out["freq"] = int(float(s.split()[1]))
            except (ValueError, IndexError):
                pass
        elif s.startswith("signal:"):
            out["signal"] = s[7:].strip()
        elif s.startswith("tx bitrate:"):
            out["tx"] = s[11:].strip()
        elif s.startswith("rx bitrate:"):
            out["rx"] = s[11:].strip()
    return out


def _net_title(ifn: str) -> str:
    return "enx…" if re.fullmatch(r"enx[0-9a-f]{12}", ifn) else ifn          # such names contain the MAC address


def collect_network(ctx: Ctx) -> Node:
    root = Node("network", "Network adapters")
    devs = pcimod.scan(ctx)
    db = idmod.load(ctx)
    ifs = [i for i in ctx.ls("/sys/class/net")]
    phys, virt = [], []
    for i in ifs:
        (phys if ctx.exists(f"/sys/class/net/{i}/device") else virt).append(i)
    for i in phys:
        b = f"/sys/class/net/{i}"
        wifi = ctx.exists(f"{b}/wireless") or ctx.exists(f"{b}/phy80211")
        bdf = os.path.basename(ctx.real(f"{b}/device"))
        pd = devs.get(bdf)
        title = f"{_net_title(i)}: {idmod.short_name(pd['name']) if pd else (ctx.read(f'{b}/device/uevent') and 'adapter') or 'adapter'}" + ("  (Wi-Fi)" if wifi else "")
        n = root.child(i, title)
        n.row("Interface", i, sens=bool(re.fullmatch(r"enx[0-9a-f]{12}", i)))
        n.row("Type", "Wi-Fi" if wifi else "Ethernet / other wired")
        if pd:
            n.row("Adapter", f"{pd['vendor_name']} {idmod.short_name(pd['name'])}  [{pd['vid']:04x}:{pd['did']:04x}] at {bdf}")
        n.opt("MAC address", ctx.read(f"{b}/address"), "not reported", sens=True)
        st = ctx.read(f"{b}/operstate")
        n.opt("State", st, "not reported", level="" if st in ("up", None) else "")
        n.opt("Carrier (link)", None if ctx.read(f"{b}/carrier") is None else ("yes" if ctx.read(f"{b}/carrier") == "1" else "no"), "interface is down")
        sp, dx = ctx.read(f"{b}/speed"), ctx.read(f"{b}/duplex")
        n.row("Link speed", f"{sp} Mbit/s, {dx} duplex" if sp and sp.lstrip("-").isdigit() and int(sp) > 0 else na("no link, or the driver does not report it"))
        n.opt("MTU", ctx.read(f"{b}/mtu"), "not reported")
        eth = ctx.ethtool(i) or {}
        drv = eth.get("driver") or (os.path.basename(ctx.real(f"{b}/device/driver")) if ctx.exists(f"{b}/device/driver") else "")
        n.opt("Driver", drv and drv + (f" {eth['version']}" if eth.get("version") else ""), "not reported")
        n.opt("Firmware", eth.get("firmware"), "not reported by the driver")
        if eth.get("features_on") is not None:
            n.row("Offloads on", ", ".join(eth["features_on"]) or "none of the common ones", )
        for k, lab in (("rx_bytes", "Received"), ("tx_bytes", "Sent")):
            v = ctx.int(f"{b}/statistics/{k}")
            if v is not None:
                n.row(lab, human_bytes(v))
        errs = sum(ctx.int(f"{b}/statistics/{k}") or 0 for k in ("rx_errors", "tx_errors", "rx_dropped", "tx_dropped"))
        n.row("Errors and drops", errs, level="warn" if errs else "")
        if wifi:
            w = parse_iw_link(ctx.run(["iw", "dev", i, "link"], 8) or "") if ctx.tool("iw") else {}
            if w.get("connected"):
                n.row("Network name (SSID)", w.get("ssid", "?"), sens=True)
                n.row("Access point (BSSID)", w.get("bssid", "?"), sens=True)
                f = w.get("freq")
                n.opt("Band / channel frequency", f and f"{next((nm for lo, hi, nm in BANDS if lo <= f <= hi), '?')} ({f} MHz)", "not reported")
                n.opt("Signal", w.get("signal"), "not reported")
                n.opt("Bit rate (tx / rx)", " / ".join(x for x in (w.get("tx"), w.get("rx")) if x), "not reported")
            elif ctx.tool("iw"):
                n.row("Wi-Fi", "not connected")
            else:
                n.row("Wi-Fi details", na("`iw` is not installed"))
                sig = next((l.split() for l in (ctx.read("/proc/net/wireless") or "").splitlines() if l.strip().startswith(i + ":")), None)
                if sig and len(sig) > 3:
                    n.row("Signal (from /proc/net/wireless)", f"link quality {sig[2].rstrip('.')}, level {sig[3].rstrip('.')} dBm")
    if virt:
        v = root.child("virtual", "Virtual interfaces")
        for i in virt:
            b = f"/sys/class/net/{i}"
            v.row(_net_title(i), f"{ctx.read(f'{b}/operstate') or '?'}, MTU {ctx.read(f'{b}/mtu') or '?'}")
    if not ifs:
        root.row("Network", na("no /sys/class/net"))
    return root


# ------------------------------------------------------------------ audio
def collect_audio(ctx: Ctx) -> Node:
    root = Node("audio", "Audio devices")
    cards = re.findall(r"^\s*(\d+)\s+\[(.*?)\s*\]:\s+(.*?)(?:\n\s+(.*))?$", ctx.read("/proc/asound/cards") or "", re.M)
    devs = pcimod.scan(ctx)
    if not cards:
        root.row("Sound cards", na("no /proc/asound/cards (no ALSA sound card)"))
    for num, cid, drv, long in cards:
        n = root.child(f"card{num}", f"Card {num}: {long.split(' at ')[0].strip() or cid}")
        n.row("Card id", cid)
        n.row("Driver", drv.strip())
        n.opt("Description", long, "not reported")
        dev = ctx.real(f"/sys/class/sound/card{num}/device")
        bdf = os.path.basename(dev)
        if bdf in devs:
            d = devs[bdf]
            n.row("PCI device", f"{d['vendor_name']} {idmod.short_name(d['name'])} at {bdf}")
        elif "/usb" in dev:
            u = dev
            while u != "/" and not os.path.exists(os.path.join(u, "idVendor")):
                u = os.path.dirname(u)
            n.row("USB device", (ctx.read(ctx.rel(u) + "/product") or "USB audio") + f" ({ctx.read(ctx.rel(u) + '/idVendor') or '?'}:{ctx.read(ctx.rel(u) + '/idProduct') or '?'})")
        for cf in [f for f in ctx.ls(f"/proc/asound/card{num}") if f.startswith("codec#")]:
            t = ctx.read(f"/proc/asound/card{num}/{cf}") or ""
            m = re.search(r"^Codec:\s*(.+)$", t, re.M)
            v = re.search(r"^Vendor Id:\s*(\S+)", t, re.M)
            n.row(f"HDA {cf}", (m.group(1) if m else "?") + (f"  (vendor id {v.group(1)})" if v else ""))
        pcm = [l for l in (ctx.read("/proc/asound/pcm") or "").splitlines() if l.startswith(f"{int(num):02d}-")]
        if pcm:
            n.pre = "PCM devices\n" + "\n".join("  " + l for l in pcm)
    return root


# ------------------------------------------------------------------ inputs, Bluetooth, cameras, radios
def parse_input_devices(text: str) -> list[dict]:
    out = []
    for block in (text or "").split("\n\n"):
        d: dict = {}
        for line in block.splitlines():
            if line.startswith("I:"):
                m = re.search(r"Bus=(\w+) Vendor=(\w+) Product=(\w+)", line)
                if m:
                    d["bus"], d["vendor"], d["product"] = m.groups()
            elif line.startswith("N: Name="):
                d["name"] = line.split("=", 1)[1].strip('"')
            elif line.startswith("P: Phys="):
                d["phys"] = line.split("=", 1)[1]
            elif line.startswith("U: Uniq="):
                d["uniq"] = line.split("=", 1)[1]
            elif line.startswith("H: Handlers="):
                d["handlers"] = line.split("=", 1)[1].strip()
        if d.get("name"):
            out.append(d)
    return out


BUS = {"0003": "USB", "0005": "Bluetooth", "0011": "PS/2", "0019": "host (platform)", "0018": "I2C", "0006": "virtual", "001e": "SPI"}


def collect_inputs(ctx: Ctx) -> Node:
    root = Node("inputs", "Input devices, Bluetooth, cameras")
    inp = root.child("input", "Input devices")
    devs = parse_input_devices(ctx.read("/proc/bus/input/devices") or "")
    kind = lambda h: "keyboard" if "kbd" in h and "mouse" not in h and "js" not in h else "pointer" if "mouse" in h else "game controller" if "js" in h else "other"
    for d in devs:
        h = d.get("handlers", "")
        r = f"{BUS.get(d.get('bus', '').lower(), d.get('bus', '?'))} [{d.get('vendor', '?')}:{d.get('product', '?')}], {kind(h)}; handlers: {h}"
        inp.row(d["name"], r)
        if d.get("uniq"):
            inp.row(f"{d['name']}: unique id", d["uniq"], sens=True)
    if not devs:
        inp.row("Input devices", na("/proc/bus/input/devices not readable"))
    bt = root.child("bluetooth", "Bluetooth adapters")
    hci = [x for x in ctx.ls("/sys/class/bluetooth") if re.fullmatch(r"hci\d+", x)]
    for h in hci:
        dev = ctx.real(f"/sys/class/bluetooth/{h}/device")
        u = dev
        while u not in ("/", "") and not os.path.exists(os.path.join(u, "idVendor")):
            u = os.path.dirname(u)
        r = ctx.rel(u)
        bt.row(h, f"{ctx.read(r + '/product') or 'Bluetooth adapter'} ({ctx.read(r + '/idVendor') or '?'}:{ctx.read(r + '/idProduct') or '?'}), "
                  f"driver {os.path.basename(ctx.real(r + '/driver')) if ctx.exists(r + '/driver') else 'btusb via interface'}")
    if not hci:
        bt.row("Bluetooth", na("no adapter in /sys/class/bluetooth"))
    cam = root.child("cameras", "Cameras")
    cams = [v for v in ctx.ls("/sys/class/video4linux") if re.fullmatch(r"video\d+", v) and ctx.read(f"/sys/class/video4linux/{v}/index") == "0"]
    for v in cams:
        cam.row(v, ctx.read(f"/sys/class/video4linux/{v}/name") or "?")
    if not cams:
        cam.row("Cameras", na("no video4linux capture device"))
    rf = root.child("radios", "Radios (rfkill)")
    for r in [x for x in ctx.ls("/sys/class/rfkill") if x.startswith("rfkill")]:
        b = f"/sys/class/rfkill/{r}"
        soft, hard = ctx.read(f"{b}/soft"), ctx.read(f"{b}/hard")
        rf.row(f"{ctx.read(f'{b}/type') or '?'}: {ctx.read(f'{b}/name') or r}", "blocked by software" if soft == "1" else "blocked by hardware switch" if hard == "1" else "on",
               level="warn" if soft == "1" or hard == "1" else "")
    if not rf.rows:
        rf.row("rfkill", na("no radio switches"))
    return root
