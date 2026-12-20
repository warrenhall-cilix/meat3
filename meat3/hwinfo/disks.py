"""Storage: every NVMe and SATA disk (model, firmware, capacity, PCIe link, temperatures and limits, health,
wear, data written, power-on time, errors), its block-device settings, partitions with file system and free space,
and the layout on top (LUKS, LVM, RAID, btrfs).

Sources, all read-only: sysfs, /proc/self/mounts, the udev database in /run/udev/data (file system type, label,
uuid: no disk access), the NVMe Get Log Page admin command (SMART/health 02h, firmware slots 03h, error log 01h)
and, for SATA and only if smartctl is installed, `smartctl -n standby` (never wakes a sleeping disk, never runs a
self-test). The Identify command is not sent (only Get Log Page is allowed), so controller limits come from the
kernel's own queue files and power states are not shown.
"""
from __future__ import annotations

import os
import re
from typing import Optional

from ..backends.storage import CRIT_WARN_BITS, parse_nvme_smart
from . import pci as pcimod
from .util import Ctx, Node, human_bytes, human_gb, na

SYS_BLOCK = "/sys/block"


def parse_fw_slots(b: Optional[bytes]) -> Optional[dict]:
    """Firmware slot information log (03h): active slot, slot for the next reset, revision per slot."""
    if not b or len(b) < 64:
        return None
    afi = b[0]
    slots = {}
    for i in range(7):
        rev = b[8 + 8 * i:16 + 8 * i].split(b"\0")[0].decode("ascii", "replace").strip()
        if rev:
            slots[i + 1] = rev
    return {"active": afi & 7, "next": (afi >> 4) & 7, "slots": slots}


def parse_error_header(b: Optional[bytes]) -> Optional[int]:
    """Error count of the newest entry of the error information log (01h)."""
    return int.from_bytes(b[:8], "little") if b and len(b) >= 8 else None


def smart_nodes(n: Node, h: dict, hw: dict) -> None:
    """Rows of the NVMe SMART / health log. `hw` = temperature limits from hwmon (warning/critical, in °C)."""
    cw = h["critical_warning"]
    bits = [nm for i, nm in enumerate(CRIT_WARN_BITS) if cw & (1 << i)]
    n.row("Critical warnings", "none" if not cw else f"0x{cw:02x}: " + ", ".join(bits), level="bad" if cw else "")
    n.row("Temperature (composite)", f"{h['temperature']} °C" if h["temperature"] is not None else na("drive reports none"))
    ts = [t for t in h["temp_sensors"] if t is not None]
    if ts:
        n.row("Temperature sensors", ", ".join(f"{t} °C" for t in ts))
    if hw.get("warn") is not None or hw.get("crit") is not None:
        n.row("Temperature limits", f"warning {hw.get('warn', '?')} °C, critical {hw.get('crit', '?')} °C (from the drive)")
    n.row("Time above warning temperature", f"{h['warning_temp_time']} min", level="warn" if h["warning_temp_time"] else "")
    n.row("Time above critical temperature", f"{h['critical_comp_time']} min", level="bad" if h["critical_comp_time"] else "")
    n.row("Thermal management transitions", f"{h['thm_temp1_trans_count']} / {h['thm_temp2_trans_count']}"
          f" (time {h['thm_temp1_total_time']} s / {h['thm_temp2_total_time']} s)")
    used = h["percentage_used"]
    n.row("Percentage used", f"{used} %  (remaining {max(0, 100 - used)} %)",
          level="bad" if used >= 100 else "warn" if used >= 80 else "")
    sp, th = h["available_spare"], h["available_spare_threshold"]
    n.row("Available spare", f"{sp} % (threshold {th} %)", level="bad" if sp <= th else "warn" if sp < 100 and sp < th + 10 else "")
    for k, label in (("data_units_read", "Data read"), ("data_units_written", "Data written")):
        b = h[k] * 512000
        n.row(label, f"{human_gb(b)}  ({b / 1024 ** 4:.2f} TiB; {h[k]} data units)")
    n.row("Host read / write commands", f"{h['host_reads']} / {h['host_writes']}")
    n.row("Controller busy time", f"{h['controller_busy_time']} min")
    poh = h["power_on_hours"]
    n.row("Power-on hours", f"{poh} h ({poh / 24:.0f} days, {poh / 8766:.1f} years)")
    n.row("Power cycles", h["power_cycles"])
    n.row("Unsafe shutdowns", h["unsafe_shutdowns"], level="warn" if h["unsafe_shutdowns"] > 20 else "")
    n.row("Media and data integrity errors", h["media_errors"], level="bad" if h["media_errors"] else "")
    n.row("Error log entries", h["num_err_log_entries"])


