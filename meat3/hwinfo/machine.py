"""The machine itself: Summary, CPU, Memory, Motherboard and BIOS (with Above-4G and Resizable BAR per GPU)."""
from __future__ import annotations

import os
import re
from collections import OrderedDict
from typing import Optional

from . import ids as idmod
from . import pci as pcimod
from . import smbios
from .util import Ctx, Node, human_bytes, human_gb, kv_lines, na

CPU_DIR = "/sys/devices/system/cpu"
NOTABLE_FLAGS = ["sse4_2", "avx", "avx2", "fma", "avx512f", "avx512bw", "avx512vl", "avx512_vnni", "avx512_bf16", "amx_tile",
                 "aes", "vaes", "sha_ni", "pclmulqdq", "rdrand", "rdseed", "bmi2", "adx", "sgx", "sev", "sev_es",
                 "sev_snp", "tme", "vmx", "svm", "hypervisor", "ibpb", "ibrs", "stibp", "ssbd", "smep", "smap", "nx"]


# ------------------------------------------------------------------ DMI / board facts
def dmi_id(ctx: Ctx) -> dict:
    """The world-readable /sys/class/dmi/id strings, then what the SMBIOS table adds (root)."""
    def build():
        g = lambda k: (ctx.read(f"/sys/class/dmi/id/{k}") or "").strip()
        d = {"bios_vendor": g("bios_vendor"), "bios_version": g("bios_version"), "bios_date": g("bios_date"),
             "bios_release": g("bios_release"), "board_vendor": g("board_vendor"), "board_name": g("board_name"),
             "board_version": g("board_version"), "board_serial": g("board_serial"),
             "sys_vendor": g("sys_vendor"), "product_name": g("product_name"), "product_version": g("product_version"),
             "product_serial": g("product_serial"), "product_uuid": g("product_uuid"), "product_sku": g("product_sku"),
             "product_family": g("product_family"), "chassis_vendor": g("chassis_vendor"), "chassis_type": g("chassis_type"),
             "chassis_serial": g("chassis_serial")}
        st, ver, why = smbios.load(ctx)
        d["smbios"], d["smbios_version"], d["smbios_why"] = st, ver, why
        if st:
            for s in smbios.of_type(st, 0)[:1]:
                b = smbios.decode_bios(s)
                d["bios_vendor"] = d["bios_vendor"] or b["vendor"]; d["bios_version"] = d["bios_version"] or b["version"]
                d["bios_date"] = d["bios_date"] or b["date"]; d["rom_kb"] = b["rom_kb"]
            for s in smbios.of_type(st, 1)[:1]:
                y = smbios.decode_system(s)
                d["sys_vendor"] = d["sys_vendor"] or y["manufacturer"]; d["product_name"] = d["product_name"] or y["product"]
                d["product_serial"] = d["product_serial"] or y["serial"]; d["product_uuid"] = d["product_uuid"] or y["uuid"]
                d["product_family"] = d["product_family"] or y["family"]; d["product_sku"] = d["product_sku"] or y["sku"]
            for s in smbios.of_type(st, 2)[:1]:
                b = smbios.decode_board(s)
                d["board_vendor"] = d["board_vendor"] or b["manufacturer"]; d["board_name"] = d["board_name"] or b["product"]
                d["board_version"] = d["board_version"] or b["version"]; d["board_serial"] = d["board_serial"] or b["serial"]
            for s in smbios.of_type(st, 3)[:1]:
                c = smbios.decode_chassis(s)
                d["chassis_name"] = c["type"]; d["chassis_serial"] = d["chassis_serial"] or c["serial"]
        return d
    return ctx.once("dmi", build)


# ------------------------------------------------------------------ CPU
def cpuinfo(ctx: Ctx) -> dict:
    def build():
        text = ctx.read("/proc/cpuinfo") or ""
        blocks = [b for b in text.split("\n\n") if b.strip()]
        first = kv_lines(blocks[0]) if blocks else {}
        return {"first": first, "count": len(blocks), "blocks": [kv_lines(b) for b in blocks]}
    return ctx.once("cpuinfo", build)


def _cpus(ctx: Ctx) -> list[int]:
    return sorted(int(x[3:]) for x in ctx.ls(CPU_DIR) if re.fullmatch(r"cpu\d+", x))


def _cpulist(s: str) -> list[int]:
    out = []
    for part in (s or "").replace("\n", "").split(","):
        if "-" in part:
            a, _, b = part.partition("-")
            if a.isdigit() and b.isdigit():
                out += list(range(int(a), int(b) + 1))
        elif part.strip().isdigit():
            out.append(int(part))
    return out


