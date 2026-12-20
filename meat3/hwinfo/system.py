"""System and firmware: kernel and boot (command line, clock source, EFI boot entries), loaded modules, interrupts by
device, every hwmon chip with all its channels, thermal zones, power supplies, RTC and watchdogs, the ACPI table
list, the platform profile and (if fwupd is installed) the firmware devices.

Never touches I2C/SMBus: the hwmon entries are the kernel drivers' own. Identifiers in the kernel command line
(UUIDs, labels, LUKS and device-mapper names, host names) and in the EFI boot entries are hidden by default."""
from __future__ import annotations

import json
import os
import re
import time
from typing import Optional

from .util import Ctx, Node, human_bytes, na

SENS_KEYS = {"root", "resume", "resume_offset", "cryptdevice", "cryptroot", "cryptkey", "rd.luks.uuid", "rd.luks.name", "rd.luks.options",
             "rd.luks.key", "luks.uuid", "luks.name", "luks.key", "rd.lvm.lv", "rd.md.uuid", "systemd.hostname", "hostname",
             "rd.live.image", "root_uuid", "systemd.machine_id", "rd.znet", "nfsroot", "ip"}
UUID_RE = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}|(?:part)?(?:uuid|label)=", re.I)


def cmdline_tokens(text: str) -> list[tuple[str, bool]]:
    """(token, is_identifier). Values naming a device by UUID/label, LUKS and mapper names and host names are hidden."""
    out = []
    for tok in re.findall(r'(?:[^\s"]|"[^"]*")+', text or ""):
        key = tok.split("=", 1)[0].lower()
        out.append((tok, key in SENS_KEYS or bool(UUID_RE.search(tok)) or "/dev/mapper/" in tok))
    return out


def efi_entries(ctx: Ctx) -> list[dict]:
    guid = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
    base = "/sys/firmware/efi/efivars"
    out = []
    cur = ctx.read_bytes(f"{base}/BootCurrent-{guid}", 64)
    order = ctx.read_bytes(f"{base}/BootOrder-{guid}", 4096)
    cur_n = int.from_bytes(cur[4:6], "little") if cur and len(cur) >= 6 else None
    order_l = [int.from_bytes(order[i:i + 2], "little") for i in range(4, len(order) - 1, 2)] if order else []
    for f in ctx.ls(base):
        m = re.fullmatch(rf"Boot([0-9A-F]{{4}})-{guid}", f)
        if not m:
            continue
        b = ctx.read_bytes(f"{base}/{f}", 4096) or b""
        if len(b) < 10:
            continue
        attrs = int.from_bytes(b[4:8], "little")
        desc = b[10:]
        end = next((i for i in range(0, len(desc) - 1, 2) if desc[i:i + 2] == b"\0\0"), len(desc))
        n = int(m.group(1), 16)
        out.append({"num": m.group(1), "desc": desc[:end].decode("utf-16-le", "replace"), "active": bool(attrs & 1),
                    "current": n == cur_n, "order": order_l.index(n) if n in order_l else None})
    return sorted(out, key=lambda e: (e["order"] is None, e["order"] or 0, e["num"]))


def _hwmon_chip(ctx: Ctx, base: str, name: str, node: Node) -> None:
    scale = {"temp": (1000.0, "°C", 1), "fan": (1.0, "RPM", 0), "in": (1000.0, "V", 3), "curr": (1000.0, "A", 3), "power": (1e6, "W", 2),
             "freq": (1e6, "MHz", 0), "humidity": (1000.0, "%", 1)}
    files = ctx.ls(base)
    chans = sorted({re.match(r"([a-z]+)(\d+)_", f).groups() for f in files if re.match(r"(temp|fan|in|curr|power|freq|humidity)\d+_(input|average)$", f)},
                   key=lambda t: (list(scale).index(t[0]), int(t[1])))
    for kind, idx in chans:
        sc, unit, dec = scale[kind]
        v = ctx.int(f"{base}/{kind}{idx}_input")
        if v is None:
            v = ctx.int(f"{base}/{kind}{idx}_average")
        label = ctx.read(f"{base}/{kind}{idx}_label") or f"{kind}{idx}"
        txt = na("no reading") if v is None else f"{v / sc:.{dec}f} {unit}"
        extra = []
        for suf, nm in (("min", "min"), ("max", "max"), ("crit", "critical"), ("cap", "cap")):
            x = ctx.int(f"{base}/{kind}{idx}_{suf}")
            if x is not None and abs(x) < 1e12:
                extra.append(f"{nm} {x / sc:.{dec}f}")
        if extra:
            txt += "   (" + ", ".join(extra) + ")"
        if ctx.read(f"{base}/{kind}{idx}_alarm") == "1" or ctx.read(f"{base}/{kind}{idx}_fault") == "1":
            node.row(label, txt + "  ALARM", level="bad")
        else:
            node.row(label, txt)
    for p in [f for f in files if re.fullmatch(r"pwm\d+", f)]:
        v = ctx.int(f"{base}/{p}")
        node.row(f"{p} (fan duty)", na("no reading") if v is None else f"{v * 100 / 255:.0f} %  (raw {v}/255)")