def _hw_limits(ctx: Ctx, cdir: str) -> dict:
    out = {}
    for d in [cdir] + [f"{cdir}/{x}" for x in ctx.ls(cdir) if x.startswith("hwmon")]:
        for sub in [""] + [f"/{y}" for y in ctx.ls(f"{d}/hwmon")]:
            base = d + sub
            if ctx.exists(f"{base}/temp1_input") or ctx.exists(f"{base}/temp1_max"):
                for key, f in (("warn", "temp1_max"), ("crit", "temp1_crit"), ("min", "temp1_min")):
                    v = ctx.int(f"{base}/{f}")
                    if v is not None and -40000 < v < 250000:
                        out[key] = round(v / 1000)
                cur = ctx.int(f"{base}/temp1_input")
                if cur is not None:
                    out["cur"] = round(cur / 1000)
                return out
    return out


def _queue_node(ctx: Ctx, blk: str, parent: Node) -> None:
    q = f"{SYS_BLOCK}/{blk}/queue"
    n = parent.child(f"queue", "Block device and queue")
    sch = ctx.read(f"{q}/scheduler")
    n.opt("I/O scheduler", sch, "no scheduler file")
    n.opt("Rotational", None if ctx.read(f"{q}/rotational") is None else ("yes (hard disk)" if ctx.read(f"{q}/rotational") == "1" else "no (SSD)"), "not reported")
    ls, ps = ctx.read(f"{q}/logical_block_size"), ctx.read(f"{q}/physical_block_size")
    n.opt("Sector size (logical / physical)", ls and f"{ls} / {ps} B", "not reported")
    n.opt("Request queue depth (nr_requests)", ctx.read(f"{q}/nr_requests"), "not reported")
    qd = ctx.read(f"{SYS_BLOCK}/{blk}/device/queue_depth")
    if qd:
        n.row("Device queue depth", qd)
    n.opt("Hardware queues", str(len(ctx.ls(f"{SYS_BLOCK}/{blk}/mq"))) if ctx.exists(f"{SYS_BLOCK}/{blk}/mq") else None, "not a multi-queue device")
    mh, ms = ctx.read(f"{q}/max_hw_sectors_kb"), ctx.read(f"{q}/max_sectors_kb")
    n.opt("Max transfer (hardware / used)", mh and f"{mh} KiB / {ms} KiB", "not reported")
    dm = ctx.int(f"{q}/discard_max_bytes")
    if dm is None:
        n.row("TRIM / discard", na("not reported"))
    else:
        n.row("TRIM / discard", f"supported (max {human_bytes(dm)} per request, granularity {ctx.read(f'{q}/discard_granularity') or '?'} B)" if dm else "not supported by this device or driver")
    wc = ctx.read(f"{q}/write_cache")
    n.opt("Write cache", wc, "not reported")
    n.opt("Read-ahead", ctx.read(f"{q}/read_ahead_kb") and f"{ctx.read(f'{q}/read_ahead_kb')} KiB", "not reported")
    z = ctx.read(f"{q}/zoned")
    if z and z != "none":
        n.row("Zoned", z)
    pm = ctx.read(f"{SYS_BLOCK}/{blk}/device/power/runtime_status")
    if pm:
        n.row("Runtime power state", pm)