def _fmt_cpulist(v: list[int]) -> str:
    v = sorted(v)
    out, i = [], 0
    while i < len(v):
        j = i
        while j + 1 < len(v) and v[j + 1] == v[j] + 1:
            j += 1
        out.append(str(v[i]) if i == j else f"{v[i]}-{v[j]}")
        i = j + 1
    return ",".join(out)


def cpu_facts(ctx: Ctx) -> dict:
    """Topology facts from sysfs: packages, cores, threads, cache domains."""
    def build():
        cpus = _cpus(ctx)
        cores: dict[tuple, list[int]] = OrderedDict()
        l3: dict[str, list[int]] = OrderedDict()
        caches: dict[tuple, dict] = {}
        for c in cpus:
            t = f"{CPU_DIR}/cpu{c}/topology"
            key = (ctx.int(f"{t}/physical_package_id") or 0, ctx.int(f"{t}/die_id") or 0, ctx.int(f"{t}/core_id") if ctx.int(f"{t}/core_id") is not None else c)
            cores.setdefault(key, []).append(c)
            for idx in [x for x in ctx.ls(f"{CPU_DIR}/cpu{c}/cache") if x.startswith("index")]:
                cd = f"{CPU_DIR}/cpu{c}/cache/{idx}"
                lvl, typ, size = ctx.read(f"{cd}/level"), ctx.read(f"{cd}/type"), ctx.read(f"{cd}/size")
                shared = ctx.read(f"{cd}/shared_cpu_list") or str(c)
                if lvl and typ:
                    caches.setdefault((int(lvl), typ, shared), {"size": size, "ways": ctx.read(f"{cd}/ways_of_associativity"),
                                                               "line": ctx.read(f"{cd}/coherency_line_size"), "cpus": _cpulist(shared)})
                if lvl == "3":
                    l3.setdefault(shared, _cpulist(shared))
        return {"cpus": cpus, "cores": cores, "l3": l3, "caches": caches}
    return ctx.once("cpufacts", build)


def _size_kb(s: Optional[str]) -> int:
    m = re.match(r"(\d+)\s*([KMG])", s or "")
    return int(m.group(1)) * {"K": 1, "M": 1024, "G": 1024 * 1024}[m.group(2)] if m else 0


