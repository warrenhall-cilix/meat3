"""GPUs (name, VBIOS, VRAM, driver, bus, power limits, clock tables, firmware, displays attached) and Displays
(EDID). Sources: sysfs (amdgpu files, hwmon), /proc/driver/nvidia, nvidia-smi only if installed, debugfs for the
amdgpu firmware list (root). No GL/Vulkan/VA-API program is started: they initialise the driver; the installed
Vulkan drivers are listed from their manifest files instead."""
from __future__ import annotations

import json
import os
import re
from typing import Optional

from . import edid as edidmod
from . import ids as idmod
from . import pci as pcimod
from .machine import gpu_bar_state
from .util import Ctx, Node, human_bytes, na

THROTTLE = {0x1: "GPU idle", 0x2: "application clocks setting", 0x4: "software power cap", 0x8: "hardware slowdown",
            0x10: "sync boost", 0x20: "software thermal slowdown", 0x40: "hardware thermal slowdown", 0x80: "hardware power brake slowdown"}
SMI_FIELDS = ("pci.bus_id,memory.total,power.limit,power.default_limit,power.min_limit,power.max_limit,clocks.max.sm,"
              "clocks.max.mem,pstate,clocks_throttle_reasons.active,vbios_version,driver_version")


def nvidia_smi(ctx: Ctx) -> dict:
    """bdf (lower case, 0000:01:00.0) -> fields, from one `nvidia-smi --query-gpu` call; {} when not available."""
    def build():
        out = ctx.run(["nvidia-smi", f"--query-gpu={SMI_FIELDS}", "--format=csv,noheader,nounits"], 20) if ctx.tool("nvidia-smi") else None
        res = {}
        for line in (out or "").splitlines():
            f = [x.strip() for x in line.split(",")]
            if len(f) >= 12:
                bdf = f[0].lower()
                bdf = bdf[-12:] if len(bdf) > 12 else bdf
                res[bdf] = dict(zip(SMI_FIELDS.split(","), f))
        return res
    return ctx.once("nvsmi", build)


def throttle_text(v: str) -> str:
    try:
        n = int(v, 16) if v.lower().startswith("0x") else int(v)
    except ValueError:
        return na("not reported")
    on = [t for bit, t in THROTTLE.items() if n & bit and bit != 0x1]
    idle = bool(n & 1)
    return ", ".join(on) if on else ("none (GPU idle)" if idle else "none")


def _vulkan(ctx: Ctx) -> list[str]:
    out = []
    for d in ("/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d", "/usr/local/share/vulkan/icd.d"):
        for f in ctx.ls(d):
            if not f.endswith(".json"):
                continue
            try:
                j = json.loads(ctx.read(f"{d}/{f}") or "{}")["ICD"]
                out.append(f"{f[:-5]}: {os.path.basename(j.get('library_path', '?'))}, Vulkan API {j.get('api_version', '?')}")
            except (ValueError, KeyError, TypeError):
                out.append(f"{f[:-5]}: manifest not readable")
    return out


def _connectors(ctx: Ctx, bdf: str) -> list[str]:
    out = []
    for c in ctx.ls("/sys/class/drm"):
        if not re.fullmatch(r"card\d+-.+", c):
            continue
        if os.path.basename(ctx.real(f"/sys/class/drm/{c}/device")) != bdf:
            continue
        out.append(c.split("-", 1)[1] + (" (connected)" if ctx.read(f"/sys/class/drm/{c}/status") == "connected" else " (empty)"))
    return out