def collect_system(ctx: Ctx) -> Node:
    root = Node("system", "System and firmware")
    # ---- kernel and boot
    k = root.child("kernel", "Kernel and boot")
    k.opt("Kernel release", ctx.read("/proc/sys/kernel/osrelease"), "not readable")
    k.opt("Kernel build", ctx.read("/proc/sys/kernel/version"), "not readable")
    k.opt("Init (PID 1)", ctx.read("/proc/1/comm"), "not readable")
    tn = ctx.int("/proc/sys/kernel/tainted")
    k.row("Kernel tainted", na("not readable") if tn is None else "no" if tn == 0 else f"yes (flags {tn}: e.g. proprietary or out-of-tree modules)", level="" if not tn else "warn")
    ll = ctx.read("/sys/kernel/security/lockdown")
    k.opt("Lockdown", ll, "securityfs not mounted or not readable")
    k.opt("Clock source", ctx.read("/sys/devices/system/clocksource/clocksource0/current_clocksource"), "not reported")
    k.opt("Clock sources available", ctx.read("/sys/devices/system/clocksource/clocksource0/available_clocksource"), "not reported")
    bt = None
    for l in (ctx.read("/proc/stat") or "").splitlines():
        if l.startswith("btime"):
            bt = int(l.split()[1])
    if bt:
        k.row("Booted at", time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(bt)))
    k.row("Boot mode", "UEFI" if ctx.exists("/sys/firmware/efi") else "legacy BIOS")
    toks = cmdline_tokens(ctx.read("/proc/cmdline") or "")
    c = root.child("cmdline", "Kernel command line")
    if toks:
        for i, (tok, sens) in enumerate(toks):
            c.row(f"parameter {i + 1}", tok, sens=sens)
    else:
        c.row("Command line", na("/proc/cmdline not readable"))
    if ctx.exists("/sys/firmware/efi"):
        e = root.child("efi", "EFI boot entries")
        ents = efi_entries(ctx)
        for en in ents:
            e.row(f"Boot{en['num']}" + (" (current)" if en["current"] else ""), f"{en['desc']}  [{'active' if en['active'] else 'inactive'}]", sens=True)
        if not ents:
            e.row("Entries", na("efivars not readable or no boot entries"))
    # ---- modules
    m = root.child("modules", "Loaded kernel modules")
    lines = [l.split() for l in (ctx.read("/proc/modules") or "").splitlines() if l.strip()]
    if lines:
        m.row("Count", len(lines))
        m.pre = f"{'module':<28}{'size':>10}  used by\n" + "\n".join(f"{l[0]:<28}{l[1]:>10}  {l[2]} {l[3] if len(l) > 3 and l[3] != '-' else ''}".rstrip() for l in sorted(lines, key=lambda x: x[0]))
    else:
        m.row("Modules", na("/proc/modules not readable"))
    # ---- interrupts
    irq = root.child("irq", "Interrupts by device (busiest first)")
    rows = []
    for l in (ctx.read("/proc/interrupts") or "").splitlines()[1:]:
        f = l.split()
        if len(f) < 3:
            continue
        nums = []
        for x in f[1:]:
            if x.isdigit():
                nums.append(int(x))
            else:
                break
        name = " ".join(f[1 + len(nums):])
        if nums and sum(nums):
            rows.append((sum(nums), f[0].rstrip(":"), name))
    if rows:
        rows.sort(reverse=True)
        irq.pre = f"{'count':>14}  {'irq':<6} device\n" + "\n".join(f"{c:>14}  {i:<6} {n}" for c, i, n in rows[:60])
    else:
        irq.row("Interrupts", na("/proc/interrupts not readable"))
    # ---- hwmon
    hw = root.child("hwmon", "Sensor chips (hwmon, the kernel drivers' own readings)")
    chips = [h for h in ctx.ls("/sys/class/hwmon") if h.startswith("hwmon")]
    for h in chips:
        base = f"/sys/class/hwmon/{h}"
        nm = ctx.read(f"{base}/name") or h
        if nm == "drivetemp":
            continue                                  # SATA drive temperatures: the Storage page reads them without waking disks
        dev = os.path.basename(ctx.real(f"{base}/device")) if ctx.exists(f"{base}/device") else ""
        node = hw.child(h, f"{nm}" + (f"  ({dev})" if dev and nm not in ("nvme",) else ""))
        _hwmon_chip(ctx, base, nm, node)
        if not node.rows:
            node.row("Channels", "none readable")
    if not chips:
        hw.row("hwmon", na("no hwmon device"))
    # ---- thermal
    t = root.child("thermal", "Thermal zones and cooling devices")
    for z in [x for x in ctx.ls("/sys/class/thermal") if x.startswith("thermal_zone")]:
        b = f"/sys/class/thermal/{z}"
        v = ctx.int(f"{b}/temp")
        trips = [f"{ctx.read(f'{b}/trip_point_{i}_type')} {ctx.int(f'{b}/trip_point_{i}_temp') // 1000} °C" for i in range(8)
                 if ctx.int(f"{b}/trip_point_{i}_temp") is not None]
        t.row(f"{z}: {ctx.read(f'{b}/type') or '?'}", (na("no reading") if v is None else f"{v / 1000:.1f} °C") + (f"  (trips: {', '.join(trips)})" if trips else "")
              + (f"; policy {ctx.read(f'{b}/policy')}" if ctx.read(f"{b}/policy") else ""))
    for z in [x for x in ctx.ls("/sys/class/thermal") if x.startswith("cooling_device")]:
        b = f"/sys/class/thermal/{z}"
        t.row(f"{z}: {ctx.read(f'{b}/type') or '?'}", f"state {ctx.read(f'{b}/cur_state') or '?'} of {ctx.read(f'{b}/max_state') or '?'}")
    if not t.rows:
        t.row("Thermal", na("no thermal zone"))
    # ---- power
    p = root.child("power", "Power supplies and platform profile")
    sup = ctx.ls("/sys/class/power_supply")
    for s in sup:
        b = f"/sys/class/power_supply/{s}"
        ty = ctx.read(f"{b}/type")
        if ty == "Battery":
            full, design, now = ctx.int(f"{b}/energy_full") or ctx.int(f"{b}/charge_full"), ctx.int(f"{b}/energy_full_design") or ctx.int(f"{b}/charge_full_design"), ctx.read(f"{b}/capacity")
            p.row(f"{s} (battery)", f"{ctx.read(f'{b}/status') or '?'}, {now or '?'} %, health {100 * full // design if full and design else '?'} %, cycles {ctx.read(f'{b}/cycle_count') or '?'}, "
                  f"{ctx.read(f'{b}/manufacturer') or ''} {ctx.read(f'{b}/model_name') or ''}".strip())
            if ctx.read(f"{b}/serial_number"):
                p.row(f"{s}: serial number", ctx.read(f"{b}/serial_number"), sens=True)
        else:
            p.row(f"{s} ({ty or '?'})", "online" if ctx.read(f"{b}/online") == "1" else ctx.read(f"{b}/online") and "offline" or ctx.read(f"{b}/status") or "?")
    if not sup:
        p.row("Power supplies", "none reported (a desktop without a battery or UPS)")
    pp = ctx.read("/sys/firmware/acpi/platform_profile")
    if pp:
        p.row("ACPI platform profile", f"{pp} (choices: {ctx.read('/sys/firmware/acpi/platform_profile_choices') or '?'})")
    # ---- clocks
    r = root.child("rtc", "Real-time clock and watchdogs")
    for x in [y for y in ctx.ls("/sys/class/rtc") if y.startswith("rtc")]:
        b = f"/sys/class/rtc/{x}"
        r.row(x, f"{ctx.read(f'{b}/name') or '?'}: {ctx.read(f'{b}/date') or '?'} {ctx.read(f'{b}/time') or ''} (UTC)" + (", sets the system clock at boot" if ctx.read(f"{b}/hctosys") == "1" else ""))
    for x in [y for y in ctx.ls("/sys/class/watchdog") if y.startswith("watchdog")]:
        b = f"/sys/class/watchdog/{x}"
        r.row(x, f"{ctx.read(f'{b}/identity') or '?'}, timeout {ctx.read(f'{b}/timeout') or '?'} s, state {ctx.read(f'{b}/state') or '?'}")
    if not r.rows:
        r.row("RTC and watchdogs", na("none found"))
    # ---- ACPI
    a = root.child("acpi", "ACPI tables")
    tbl = [x for x in ctx.ls("/sys/firmware/acpi/tables") if re.fullmatch(r"[A-Z0-9]{4}\d*", x)]
    if tbl:
        a.row("Tables", f"{len(tbl)}: " + ", ".join(tbl))
    else:
        a.row("ACPI tables", na("none listed (no ACPI, or not readable)"))
    # ---- fwupd
    fw = root.child("fwupd", "Firmware devices (fwupd)")
    out = ctx.run(["fwupdmgr", "get-devices", "--json", "--no-unreported-check", "--no-metadata-check"], 25) if ctx.tool("fwupdmgr") else None
    devs = None
    try:
        devs = json.loads(out)["Devices"] if out else None
    except (ValueError, KeyError, TypeError):
        devs = None
    if devs:
        for d in devs:
            fw.row(d.get("Name", "?"), f"{d.get('Version', '?')}  ({d.get('Vendor', '?')}; plugin {d.get('Plugin', '?')})"
                   + ("  - update available" if "updatable" in str(d.get("Flags", "")) and d.get("Releases") else ""))
    else:
        fw.row("fwupd", na("fwupdmgr is not installed, or did not answer (nothing is updated by meat³ in any case)"))
    return root