def collect_cpu(ctx: Ctx) -> Node:
    root = Node("cpu", "CPU")
    ci, f = cpuinfo(ctx), cpuinfo(ctx)["first"]
    if not f:
        root.row("CPU", na("/proc/cpuinfo not readable"))
        return root
    facts = cpu_facts(ctx)
    n = root.child("main", "Processor")
    model = f.get("model name") or f.get("Model") or f.get("cpu model") or f.get("Hardware") or ""
    n.opt("Model", model, "not reported")
    n.opt("Vendor", f.get("vendor_id"), "not reported")
    fam, mod, step = f.get("cpu family"), f.get("model"), f.get("stepping")
    if fam and mod:
        n.row("Family / model / stepping", f"{fam} / {mod} / {step}   (hex {int(fam):X} / {int(mod):X} / {step})" if fam.isdigit() and mod.isdigit() else f"{fam} / {mod} / {step}")
    n.opt("Microcode revision", f.get("microcode"), "not reported by this CPU")
    n.row("Microcode date", na("the kernel reports only the revision, not the date"))
    smt = ctx.read(f"{CPU_DIR}/smt/active")
    cores, cpus = facts["cores"], facts["cpus"]
    pk = {k[0] for k in cores}
    n.row("Sockets", len(pk) or "?")
    n.row("Cores", len(cores))
    n.row("Threads (logical CPUs)", len(cpus))
    n.row("SMT / hyper-threading", {"1": "on", "0": "off"}.get(smt or "", na("not reported")) +
          (f" (control: {ctx.read(f'{CPU_DIR}/smt/control')})" if ctx.read(f"{CPU_DIR}/smt/control") else ""))
    if facts["l3"]:
        n.row("L3 cache domains (CCX / CCD)", f"{len(facts['l3'])}: " + "; ".join(
            f"{_fmt_cpulist(v)}" for v in facts["l3"].values()))
    on, off = ctx.read(f"{CPU_DIR}/online"), ctx.read(f"{CPU_DIR}/offline")
    if off:
        n.row("Offline CPUs", off)
    n.opt("Address sizes", f.get("address sizes"), "not reported")
    n.opt("BogoMIPS", f.get("bogomips"), "not reported")
    vm = [x for x in ("vmx", "svm") if x in (f.get("flags", "").split())]
    hv = "hypervisor" in f.get("flags", "").split()
    n.row("Virtualisation", (f"hardware support ({vm[0]})" if vm else "no vmx/svm flag (off in firmware, or not exposed)") +
          ("; running inside a hypervisor" if hv else "; bare metal") + ("; /dev/kvm present" if ctx.exists("/dev/kvm") else ""))
    iommu = ctx.ls("/sys/class/iommu")
    n.row("IOMMU", ", ".join(iommu) if iommu else "none active (off in firmware or kernel)")
    # caches
    c = root.child("cache", "Caches")
    inst: dict[tuple, list] = {}
    for (lvl, typ, shared), v in facts["caches"].items():
        inst.setdefault((lvl, typ), []).append(v)
    for (lvl, typ), vs in sorted(inst.items()):
        sz = _size_kb(vs[0]["size"])
        total = sum(_size_kb(v["size"]) for v in vs)
        sharing = len(vs[0]["cpus"])
        c.row(f"L{lvl} {typ}", f"{vs[0]['size']} x {len(vs)} = {human_bytes(total * 1024)}  (shared by {sharing} logical CPU{'s' if sharing > 1 else ''}"
              + (f", {vs[0]['ways']}-way" if vs[0]["ways"] else "") + (f", {vs[0]['line']} B line" if vs[0]["line"] else "") + ")")
    if not inst:
        c.row("Caches", na("no cache information in sysfs"))
    # frequency / power
    p = root.child("power", "Frequency, governor and C-states")
    cf = f"{CPU_DIR}/cpu0/cpufreq"
    p.opt("Driver", ctx.read(f"{cf}/scaling_driver"), "no cpufreq driver")
    p.opt("Governor", ctx.read(f"{cf}/scaling_governor"), "no cpufreq driver")
    p.opt("Available governors", ctx.read(f"{cf}/scaling_available_governors"), "not reported")
    epp = ctx.read(f"{cf}/energy_performance_preference")
    if epp:
        p.row("Energy performance preference (EPP)", epp)
    mx, mn = ctx.int(f"{cf}/cpuinfo_max_freq"), ctx.int(f"{cf}/cpuinfo_min_freq")
    p.row("Frequency range (hardware)", f"{(mn or 0) / 1000:.0f} - {(mx or 0) / 1000:.0f} MHz" if mx else na("not reported"))
    smx, smn = ctx.int(f"{cf}/scaling_max_freq"), ctx.int(f"{cf}/scaling_min_freq")
    if smx:
        p.row("Frequency limits set", f"{(smn or 0) / 1000:.0f} - {smx / 1000:.0f} MHz")
    boost = ctx.read(f"{CPU_DIR}/cpufreq/boost")
    if boost is not None:
        p.row("Boost", "on" if boost == "1" else "off")
    ps = ctx.read(f"{CPU_DIR}/amd_pstate/status")
    if ps:
        p.row("amd-pstate status", ps)
        pr = ctx.read(f"{CPU_DIR}/amd_pstate/prefcore")
        if pr:
            p.row("Preferred core (prefcore)", pr)
    for st in [x for x in ctx.ls(f"{CPU_DIR}/cpu0/cpuidle") if x.startswith("state")]:
        d = f"{CPU_DIR}/cpu0/cpuidle/{st}"
        dis = ctx.read(f"{d}/disable")
        p.row(f"C-state {st[5:]}: {ctx.read(f'{d}/name') or '?'}",
              f"{ctx.read(f'{d}/desc') or ''}; exit latency {ctx.read(f'{d}/latency') or '?'} µs, target residency {ctx.read(f'{d}/residency') or '?'} µs"
              + ("; disabled" if dis == "1" else ""))
    # per core ranking
    rows, any_rank = [], False
    for key, th in cores.items():
        c0 = th[0]
        cfd = f"{CPU_DIR}/cpu{c0}/cpufreq"
        rank = ctx.int(f"{cfd}/amd_pstate_prefcore_ranking")
        hp = ctx.int(f"{cfd}/amd_pstate_highest_perf") or ctx.int(f"{CPU_DIR}/cpu{c0}/acpi_cppc/highest_perf")
        mf = ctx.int(f"{cfd}/cpuinfo_max_freq")
        any_rank |= rank is not None
        rows.append((key, th, mf, hp, rank))
    if rows and any(r[2] or r[3] or r[4] for r in rows):
        lines = [f"{'core':>5} {'threads':<12} {'max MHz':>8} {'highest perf':>13} {'preferred-core rank':>20}"]
        for key, th, mf, hp, rank in rows:
            lines.append(f"{key[2]:>5} {_fmt_cpulist(th):<12} {'' if mf is None else mf // 1000:>8} {'' if hp is None else hp:>13} {'' if rank is None else rank:>20}")
        p.pre = "\n".join(lines)
        if not any_rank:
            p.row("Preferred-core ranking", na("this CPU or driver does not expose one"))
    # topology drawing
    t = root.child("topo", "Topology")
    lines = []
    for pk_id in sorted(pk):
        lines.append(f"Package {pk_id}")
        by_l3 = facts["l3"] or {"all": [c for k, th in cores.items() if k[0] == pk_id for c in th]}
        for lab, members in by_l3.items():
            lines.append(f"  L3 domain (CPUs {_fmt_cpulist(members)})")
            ms = set(members)
            for key, th in cores.items():
                if key[0] == pk_id and set(th) & ms:
                    lines.append(f"    core {key[2]:<3} " + "  ".join(f"cpu{x}" for x in th))
    t.pre = "\n".join(lines)
    # features and mitigations
    flags = f.get("flags", f.get("Features", "")).split()
    ft = root.child("flags", "Feature flags")
    ft.row("Notable", ", ".join(x for x in NOTABLE_FLAGS if x in flags) or "none of the listed")
    ft.row("Count", len(flags))
    ft.pre = _wrap(" ".join(sorted(flags)), 100)
    mt = root.child("mitigations", "Security mitigations")
    vd = "/sys/devices/system/cpu/vulnerabilities"
    names = ctx.ls(vd)
    for nm in names:
        v = ctx.read(f"{vd}/{nm}") or ""
        mt.row(nm, v, level="bad" if v.startswith("Vulnerable") else "")
    if not names:
        mt.row("Vulnerabilities", na("kernel does not list them"))
    bugs = f.get("bugs")
    if bugs:
        mt.row("CPU bug flags", bugs)
    return root