def _mounts(ctx: Ctx) -> dict:
    out: dict[str, list] = {}
    for line in (ctx.read("/proc/self/mounts") or "").splitlines():
        f = line.split()
        if len(f) < 4 or not f[0].startswith("/dev/"):
            continue
        dev = f[0].replace("\\040", " ")
        real = ctx.real(dev) if ctx.exists(dev) else dev
        out.setdefault(os.path.basename(real), []).append({"mnt": f[1].replace("\\040", " "), "fs": f[2], "opts": f[3]})
    return out


def _user_path(p: str) -> bool:
    return bool(re.match(r"^/(home|run/media|media|mnt)/[^/]+", p)) or "/Users/" in p


def _udev(ctx: Ctx, blk_dir: str) -> dict:
    mm = ctx.read(f"{blk_dir}/dev")
    out = {}
    if mm:
        for line in (ctx.read(f"/run/udev/data/b{mm}") or "").splitlines():
            if line.startswith("E:") and "=" in line:
                k, _, v = line[2:].partition("=")
                out[k] = v
    return out


def _partitions(ctx: Ctx, blk: str, parent: Node, mounts: dict) -> None:
    rows = []
    for p in ctx.ls(f"{SYS_BLOCK}/{blk}"):
        if not ctx.exists(f"{SYS_BLOCK}/{blk}/{p}/partition"):
            continue
        d = f"{SYS_BLOCK}/{blk}/{p}"
        size = (ctx.int(f"{d}/size") or 0) * 512
        u = _udev(ctx, d)
        n = parent.child(f"part/{p}", f"Partition {p}")
        n.row("Size", f"{human_bytes(size)}  ({human_gb(size)})")
        n.opt("Start", ctx.int(f"{d}/start") and f"sector {ctx.int(f'{d}/start')}", "not reported")
        fs = u.get("ID_FS_TYPE")
        n.row("File system / content", fs or na("unknown (no udev data, or empty)"))
        if u.get("ID_FS_LABEL"):
            n.row("Label", u["ID_FS_LABEL"], sens=True)
        if u.get("ID_FS_UUID"):
            n.row("File system UUID", u["ID_FS_UUID"], sens=True)
        if u.get("ID_PART_ENTRY_UUID"):
            n.row("Partition UUID", u["ID_PART_ENTRY_UUID"], sens=True)
        if u.get("ID_PART_ENTRY_NAME"):
            n.row("Partition name", u["ID_PART_ENTRY_NAME"], sens=True)
        if u.get("ID_PART_ENTRY_TYPE"):
            n.row("Partition type id", u["ID_PART_ENTRY_TYPE"])
        for m in mounts.get(p, []):
            sens = _user_path(m["mnt"])
            n.row("Mounted at", m["mnt"], sens=sens)
            n.row("Mount options", f"{m['fs']}: {m['opts']}")
            sv = ctx.statvfs(ctx.p(m["mnt"]) if ctx.root != "/" else m["mnt"]) if m["fs"] not in ("swap",) else None
            if sv:
                tot, free = sv
                used = tot - free
                n.row("Space", f"{human_bytes(used)} used of {human_bytes(tot)}, {human_bytes(free)} free ({100 * free / tot:.0f} % free)" if tot else "no data",
                      level="warn" if tot and free / tot < 0.1 else "")
        if not mounts.get(p):
            n.row("Mounted", "no")