def collect_gpus(ctx: Ctx) -> Node:
    root = Node("gpu", "GPUs")
    devs = pcimod.scan(ctx)
    db = idmod.load(ctx)
    smi = nvidia_smi(ctx)
    gpus = [d for d in devs.values() if d["is_gpu"]]
    if not gpus:
        root.row("GPUs", na("no display controller on the PCI bus"))
    for d in gpus:
        bdf, base = d["bdf"], f"{pcimod.PCI_DIR}/{d['bdf']}"
        nv = ctx.read(f"/proc/driver/nvidia/gpus/{bdf}/information") or ""
        nvf = {k.strip(): v.strip() for k, _, v in (l.partition(":") for l in nv.splitlines())}
        s = smi.get(bdf, {})
        name = nvf.get("Model") or ctx.read(f"{base}/product_name") or idmod.short_name(d["name"])
        n = root.child(bdf, f"{name}  [{bdf}]")
        n.row("Name", name)
        n.row("PCI device", f"{idmod.short_name(d['name'])}  [{d['vid']:04x}:{d['did']:04x}]" if d["vid"] is not None else na("no ids"))
        sub = idmod.vendor_name(db, d["svid"]) if d["svid"] else None
        n.opt("Board maker (subsystem)", sub and f"{sub} [{d['svid']:04x}:{d['sdid']:04x}]", "the card has no subsystem id")
        n.row("Driver in use", d["driver"] or "none bound", level="" if d["driver"] else "warn")
        dv = ctx.read(f"/sys/module/{d['driver']}/version") if d["driver"] else None
        nvv = (ctx.read("/proc/driver/nvidia/version") or "").splitlines()
        n.opt("Driver version", s.get("driver_version") or (nvv[0].split("  ")[1].strip() if nvv and d["driver"] == "nvidia" and "  " in nvv[0] else None) or dv,
              "the kernel module reports no version" if d["driver"] else "no driver bound")
        vb = ctx.read(f"{base}/vbios_version") or nvf.get("Video BIOS") or s.get("vbios_version")
        n.opt("VBIOS", vb, "not reported by the driver")
        # memory
        vram = ctx.int(f"{base}/mem_info_vram_total") or (int(float(s["memory.total"]) * 1024 * 1024) if s.get("memory.total", "").replace(".", "").isdigit() else None)
        n.opt("VRAM size", vram and human_bytes(vram), "not reported (no amdgpu/nvidia data)")
        vv = ctx.read(f"{base}/mem_info_vram_vendor")
        n.opt("VRAM maker", vv and vv.capitalize(), "the driver does not report it")
        n.row("VRAM type", na("the kernel does not report the memory type"))
        vis = ctx.int(f"{base}/mem_info_vis_vram_total")
        if vis:
            n.row("CPU-visible VRAM", human_bytes(vis))
        gtt = ctx.int(f"{base}/mem_info_gtt_total")
        if gtt:
            n.row("GTT (system memory the GPU may use)", human_bytes(gtt))
        st = gpu_bar_state(ctx, d)
        if st["bars"] and st["big"]:
            n.row("Resizable BAR / Above 4G", f"largest BAR {human_bytes(st['big']['size'])}; above 4G {'on' if st['above4g'] else 'off'}")
        # bus
        n.row("Bus", bdf)
        n.row("Link now / maximum", f"{pcimod.fmt_link(d['speed'], d['width'])} / {pcimod.fmt_link(d['max_speed'], d['max_width'])}  (GPUs lower the link when idle)")
        slot = pcimod.slot_of(devs, d)
        if slot and slot["card_bridges"]:
            n.row("Slot link (above the card's own bridges)", f"{pcimod.fmt_link(slot['cur_speed'], slot['cur_width'])} now, up to {pcimod.fmt_link(slot['cap_speed'], slot['cap_width'])}")
        rp = ctx.int(f"{base}/pcie_replay_count")
        if rp is not None:
            n.row("PCIe replay counter", rp, level="warn" if rp else "")
        # power
        hw = next((f"{base}/hwmon/{h}" for h in ctx.ls(f"{base}/hwmon")), None)
        if hw:
            pw = lambda f: (lambda v: None if v is None else f"{v / 1e6:.0f} W")(ctx.int(f"{hw}/{f}"))
            if pw("power1_cap"):
                n.row("Power limit (now / default / min / max)", " / ".join(pw(f) or "?" for f in ("power1_cap", "power1_cap_default", "power1_cap_min", "power1_cap_max")))
        elif s.get("power.limit"):
            n.row("Power limit (now / default / min / max)", " / ".join(f"{s.get(k, '?')} W" for k in ("power.limit", "power.default_limit", "power.min_limit", "power.max_limit")))
        else:
            n.row("Power limits", na("no hwmon power cap, and nvidia-smi is not installed or did not answer"))
        if s.get("clocks.max.sm"):
            n.row("Maximum clocks (core / memory)", f"{s['clocks.max.sm']} MHz / {s['clocks.max.mem']} MHz")
        if s.get("pstate"):
            n.row("Performance state", s["pstate"])
        if s.get("clocks_throttle_reasons.active"):
            n.row("Throttle reasons now", throttle_text(s["clocks_throttle_reasons.active"]))
        busy = ctx.read(f"{base}/gpu_busy_percent")
        if busy:
            n.row("Busy", f"{busy} %")
        for key, lab in (("serial_number", "Serial number"), ("unique_id", "Unique id")):
            v = ctx.read(f"{base}/{key}")
            if v:
                n.row(lab, v, sens=True)
        if nvf.get("GPU UUID"):
            n.row("GPU UUID", nvf["GPU UUID"], sens=True)
        n.row("Displays attached", ", ".join(_connectors(ctx, bdf)) or "none")
        # tables
        tbl = []
        for f in ("pp_dpm_sclk", "pp_dpm_mclk", "pp_dpm_fclk", "pp_dpm_socclk", "pp_dpm_pcie", "pp_od_clk_voltage"):
            t = ctx.read(f"{base}/{f}")
            if t:
                tbl.append(f"{f}\n" + "\n".join("  " + l for l in t.splitlines()))
        if tbl:
            c = n.child("clocks", "Clock tables (amdgpu, * = current)")
            c.pre = "\n".join(tbl)
        # firmware
        idx = None
        for dn in ctx.ls("/sys/kernel/debug/dri"):
            if ctx.read(f"/sys/kernel/debug/dri/{dn}/name") and bdf in (ctx.read(f"/sys/kernel/debug/dri/{dn}/name") or ""):
                idx = dn
        fw = ctx.read(f"/sys/kernel/debug/dri/{idx}/amdgpu_firmware_info") if idx else None
        c = n.child("fw", "Firmware versions")
        if fw:
            c.pre = fw
        else:
            c.row("Firmware", na("amdgpu_firmware_info needs root and a mounted debugfs (AMD cards only)"))
        c = n.child("features", "Engines and codecs")
        c.row("Engines and codecs", na("not listed by the kernel; meat³ does not start vainfo or vulkaninfo (they initialise the driver)"))
    api = root.child("api", "Graphics drivers installed")
    vk = _vulkan(ctx)
    api.row("Vulkan drivers (manifest files)", "; ".join(vk) if vk else na("no Vulkan ICD manifest found"))
    api.row("OpenGL", na("needs a GL context; meat³ does not create one"))
    return root