def _wrap(s: str, w: int) -> str:
    out, line = [], ""
    for word in s.split():
        if len(line) + len(word) + 1 > w:
            out.append(line)
            line = word
        else:
            line = f"{line} {word}".strip()
    return "\n".join(out + ([line] if line else []))


# ------------------------------------------------------------------ memory
def memory_modules(ctx: Ctx) -> Optional[list[dict]]:
    st, _, _ = smbios.load(ctx)
    return [smbios.decode_memory(s) for s in smbios.of_type(st, 17)] if st else None


def _channel(loc: str, bank: str) -> Optional[str]:
    for t in (loc, bank):
        m = re.search(r"(?:channel|chan|ch)[\s_-]*([A-Z0-9])", t, re.I) or re.search(r"DIMM[\s_-]*([A-H])\d", t, re.I)
        if m:
            return m.group(1).upper()
    return None


def collect_memory(ctx: Ctx) -> Node:
    root = Node("memory", "Memory")
    mi = {k: v.strip() for k, v in (l.split(":", 1) for l in (ctx.read("/proc/meminfo") or "").splitlines() if ":" in l)}
    kb = lambda k: int(mi[k].split()[0]) * 1024 if k in mi and mi[k].split()[0].isdigit() else None
    t = root.child("total", "Totals")
    t.row("Installed (usable by the OS)", human_bytes(kb("MemTotal")) if kb("MemTotal") else na("/proc/meminfo not readable"))
    if kb("MemAvailable") is not None:
        t.row("Available now", human_bytes(kb("MemAvailable")))
    for k, lab in (("SwapTotal", "Swap total"), ("Hugepagesize", "Huge page size")):
        if kb(k) is not None:
            t.row(lab, human_bytes(kb(k)))
    if "HugePages_Total" in mi:
        t.row("Huge pages (total / free / reserved)", f"{mi['HugePages_Total']} / {mi.get('HugePages_Free', '?')} / {mi.get('HugePages_Rsvd', '?')}")
    if "AnonHugePages" in mi:
        t.row("Transparent huge pages in use", human_bytes(kb("AnonHugePages")))
    thp = ctx.read("/sys/kernel/mm/transparent_hugepage/enabled")
    if thp:
        t.row("Transparent huge pages mode", thp)
    # modules
    st, ver, why = smbios.load(ctx)
    d = dmi_id(ctx)
    mods = [smbios.decode_memory(s) for s in smbios.of_type(st, 17)] if st else None
    arr = [smbios.decode_array(s) for s in smbios.of_type(st, 16)] if st else []
    if mods is None:
        m = root.child("slots", "Memory slots")
        m.row("Modules", na(f"SMBIOS table: {why}"), level="warn")
        m.note = "The run-as-root daemon reads /sys/firmware/dmi/tables/DMI; run `sudo python3 -m meat3.hwinfo memory` to try without it."
    else:
        pop = [x for x in mods if x["size_mib"]]
        a = root.child("array", "Memory array")
        if arr:
            a.row("Error correction", arr[0]["ecc"])
            if arr[0]["max_gib"] is not None:
                a.row("Maximum capacity", f"{arr[0]['max_gib']:g} GiB")
        a.row("Slots", f"{len(mods)} ({len(pop)} populated, {len(mods) - len(pop)} empty)")
        chans = {_channel(x["locator"], x["bank"]) for x in pop} - {None}
        a.row("Channels in use", f"{len(chans)} (from the slot names)" if chans else na("slot names do not name a channel"))
        if pop:
            tot = sum(x["size_mib"] for x in pop)
            a.row("Installed (SMBIOS)", human_bytes(tot * 1024 * 1024))
            ecc = any(x["total_width"] and x["data_width"] and x["total_width"] > x["data_width"] for x in pop)
            a.row("Module width", "total width exceeds data width: ECC modules" if ecc else "no extra ECC bits on the module bus")
        for i, x in enumerate(mods):
            name = x["locator"] or f"slot {i}"
            if not x["size_mib"]:
                c = root.child(f"slot{i}", f"{name}: empty" + (f" ({x['bank']})" if x["bank"] else ""))
                c.row("Slot", name + (f" / {x['bank']}" if x["bank"] else ""))
                c.row("State", "no module installed")
                continue
            c = root.child(f"slot{i}", f"{name}: {human_bytes(x['size_mib'] * 1024 * 1024)} {x['type']}" + (f" {x['manufacturer']}" if x["manufacturer"] else ""))
            c.row("Slot", name + (f" / {x['bank']}" if x["bank"] else ""))
            c.row("Size", human_bytes(x["size_mib"] * 1024 * 1024))
            c.row("Type / form factor", f"{x['type']} {x['form']}")
            c.opt("Manufacturer", x["manufacturer"], "not in the table")
            c.opt("Part number", x["part"], "not in the table")
            c.opt("Serial number", x["serial"], "not in the table", sens=True)
            c.opt("Rated speed", x["speed"] and f"{x['speed']} MT/s", "not in the table")
            run = x["configured_speed"]
            lv = "warn" if run and x["speed"] and run < x["speed"] else ""
            c.opt("Running speed", run and f"{run} MT/s" + ("  - below the module's rated speed (XMP / EXPO off?)" if lv else ""), "not in the table", level=lv)
            v = lambda mv: f"{mv / 1000:.3f} V" if mv else None
            c.opt("Voltage (min / max / configured)", " / ".join(v(y) or "?" for y in (x["min_mv"], x["max_mv"], x["conf_mv"])) if any((x["min_mv"], x["max_mv"], x["conf_mv"])) else None, "not in the table")
            c.opt("Rank", x["rank"], "not in the table")
            c.opt("Data / total width", x["data_width"] and f"{x['data_width']} / {x['total_width']} bit", "not in the table")
            if x["firmware"]:
                c.row("Firmware", x["firmware"])
    # kernel SPD hub sensors
    spd = []
    for h in ctx.ls("/sys/class/hwmon"):
        if ctx.read(f"/sys/class/hwmon/{h}/name") == "spd5118":
            dev = os.path.basename(ctx.real(f"/sys/class/hwmon/{h}/device"))
            tv = ctx.int(f"/sys/class/hwmon/{h}/temp1_input")
            spd.append(f"{dev}: {tv / 1000:.1f} °C" if tv is not None else f"{dev}: {na('no reading')}")
    s = root.child("spd", "DIMM temperature sensors (kernel spd5118 driver)")
    s.row("Sensors", "; ".join(spd) if spd else na("no spd5118 hwmon device (DDR5 with the driver loaded needed). meat³ never talks to the SPD chips itself"))
    # EDAC
    e = root.child("edac", "ECC error counters (EDAC)")
    mcs = [x for x in ctx.ls("/sys/devices/system/edac/mc") if re.fullmatch(r"mc\d+", x)]
    for mc in mcs:
        b = f"/sys/devices/system/edac/mc/{mc}"
        ce, ue = ctx.int(f"{b}/ce_count"), ctx.int(f"{b}/ue_count")
        e.row(f"{mc} ({ctx.read(f'{b}/mc_name') or '?'})", f"corrected {ce}, uncorrected {ue}" + (f", size {ctx.read(f'{b}/size_mb')} MB" if ctx.read(f"{b}/size_mb") else ""),
              level="bad" if ue else "warn" if ce else "")
    if not mcs:
        e.row("EDAC", na("no memory controller reports ECC errors (no ECC memory, or no EDAC driver)"))
    # NUMA
    nodes = [x for x in ctx.ls("/sys/devices/system/node") if re.fullmatch(r"node\d+", x)]
    nm = root.child("numa", "NUMA")
    for nd in nodes:
        b = f"/sys/devices/system/node/{nd}"
        mt = next((l.split(":")[1].strip() for l in (ctx.read(f"{b}/meminfo") or "").splitlines() if "MemTotal" in l), "")
        nm.row(nd, f"CPUs {ctx.read(f'{b}/cpulist') or '?'}; {mt}; distances {ctx.read(f'{b}/distance') or '?'}")
    if not nodes:
        nm.row("NUMA", na("no node information"))
    # swap and zram
    sw = root.child("swap", "Swap and zram")
    for line in (ctx.read("/proc/swaps") or "").splitlines()[1:]:
        f = line.split()
        if len(f) >= 5:
            sw.row(f[0], f"{f[1]}, {human_bytes(int(f[2]) * 1024)} total, {human_bytes(int(f[3]) * 1024)} used, priority {f[4]}")
    for z in [x for x in ctx.ls("/sys/block") if x.startswith("zram")]:
        b = f"/sys/block/{z}"
        ds = ctx.int(f"{b}/disksize")
        mm = (ctx.read(f"{b}/mm_stat") or "").split()
        sw.row(z, f"{human_bytes(ds)} size, {ctx.read(f'{b}/comp_algorithm') or '?'}" +
               (f", {human_bytes(int(mm[0]))} stored as {human_bytes(int(mm[1]))}" if len(mm) > 1 and mm[0].isdigit() and mm[1].isdigit() else ""))
    if not sw.rows:
        sw.row("Swap", "none active")
    return root