def _nvme_node(ctx: Ctx, c: str, devs: dict, mounts: dict) -> Node:
    cdir = f"/sys/class/nvme/{c}"
    model = (ctx.read(f"{cdir}/model") or "").strip()
    n = Node(f"storage/{c}", f"NVMe {c[4:]}: {model or c}")
    n.row("Model", model or na("not reported"))
    n.opt("Firmware", ctx.read(f"{cdir}/firmware_rev"), "not reported")
    n.opt("Serial number", ctx.read(f"{cdir}/serial"), "not reported", sens=True)
    n.opt("Transport", ctx.read(f"{cdir}/transport"), "not reported")
    n.opt("State", ctx.read(f"{cdir}/state"), "not reported")
    if ctx.read(f"{cdir}/subsysnqn"):
        n.row("Subsystem NQN", ctx.read(f"{cdir}/subsysnqn"), sens=True)
    n.opt("Queues / depth", ctx.read(f"{cdir}/queue_count") and f"{ctx.read(f'{cdir}/queue_count')} / {ctx.read(f'{cdir}/sqsize') or '?'}", "not reported")
    ents = ctx.ls(cdir)
    blocks = sorted(b for b in ents if re.fullmatch(r"nvme\d+n\d+", b)) or sorted(b for b in ents if re.fullmatch(r"nvme\d+c\d+n\d+", b))
    total = 0
    for b in blocks:
        total += (ctx.int(f"{SYS_BLOCK}/{b}/size") or 0) * 512
    n.row("Capacity", f"{human_gb(total)}  ({human_bytes(total)})" if total else na("no namespace found"))
    bdf = os.path.basename(ctx.real(f"{cdir}/device")) if ctx.exists(f"{cdir}/device") else ""
    d = devs.get(bdf)
    if d:
        lv, why = pcimod._judge_link(devs, d)
        n.row("PCIe device", f"{bdf}")
        n.row("PCIe link now", pcimod.fmt_link(d["speed"], d["width"]) + (f"  - {why}" if why else ""), level=lv)
        n.row("PCIe link maximum", pcimod.fmt_link(d["max_speed"], d["max_width"]))
    else:
        n.row("PCIe link", na("controller is not on PCI (or the PCI scan is missing)"))
    hw = _hw_limits(ctx, cdir)
    if "cur" in hw:
        n.row("Temperature now", f"{hw['cur']} °C")
    # SMART / health
    s = n.child("smart", "SMART / health (NVMe log page 02h)")
    raw = ctx.nvme_log(f"/dev/{c}", 0x02, 512)
    h = parse_nvme_smart(raw) if raw and len(raw) >= 232 else None
    if h:
        smart_nodes(s, h, hw)
    else:
        s.row("Health log", na("the daemon could not read it (not root, or the drive did not answer)"))
        if "cur" in hw:
            s.row("Temperature (hwmon)", f"{hw['cur']} °C")
    fw = parse_fw_slots(ctx.nvme_log(f"/dev/{c}", 0x03, 512))
    if fw:
        s.row("Firmware slots", ", ".join(f"slot {k}{' (active)' if k == fw['active'] else ''}: {v}" for k, v in fw["slots"].items()) or "none listed")
        if fw["next"]:
            s.row("Slot used after the next reset", fw["next"])
    ec = parse_error_header(ctx.nvme_log(f"/dev/{c}", 0x01, 64))
    if ec is not None:
        s.row("Newest error log entry: error count", ec)
    for b in blocks:
        ns = n.child(f"ns/{b}", f"Namespace {b}")
        sz = (ctx.int(f"{SYS_BLOCK}/{b}/size") or 0) * 512
        ns.row("Size", f"{human_gb(sz)}  ({human_bytes(sz)})")
        ns.opt("Namespace id", ctx.read(f"{SYS_BLOCK}/{b}/nsid"), "not reported")
        ns.row("Logical block size", f"{ctx.read(f'{SYS_BLOCK}/{b}/queue/logical_block_size') or '?'} B (the format in use)")
        for key, lab in (("wwid", "WWID"), ("nguid", "NGUID"), ("eui", "EUI-64"), ("uuid", "Namespace UUID")):
            v = ctx.read(f"{SYS_BLOCK}/{b}/{key}")
            if v:
                ns.row(lab, v, sens=True)
        _queue_node(ctx, b, ns)
        _partitions(ctx, b, ns, mounts)
    n.note = "Power states and the full format list need the NVMe Identify command, which meat³ does not send."
    return n