def _fmt_range(r) -> str:
    return f"{r['vmin']}-{r['vmax']} Hz vertical, {r['hmin']}-{r['hmax']} kHz horizontal, up to {r['pclk_max']} MHz pixel clock"


def collect_displays(ctx: Ctx) -> Node:
    root = Node("displays", "Displays")
    devs = pcimod.scan(ctx)
    found = 0
    for c in ctx.ls("/sys/class/drm"):
        m = re.fullmatch(r"card\d+-(.+)", c)
        if not m:
            continue
        base = f"/sys/class/drm/{c}"
        status = ctx.read(f"{base}/status")
        if status != "connected":
            continue
        found += 1
        bdf = os.path.basename(ctx.real(f"{base}/device"))
        raw = ctx.read_bytes(f"{base}/edid", 1 << 16)
        e = edidmod.parse(raw) if raw else None
        title = f"{m.group(1)}: {e['name'] or e['pnp'] if e else 'no EDID'}"
        n = root.child(c, title)
        n.row("Connector", m.group(1))
        gp = devs.get(bdf)
        n.row("Graphics card", f"{idmod.short_name(gp['name'])} [{bdf}]" if gp else bdf)
        n.opt("Enabled", ctx.read(f"{base}/enabled"), "not reported")
        modes = [l for l in (ctx.read(f"{base}/modes") or "").splitlines() if l]
        if modes:
            n.row("Preferred mode (first listed)", modes[0])
            n.row("Modes the display offers", f"{len(modes)}: " + ", ".join(dict.fromkeys(modes[:24])) + (" …" if len(modes) > 24 else ""))
        if not e:
            n.row("EDID", na("not readable or not valid" if raw else "the connector has no edid file or it is empty"))
            continue
        n.row("Monitor name", e["name"] or na("not in the EDID"))
        n.row("Manufacturer id / product code", f"{e['pnp']} / 0x{e['product']:04x}  (EDID {e['version']})")
        sers = [x for x in (e["serial_text"], str(e["serial_bin"]) if e["serial_bin"] else "") if x]
        n.row("Serial number", ", ".join(sers) if sers else na("none in the EDID"), sens=bool(sers))
        n.row("Made", f"week {e['week']} of {e['year']}")
        if e.get("diag_in"):
            n.row("Size", f"{e['w_cm']} x {e['h_cm']} cm  ({e['diag_in']:.1f} inch diagonal)")
        else:
            n.row("Size", na("not given (projector or undefined)"))
        if e["dtds"]:
            t = e["dtds"][0]
            n.row("Native / preferred timing", f"{t['hactive']}x{t['vactive']} @ {t['hz']:.2f} Hz")
        n.row("Input", f"digital, {e['bits']} bit per colour" if e["digital"] and e.get("bits") else "digital" if e["digital"] else "analogue")
        n.row("Refresh range", _fmt_range(e["range"]) if e["range"] else na("no range-limits descriptor"))
        vrr = []
        if e["freesync"]:
            vrr.append(f"AMD FreeSync block {e['freesync']['min']}-{e['freesync']['max']} Hz")
        if e["hdmi_vrr"]:
            vrr.append(f"HDMI VRR {e['hdmi_vrr']['min']}-{e['hdmi_vrr']['max']} Hz")
        if e["range"] and e["range"]["vmin"] < e["range"]["vmax"] and not vrr:
            vrr.append(f"continuous range {e['range']['vmin']}-{e['range']['vmax']} Hz (EDID range limits; no VRR block)")
        n.row("Adaptive sync (VRR)", "; ".join(vrr) + ". Whether it is switched on is up to the driver and desktop" if vrr else "not advertised in the EDID")
        if e["hdr"]:
            h = e["hdr"]
            n.row("HDR", "supported: " + ", ".join(h["eotf"]) + (f"; peak {h['max_nits']:.0f} cd/m²" if h.get("max_nits") else "") +
                  (f", average {h['avg_nits']:.0f}" if h.get("avg_nits") else "") + (f", black {h['min_nits']:.4f}" if h.get("min_nits") else ""))
        else:
            n.row("HDR", "not advertised in the EDID")
        if e["colorimetry"]:
            n.row("Colour spaces", ", ".join(e["colorimetry"]))
        if e["hdmi_tmds_mhz"]:
            n.row("HDMI maximum TMDS rate", f"{e['hdmi_tmds_mhz']} MHz")
        n.row("Audio over the cable", "yes" if e["audio"] else "no (or no CTA block)")
        if e["dtds"]:
            n.pre = "Detailed timings (EDID)\n" + "\n".join("  " + edidmod.fmt_dtd(t) for t in e["dtds"]) + \
                (f"\n\nCTA video modes (VIC numbers): {', '.join(str(v) for v in e['vics'])}" if e["vics"] else "")
    if not found:
        root.row("Displays", na("no connected display connector in /sys/class/drm"))
    return root