# ------------------------------------------------------------------ board, BIOS, firmware
SB_GUID = "8be4df61-93ca-11d2-aa0d-00e098032b8c"


def _efivar(ctx: Ctx, name: str, guid: str = SB_GUID) -> Optional[bytes]:
    b = ctx.read_bytes(f"/sys/firmware/efi/efivars/{name}-{guid}", 4096)
    return b[4:] if b and len(b) > 4 else None


def secure_boot(ctx: Ctx) -> str:
    if not ctx.exists("/sys/firmware/efi"):
        return "not applicable (legacy BIOS boot)"
    v = _efivar(ctx, "SecureBoot")
    if v is None:
        return na("efivars not readable")
    sm = _efivar(ctx, "SetupMode")
    return ("enabled" if v[0] else "disabled") + (", setup mode (no keys enrolled)" if sm and sm[0] else "")


def gpu_bar_state(ctx: Ctx, d: dict) -> dict:
    """Above-4G decoding and Resizable BAR as the kernel sees a GPU's BARs."""
    bl = [b for b in pcimod.bars(ctx, d["bdf"]) if not b["rom"] and not b["io"]]
    big = max(bl, key=lambda b: b["size"]) if bl else None
    vram = ctx.int(f"{pcimod.PCI_DIR}/{d['bdf']}/mem_info_vram_total")
    rz = [f for f in ctx.ls(f"{pcimod.PCI_DIR}/{d['bdf']}") if re.fullmatch(r"resource\d+_resize", f)]
    maskv = ctx.read(f"{pcimod.PCI_DIR}/{d['bdf']}/{rz[0]}") if rz else None
    maxsz = None
    if maskv:
        try:
            m = int(maskv, 16)
            maxsz = (1 << (m.bit_length() - 1 + 20)) if m else None
        except ValueError:
            pass
    return {"bars": bl, "big": big, "vram": vram, "above4g": any(b["above4g"] for b in bl), "resizable": bool(rz), "max_resize": maxsz}