def _sata_node(ctx: Ctx, b: str, mounts: dict) -> Node:
    ddir = f"{SYS_BLOCK}/{b}/device"
    real = ctx.real(ddir)
    usb = "/usb" in real
    vendor = (ctx.read(f"{ddir}/vendor") or "").strip()
    model = (ctx.read(f"{ddir}/model") or "").strip()
    rot = ctx.read(f"{SYS_BLOCK}/{b}/queue/rotational") == "1"
    n = Node(f"storage/{b}", f"{'USB' if usb else 'SATA'} {b}: {model or b}")
    n.row("Model", f"{vendor} {model}".strip() if vendor and vendor.upper() != "ATA" else model or na("not reported"))
    n.opt("Firmware", ctx.read(f"{ddir}/rev"), "not reported")
    n.row("Type", "hard disk (rotating)" if rot else "SSD / flash")
    sz = (ctx.int(f"{SYS_BLOCK}/{b}/size") or 0) * 512
    n.row("Capacity", f"{human_gb(sz)}  ({human_bytes(sz)})" if sz else na("not reported"))
    if usb:
        n.row("Bus", "USB (SMART is not read: USB bridges often mangle it)")
    m = re.search(r"/(ata\d+)/", real)
    if m:
        n.row("ATA port", m.group(1))
        spd = None
        for link in ctx.ls("/sys/class/ata_link"):
            if link == "link" + m.group(1)[3:] or link.startswith("link" + m.group(1)[3:] + "."):
                spd = ctx.read(f"/sys/class/ata_link/{link}/sata_spd")
        n.opt("SATA link speed", spd, "not reported")
    st = ctx.read(f"{ddir}/state")
    if st:
        n.row("SCSI state", st)
    s = n.child("smart", "SMART / health")
    j = None if usb else ctx.smartctl(f"/dev/{b}")
    if j is None:
        s.row("SMART", na("smartctl is not installed, or the disk is asleep (a sleeping disk is not woken), or this is USB"))
    else:
        info = j
        n.opt("Serial number", info.get("serial_number"), "not reported", sens=True)
        wwn = info.get("wwn")
        if wwn:
            n.row("WWN", "{naa}-{oui}-{id}".format(**wwn) if isinstance(wwn, dict) else str(wwn), sens=True)
        if info.get("model_family"):
            n.row("Model family", info["model_family"])
        if info.get("rotation_rate"):
            n.row("Rotation rate", f"{info['rotation_rate']} rpm")
        if info.get("sata_version"):
            n.row("SATA version", (info["sata_version"] or {}).get("string", "?") + (f", link {(info.get('interface_speed') or {}).get('current', {}).get('string', '?')}" if info.get("interface_speed") else ""))
        ok = (j.get("smart_status") or {}).get("passed")
        s.row("SMART overall", na("not reported") if ok is None else ("passed" if ok else "FAILED"), level="" if ok in (None, True) else "bad")
        t = (j.get("temperature") or {}).get("current")
        s.opt("Temperature", None if t is None else f"{t} °C", "not reported")
        s.opt("Power-on hours", (j.get("power_on_time") or {}).get("hours"), "not reported")
        s.opt("Power cycles", j.get("power_cycle_count"), "not reported")
        for a in (j.get("ata_smart_attributes") or {}).get("table", []):
            aid = a.get("id")
            raw = (a.get("raw") or {}).get("value")
            if aid in (5, 187, 188, 196, 197, 198, 199) and raw is not None:
                s.row(f"{a.get('name', aid)} (id {aid})", raw, level="bad" if raw and aid in (5, 197, 198) else "")
            elif aid in (177, 202, 231, 233) and a.get("value") is not None:
                s.row(f"{a.get('name', aid)} (id {aid}, normalised)", f"{a['value']} %", level="warn" if a["value"] < 20 else "")
            elif aid == 241 and raw is not None:
                s.row("Total LBAs written (id 241)", f"{raw}  (about {human_gb(raw * 512)} at 512-byte LBAs)")
            elif aid == 192 and raw is not None:
                s.row("Unsafe shutdowns / retracts (id 192)", raw)
    _queue_node(ctx, b, n)
    _partitions(ctx, b, n, mounts)
    return n