def collect_board(ctx: Ctx) -> Node:
    root = Node("board", "Motherboard and BIOS")
    d = dmi_id(ctx)
    b = root.child("board", "Motherboard")
    b.opt("Manufacturer", d["board_vendor"], "no DMI data")
    b.opt("Model", d["board_name"], "no DMI data")
    b.opt("Version", d["board_version"], "not reported")
    b.opt("Serial number", d["board_serial"], "not reported (root only)", sens=True)
    devs = pcimod.scan(ctx)
    db = idmod.load(ctx)
    lpc = [x for x in devs.values() if (x["code"] or 0) >> 8 == 0x0601]
    b.row("Chipset (LPC / eSPI bridge)", ", ".join(f"{idmod.short_name(x['name'])} ({x['vendor_name']})" for x in lpc) if lpc else na("no ISA/LPC bridge on the PCI bus"))
    sy = root.child("system", "System")
    sy.opt("Manufacturer", d["sys_vendor"], "no DMI data")
    sy.opt("Product", d["product_name"], "no DMI data")
    sy.opt("Version", d["product_version"], "not reported")
    sy.opt("SKU / family", " / ".join(x for x in (d["product_sku"], d["product_family"]) if x), "not reported")
    sy.opt("Chassis", d.get("chassis_name") or d["chassis_type"], "not reported")
    sy.opt("Serial number", d["product_serial"], "not reported (root only)", sens=True)
    sy.opt("UUID", d["product_uuid"], "not reported (root only)", sens=True)
    sy.opt("Chassis serial", d["chassis_serial"], "not reported (root only)", sens=True)
    bi = root.child("bios", "BIOS / UEFI")
    bi.opt("Vendor", d["bios_vendor"], "no DMI data")
    bi.opt("Version", d["bios_version"], "no DMI data")
    bi.opt("Date", d["bios_date"], "no DMI data")
    bi.opt("Release", d["bios_release"], "not reported")
    if d.get("rom_kb"):
        bi.row("ROM size", f"{d['rom_kb']} KiB")
    bi.row("SMBIOS", f"version {d['smbios_version'] or '?'}" if d["smbios"] else na(d["smbios_why"]))
    efi = ctx.exists("/sys/firmware/efi")
    bi.row("Boot mode", "UEFI" if efi else "legacy BIOS")
    bi.row("Secure Boot", secure_boot(ctx))
    if d["smbios"]:
        for i, s in enumerate(smbios.of_type(d["smbios"], 9)):
            sl = smbios.decode_slot(s)
            bi.row(f"Slot {sl['designation'] or i}", f"{sl['type']} {sl['width']}, {sl['usage']}")
        for s in smbios.of_type(d["smbios"], 4):
            p = smbios.decode_processor(s)
            bi.row(f"Socket {p['socket'] or ''}".strip(), f"{p['version']}  max {p['max_mhz']} MHz, {p['cores']} cores / {p['threads']} threads (SMBIOS)")
    tp = root.child("tpm", "TPM")
    tpms = [x for x in ctx.ls("/sys/class/tpm") if x.startswith("tpm")]
    for x in tpms:
        tb = f"/sys/class/tpm/{x}"
        ver = ctx.read(f"{tb}/tpm_version_major")
        tp.row(x, f"TPM {ver}.0" if ver else na("version not reported") + (f"; {ctx.read(f'{tb}/device/description')}" if ctx.read(f"{tb}/device/description") else ""))
    if not tpms:
        tp.row("TPM", na("none found (off in firmware, or no TPM)"))
    ab = root.child("bars", "Above-4G decoding and Resizable BAR (per GPU)")
    gpus = [x for x in devs.values() if x["is_gpu"]]
    for g in gpus:
        st = gpu_bar_state(ctx, g)
        n = ab.child(g["bdf"], f"{g['bdf']}  {idmod.short_name(g['name'])}")
        if not st["bars"]:
            n.row("BARs", na("no BAR information"))
            continue
        n.row("Above 4G decoding", "on (a BAR sits above 4 GiB)" if st["above4g"] else "off, or the card needs no 64-bit BAR: all BARs are below 4 GiB")
        big = st["big"]
        n.row("Largest BAR", human_bytes(big["size"]) + (" (prefetchable)" if big["prefetch"] else ""))
        if st["vram"]:
            n.row("VRAM", human_bytes(st["vram"]))
        if big["size"] <= 256 << 20 and st["resizable"]:
            state, lv = "capable but not active: the CPU can reach only a 256 MiB window of VRAM", "warn"
        elif st["vram"] and big["size"] >= st["vram"] * 0.95:
            state, lv = f"active: one BAR covers all VRAM ({human_bytes(big['size'])})", ""
        elif big["size"] > 256 << 20:
            state, lv = f"active (BAR of {human_bytes(big['size'])})", ""
        else:
            state, lv = "not active (256 MiB window), or not supported by this card", "warn"
        n.row("Resizable BAR", state, level=lv)
        if st["max_resize"]:
            n.row("Largest size the card supports", human_bytes(st["max_resize"]))
    if not gpus:
        ab.row("GPUs", na("no display controller on the PCI bus"))
    ab.note = "Read from the card's BARs in sysfs: no register access. If the BIOS option is off, the BARs show it."
    return root


# ------------------------------------------------------------------ summary
def os_release(ctx: Ctx) -> dict:
    out = {}
    for line in (ctx.read("/etc/os-release") or ctx.read("/usr/lib/os-release") or "").splitlines():
        if "=" in line:
            k, _, v = line.partition("=")
            out[k] = v.strip('"')
    return out


def collect_summary(ctx: Ctx) -> Node:
    root = Node("summary", "Summary")
    d = dmi_id(ctx)
    ci = cpuinfo(ctx)["first"]
    facts = cpu_facts(ctx)
    n = root
    n.opt("Computer", " ".join(x for x in (d["sys_vendor"], d["product_name"]) if x), "no DMI data")
    n.opt("Motherboard", " ".join(x for x in (d["board_vendor"], d["board_name"]) if x), "no DMI data")
    n.opt("BIOS", " ".join(x for x in (d["bios_vendor"], d["bios_version"]) if x) + (f", {d['bios_date']}" if d["bios_date"] else ""), "no DMI data")
    model = ci.get("model name") or ci.get("Model") or ""
    n.opt("CPU", model and f"{model}  ({len(facts['cores'])} cores, {len(facts['cpus'])} threads)", "/proc/cpuinfo not readable")
    mi = ctx.read("/proc/meminfo") or ""
    mt = re.search(r"MemTotal:\s+(\d+)", mi)
    mods = memory_modules(ctx)
    ms = f"{human_bytes(int(mt.group(1)) * 1024)}" if mt else ""
    if mods:
        pop = [m for m in mods if m["size_mib"]]
        if pop:
            ms += f"  ({len(pop)} of {len(mods)} slots: " + ", ".join(sorted({f'{m['size_mib'] // 1024} GiB {m['type']}-{m['configured_speed'] or m['speed'] or '?'}' for m in pop})) + ")"
    n.opt("Memory", ms, "/proc/meminfo not readable")
    devs = pcimod.scan(ctx)
    gp = [x for x in devs.values() if x["is_gpu"]]
    for i, g in enumerate(gp):
        n.row(f"GPU {i + 1}", f"{idmod.short_name(g['name'])}  [{g['bdf']}, {g['driver'] or 'no driver'}]")
    if not gp:
        n.row("GPU", na("no display controller found"))
    for c in ctx.ls("/sys/class/nvme"):
        if re.fullmatch(r"nvme\d+", c):
            sz = sum((ctx.int(f"/sys/block/{b}/size") or 0) * 512 for b in ctx.ls(f"/sys/class/nvme/{c}") if re.fullmatch(r"nvme\d+n\d+", b))
            n.row(f"Disk {c}", f"{(ctx.read(f'/sys/class/nvme/{c}/model') or '?').strip()}  {human_gb(sz)}  NVMe")
    for b in ctx.ls("/sys/block"):
        if re.fullmatch(r"sd[a-z]+", b):
            n.row(f"Disk {b}", f"{(ctx.read(f'/sys/block/{b}/device/model') or '?').strip()}  {human_gb((ctx.int(f'/sys/block/{b}/size') or 0) * 512)}")
    osr = os_release(ctx)
    n.opt("Operating system", osr.get("PRETTY_NAME") or osr.get("NAME"), "no os-release")
    n.opt("Kernel", ctx.read("/proc/sys/kernel/osrelease"), "not readable")
    n.row("Boot mode", "UEFI" if ctx.exists("/sys/firmware/efi") else "legacy BIOS")
    n.row("Secure Boot", secure_boot(ctx))
    up = ctx.read("/proc/uptime")
    if up:
        s = float(up.split()[0])
        n.row("Uptime", f"{int(s // 86400)} d {int(s % 86400 // 3600)} h {int(s % 3600 // 60)} min")
    n.row("Host name", ctx.read("/etc/hostname") or ctx.read("/proc/sys/kernel/hostname") or na("not readable"), sens=True)
    n.note = ("Identifiers (serial numbers, UUIDs, MAC addresses, host and user names) are hidden unless you switch them on.")
    return root