def _layout(ctx: Ctx) -> Node:
    n = Node("storage/layout", "Layout: LUKS, LVM, RAID, btrfs")
    any_ = False
    for d in [x for x in ctx.ls(SYS_BLOCK) if x.startswith("dm-")]:
        any_ = True
        uuid = ctx.read(f"{SYS_BLOCK}/{d}/dm/uuid") or ""
        kind = "LUKS " + (uuid.split("-")[1] if uuid.startswith("CRYPT-") and "-" in uuid[6:] else "") if uuid.startswith("CRYPT-LUKS") else \
            "plain dm-crypt" if uuid.startswith("CRYPT-PLAIN") else "LVM logical volume" if uuid.startswith("LVM-") else \
            "multipath" if uuid.startswith("mpath-") else "device-mapper"
        c = n.child(d, f"{d}: {kind.strip()}")
        c.row("Name", ctx.read(f"{SYS_BLOCK}/{d}/dm/name") or na("not reported"), sens=True)
        c.row("Device-mapper UUID", uuid or na("none"), sens=True)
        c.row("Size", human_bytes((ctx.int(f"{SYS_BLOCK}/{d}/size") or 0) * 512))
        c.row("Built on", ", ".join(ctx.ls(f"{SYS_BLOCK}/{d}/slaves")) or "?")
        sus = ctx.read(f"{SYS_BLOCK}/{d}/dm/suspended")
        if sus == "1":
            c.row("Suspended", "yes", level="warn")
    for d in [x for x in ctx.ls(SYS_BLOCK) if re.fullmatch(r"md\d+", x)]:
        any_ = True
        c = n.child(d, f"{d}: software RAID")
        c.opt("Level", ctx.read(f"{SYS_BLOCK}/{d}/md/level"), "not reported")
        c.opt("Members", ", ".join(ctx.ls(f"{SYS_BLOCK}/{d}/slaves")), "not reported")
        c.opt("State", ctx.read(f"{SYS_BLOCK}/{d}/md/array_state"), "not reported")
        deg = ctx.read(f"{SYS_BLOCK}/{d}/md/degraded")
        if deg:
            c.row("Degraded devices", deg, level="bad" if deg != "0" else "")
        c.opt("Sync action", ctx.read(f"{SYS_BLOCK}/{d}/md/sync_action"), "not reported")
    for u in ctx.ls("/sys/fs/btrfs"):
        if not re.fullmatch(r"[0-9a-f-]{36}", u):
            continue
        any_ = True
        c = n.child(f"btrfs/{u}", "btrfs file system")
        c.row("UUID", u, sens=True)
        c.row("Label", ctx.read(f"/sys/fs/btrfs/{u}/label") or "(none)", sens=True)
        c.row("Devices", ", ".join(ctx.ls(f"/sys/fs/btrfs/{u}/devices")) or "?")
        for k in ("data", "metadata", "system"):
            prof = [x for x in ctx.ls(f"/sys/fs/btrfs/{u}/allocation/{k}") if not x.endswith(("_bytes", "_size")) and ctx.exists(f"/sys/fs/btrfs/{u}/allocation/{k}/{x}") and os.path.isdir(ctx.p(f"/sys/fs/btrfs/{u}/allocation/{k}/{x}"))]
            if prof:
                c.row(f"{k.capitalize()} profile", ", ".join(prof))
    if not any_:
        n.row("Layout", "no LUKS / LVM / RAID / btrfs device found")
    return n


def collect(ctx: Ctx) -> Node:
    root = Node("storage", "Storage")
    devs = pcimod.scan(ctx)
    mounts = _mounts(ctx)
    for c in sorted(ctx.ls("/sys/class/nvme"), key=lambda x: int(re.sub(r"\D", "", x) or 0)):
        if re.fullmatch(r"nvme\d+", c):
            root.add(_nvme_node(ctx, c, devs, mounts))
    for b in ctx.ls(SYS_BLOCK):
        if re.fullmatch(r"sd[a-z]+", b):
            root.add(_sata_node(ctx, b, mounts))
    if not root.children:
        root.row("Disks", na("no NVMe or SATA disk found in /sys"))
    root.add(_layout(ctx))
    root.row("Disks", len([c for c in root.children if c.id != "storage/layout"]))
    if not ctx.is_root:
        root.row("Health logs", na("not running as root: NVMe health needs the daemon"), level="warn")
    return root
