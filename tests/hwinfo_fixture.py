"""Builds a made-up PC under a directory, in the shape of /sys, /proc, /etc and /run, for the System page tests.

    python3 tests/hwinfo_fixture.py DIR      (the committed copy is tests/fixtures/hwinfo/pc1)

Everything here is invented: serial numbers, UUIDs and MAC addresses do not belong to any real device. The PC has
a Ryzen-like CPU with two L3 domains, a GPU with an internal PCIe switch (RDNA-style) and a second GPU function
(audio), two NVMe drives (one running below its link maximum), a SATA SSD, four memory slots (two populated),
two monitors' worth of EDID, a USB hub with a keyboard, a wired and a Wi-Fi adapter and a sound card.
"""
from __future__ import annotations

import os
import struct
import sys

SERIALS = {"nvme0": "S7KGNE0X123456A", "dimm": "SN-DIMM-0001-FAKE", "board": "BSN-FAKE-0042", "sys_uuid": "11111111-2222-3333-4444-555555555555",
           "mac": "02:11:22:33:44:55", "fs_uuid": "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee", "label": "HOMEDISK"}

PCI_IDS = """\
# fixture pci.ids
1002  Advanced Micro Devices, Inc. [AMD/ATI]
\t7550  Navi 48 [Radeon RX 9070/9070 XT]
\t\t1da2 e490  Sapphire Pulse RX 9070 XT
\t1478  Navi 10 XL Upstream Port of PCI Express Switch
\t1479  Navi 10 XL Downstream Port of PCI Express Switch
\tab40  Navi 48 HDMI/DP Audio Controller
1022  Advanced Micro Devices, Inc. [AMD]
\t14ab  Family 17h-19h PCIe GPP Bridge
\t790e  FCH LPC Bridge
\t43f4  800 Series Chipset
144d  Samsung Electronics Co Ltd
\ta80c  NVMe SSD Controller S4LV008[Pascal]
\ta80a  NVMe SSD Controller PM9A1/PM9A3/980PRO
8086  Intel Corporation
\t15f3  Ethernet Controller I225-V
C 01  Mass storage controller
\t08  Non-Volatile memory controller
\t\t02  NVM Express
C 03  Display controller
\t00  VGA compatible controller
\t\t00  VGA controller
C 04  Multimedia controller
\t03  Audio device
C 06  Bridge
\t01  ISA bridge
\t04  PCI bridge
\t\t00  Normal decode
"""

USB_IDS = """\
# fixture usb.ids
046d  Logitech, Inc.
\tc34b  G915 Keyboard
1d6b  Linux Foundation
\t0002  2.0 root hub
"""


def put(root, rel, text="", mode="w"):
    p = os.path.join(root, rel.lstrip("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, mode) as f:
        f.write(text if mode == "wb" else (text if text.endswith("\n") or not text else text + "\n"))
    return p


def link(root, rel, target):
    p = os.path.join(root, rel.lstrip("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    if os.path.lexists(p):
        os.remove(p)
    os.symlink(target, p)


# ---------------------------------------------------------------- SMBIOS
def _struct(typ, length, handle, fields, strings=()):
    b = bytearray(length)
    b[0], b[1] = typ, length
    struct.pack_into("<H", b, 2, handle)
    for off, fmt, val in fields:
        struct.pack_into(fmt, b, off, val)
    tail = b"".join(s.encode() + b"\0" for s in strings) + b"\0" if strings else b"\0\0"
    return bytes(b) + tail


def build_smbios() -> bytes:
    t = b""
    t += _struct(0, 0x18, 0, [(4, "B", 1), (5, "B", 2), (8, "B", 3), (9, "B", 0xFF)], ["Fake BIOS Corp", "F12a", "11/05/2026"])
    uuid = bytes.fromhex("11111111222233334444555555555555")
    s1 = bytearray(_struct(1, 0x1B, 1, [(4, "B", 1), (5, "B", 2), (6, "B", 3), (7, "B", 4)], ["Fake Systems", "Meat Box", "1.0", SERIALS["board"]]))
    s1[8:24] = uuid
    t += bytes(s1)
    t += _struct(2, 0x0F, 2, [(4, "B", 1), (5, "B", 2), (6, "B", 3), (7, "B", 4)], ["FakeBoard Inc", "X999 FAKE", "Rev 1.xx", SERIALS["board"]])
    t += _struct(3, 0x16, 3, [(4, "B", 1), (5, "B", 7)], ["Fake Cases"])
    t += _struct(9, 0x11, 9, [(4, "B", 1), (5, "B", 0xA9), (6, "B", 0x0D), (7, "B", 4)], ["PCIEX16_1"])
    t += _struct(16, 0x17, 0x10, [(4, "B", 3), (5, "B", 3), (6, "B", 3), (7, "<I", 0x80000000), (0xD, "<H", 4), (0xF, "<Q", 192 * 1024 ** 3)])
    for i in range(4):
        pop = i in (1, 3)
        loc = f"DIMM_{'AB'[i // 2]}{1 + i % 2}"
        f = [(4, "<H", 0x10), (8, "<H", 64), (0xA, "<H", 64), (0xC, "<H", 0x7FFF if pop else 0), (0x1C, "<I", 32768 if pop else 0), (0xE, "B", 9),
             (0x10, "B", 1), (0x11, "B", 2), (0x12, "B", 0x22), (0x15, "<H", 5600 if pop else 0),
             (0x20, "<H", 4800 if pop else 0), (0x22, "<H", 1100 if pop else 0), (0x24, "<H", 1250 if pop else 0), (0x26, "<H", 1100 if pop else 0),
             (0x1B, "B", 2 if pop else 0)]
        strs = [loc, f"BANK {i}"]
        if pop:
            f += [(0x17, "B", 3), (0x18, "B", 4), (0x1A, "B", 5)]
            strs += ["Fake Memory Co", SERIALS["dimm"], "FM5600-32G-FAKE"]
        t += _struct(17, 0x5C, 0x20 + i, f, strs)
    t += _struct(127, 4, 0xFEFE, [])
    return t


# ---------------------------------------------------------------- PCI
GPU = "0000:00:01.1/0000:01:00.0/0000:02:00.0/0000:03:00.0"
PCI = [
    # path under pci0000:00, vendor, device, class, speed, width, max speed, max width, driver, extra
    ("0000:00:01.1", "0x1022", "0x14ab", "0x060400", "32.0 GT/s PCIe", 16, "32.0 GT/s PCIe", 16, "pcieport", {}),
    ("0000:00:01.1/0000:01:00.0", "0x1002", "0x1478", "0x060400", "32.0 GT/s PCIe", 16, "32.0 GT/s PCIe", 16, "pcieport", {}),
    ("0000:00:01.1/0000:01:00.0/0000:02:00.0", "0x1002", "0x1479", "0x060400", "32.0 GT/s PCIe", 16, "32.0 GT/s PCIe", 16, "pcieport", {}),
    (GPU, "0x1002", "0x7550", "0x030000", "2.5 GT/s PCIe", 16, "32.0 GT/s PCIe", 16, "amdgpu",
     {"mem_info_vram_total": str(16 * 1024 ** 3), "gpu_busy_percent": "0", "vbios_version": "113-FAKE-001", "boot_vga": "1"}),
    ("0000:00:01.1/0000:01:00.0/0000:02:00.0/0000:03:00.1", "0x1002", "0xab40", "0x040300", "2.5 GT/s PCIe", 16, "32.0 GT/s PCIe", 16, "snd_hda_intel", {}),
    ("0000:00:02.1", "0x1022", "0x14ab", "0x060400", "16.0 GT/s PCIe", 4, "32.0 GT/s PCIe", 4, "pcieport", {}),
    ("0000:00:02.1/0000:04:00.0", "0x144d", "0xa80c", "0x010802", "16.0 GT/s PCIe", 4, "16.0 GT/s PCIe", 4, "nvme", {}),
    ("0000:00:02.2", "0x1022", "0x14ab", "0x060400", "8.0 GT/s PCIe", 4, "32.0 GT/s PCIe", 4, "pcieport", {}),
    ("0000:00:02.2/0000:05:00.0", "0x144d", "0xa80a", "0x010802", "8.0 GT/s PCIe", 4, "16.0 GT/s PCIe", 4, "nvme", {}),
    ("0000:00:14.3", "0x1022", "0x790e", "0x060100", "", 0, "", 0, "", {}),
    ("0000:00:02.3", "0x1022", "0x14ab", "0x060400", "2.5 GT/s PCIe", 1, "8.0 GT/s PCIe", 1, "pcieport", {}),
    ("0000:00:02.3/0000:06:00.0", "0x8086", "0x15f3", "0x020000", "2.5 GT/s PCIe", 1, "5.0 GT/s PCIe", 1, "igc", {}),
]


def _cfg(pcie=True) -> bytes:
    """A 4 KiB config space: status says 'capability list', MSI at 0x50, PCIe at 0x70, AER and ReBAR extended."""
    c = bytearray(4096)
    struct.pack_into("<H", c, 6, 0x0010)
    c[0x34] = 0x50
    c[0x50], c[0x51] = 0x05, 0x70                  # MSI -> PCIe
    c[0x70], c[0x71] = 0x10, 0x00
    struct.pack_into("<H", c, 0x72, 0x0002 | (0 << 4))
    struct.pack_into("<H", c, 0x78, (1 << 5) | (2 << 12))          # MPS 256, MRRS 512
    struct.pack_into("<I", c, 0x7C, 3 << 10)                       # ASPM L0s and L1 supported
    struct.pack_into("<H", c, 0x80, 2)                             # L1 enabled
    struct.pack_into("<I", c, 0x100, 0x0001 | (1 << 16) | (0x140 << 20))   # AER, next 0x140
    struct.pack_into("<I", c, 0x140, 0x0015 | (1 << 16))           # Resizable BAR, end
    return bytes(c)


def smart_log(**kw) -> bytes:
    """512-byte NVMe SMART / health log with 128-bit counters (a data-units-read value above 2**64)."""
    b = bytearray(512)
    b[0] = kw.get("crit", 0)
    struct.pack_into("<H", b, 1, kw.get("temp_k", 273 + 41))
    b[3], b[4], b[5] = kw.get("spare", 100), 10, kw.get("used", 3)
    b[32:48] = kw.get("read", 123_456_789).to_bytes(16, "little")
    b[48:64] = kw.get("written", 98_765_432).to_bytes(16, "little")
    b[64:80] = (2_000_000).to_bytes(16, "little")
    b[80:96] = (1_500_000).to_bytes(16, "little")
    b[96:112] = (4321).to_bytes(16, "little")
    b[112:128] = (321).to_bytes(16, "little")
    b[128:144] = kw.get("poh", 8765).to_bytes(16, "little")
    b[144:160] = (12).to_bytes(16, "little")
    b[160:176] = kw.get("media", 0).to_bytes(16, "little")
    b[176:192] = (7).to_bytes(16, "little")
    struct.pack_into("<I", b, 192, 5)
    struct.pack_into("<H", b, 200, 273 + 41)
    struct.pack_into("<H", b, 202, 273 + 47)
    return bytes(b)


def fw_log() -> bytes:
    b = bytearray(512)
    b[0] = 0x01
    b[8:16], b[16:24] = b"4B2QJXD7", b"4B2QJXD8"
    return bytes(b)


def edid(name: bytes = b"FAKE GAMER 27", serial: bytes = b"FAKESER000001", hdr=True) -> bytes:
    """128-byte base block + 128-byte CTA block: 2560x1440 timing, range 48-165 Hz, HDR static metadata."""
    b = bytearray(256)
    b[0:8] = bytes([0, 255, 255, 255, 255, 255, 255, 0])
    mid = ((ord("F") - 64) << 10) | ((ord("K") - 64) << 5) | (ord("E") - 64)
    struct.pack_into(">H", b, 8, mid)
    struct.pack_into("<H", b, 10, 0x1234)
    struct.pack_into("<I", b, 12, 0x01020304)           # binary serial (identifier)
    b[16], b[17], b[18], b[19] = 12, 34, 1, 4           # week 12 of 2024
    b[20] = 0xB5                                         # digital, 10 bit
    b[21], b[22] = 60, 34                                # 60 x 34 cm
    # detailed timing 1: 2560x1440 @ 164.96 (pixel clock 645 MHz)
    d = bytearray(18)
    struct.pack_into("<H", d, 0, 64500)
    hactive, hblank, vactive, vblank = 2560, 80, 1440, 41
    d[2], d[3], d[4] = hactive & 255, hblank & 255, ((hactive >> 8) << 4) | (hblank >> 8)
    d[5], d[6], d[7] = vactive & 255, vblank & 255, ((vactive >> 8) << 4) | (vblank >> 8)
    d[8], d[9], d[10], d[11] = 48, 32, (3 << 4) | 5, 0
    d[12], d[13], d[14] = 597 & 255, 336 & 255, ((597 >> 8) << 4) | (336 >> 8)
    d[17] = 0x1E
    b[54:72] = d
    def text(tag, s):
        x = bytearray(18); x[3] = tag; x[5:18] = (s + b"\n").ljust(13, b" ")[:13]; return x
    b[72:90] = text(0xFC, name)
    rng = bytearray(18); rng[3] = 0xFD; rng[5], rng[6], rng[7], rng[8], rng[9] = 48, 165, 30, 200, 60
    b[90:108] = rng
    b[108:126] = text(0xFF, serial)
    b[126] = 1
    b[127] = (256 - sum(b[:127]) % 256) % 256
    e = b[128:]
    e[0], e[1], e[2], e[3] = 0x02, 3, 4 + 9, 0x80
    blocks = bytes([0x40 | 3]) + bytes([0x00, 0x0C, 0x03]) if False else b""
    pos = 4
    hdrblk = bytes([(7 << 5) | 6, 6, 0x0F, 0x01, 0x78, 0x78, 0x00]) if hdr else b""
    e[pos:pos + len(hdrblk)] = hdrblk
    pos += len(hdrblk)
    vsdb = bytes([(3 << 5) | 7, 0x1A, 0x00, 0x00, 0x01, 0x01, 48, 165])      # AMD vendor specific (FreeSync): OUI 00-00-1A stored LSB first
    e[pos:pos + len(vsdb)] = vsdb
    pos += len(vsdb)
    e[2] = pos
    e[127] = (256 - sum(e[:127]) % 256) % 256
    b[128:] = e
    return bytes(b)


def build(root: str) -> None:
    root = os.path.abspath(root)
    write_replay(root)
    build_misc(root)
    # --- id files
    put(root, "usr/share/hwdata/pci.ids", PCI_IDS)
    put(root, "usr/share/hwdata/usb.ids", USB_IDS)
    # --- DMI
    for k, v in dict(bios_vendor="Fake BIOS Corp", bios_version="F12a", bios_date="11/05/2026", bios_release="12.1", board_vendor="FakeBoard Inc",
                     board_name="X999 FAKE", board_version="Rev 1.xx", sys_vendor="Fake Systems", product_name="Meat Box", chassis_type="3").items():
        put(root, f"sys/class/dmi/id/{k}", v)
    put(root, "sys/firmware/dmi/tables/DMI", build_smbios(), "wb")
    put(root, "sys/firmware/dmi/tables/smbios_entry_point", b"_SM3_" + bytes([0, 24, 3, 6, 0, 1]) + b"\0" * 8, "wb")
    put(root, "sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c", b"\x06\x00\x00\x00\x01", "wb")
    put(root, "sys/firmware/efi/efivars/SetupMode-8be4df61-93ca-11d2-aa0d-00e098032b8c", b"\x06\x00\x00\x00\x00", "wb")
    put(root, "sys/class/tpm/tpm0/tpm_version_major", "2")
    # --- OS
    put(root, "etc/os-release", 'NAME="Fake Linux"\nPRETTY_NAME="Fake Linux 2026"\n')
    put(root, "etc/hostname", "owners-fake-box")
    put(root, "proc/sys/kernel/osrelease", "6.99.1-fake")
    put(root, "proc/uptime", "93784.12 700000.00")
    put(root, "proc/meminfo", "MemTotal:       65536000 kB\nMemAvailable:   50000000 kB\nSwapTotal:      8388604 kB\nHugePages_Total:       0\nHugePages_Free:        0\nHugePages_Rsvd:        0\nHugepagesize:       2048 kB\nAnonHugePages:    204800 kB\n")
    put(root, "proc/swaps", "Filename\tType\tSize\tUsed\tPriority\n/dev/zram0\tpartition\t8388604\t1024\t100\n")
    put(root, "sys/block/zram0/disksize", str(8 * 1024 ** 3))
    put(root, "sys/block/zram0/comp_algorithm", "lzo [zstd] lz4")
    put(root, "sys/block/zram0/mm_stat", "1048576 262144 300000 0 300000 0 0 0")
    put(root, "sys/devices/system/edac/mc/mc0/ce_count", "0"); put(root, "sys/devices/system/edac/mc/mc0/ue_count", "0")
    put(root, "sys/devices/system/edac/mc/mc0/mc_name", "Fake memory controller")
    put(root, "sys/devices/system/node/node0/cpulist", "0-7"); put(root, "sys/devices/system/node/node0/distance", "10")
    put(root, "sys/devices/system/node/node0/meminfo", "Node 0 MemTotal:       65536000 kB\n")
    # --- CPU
    cpu = []
    for i in range(8):
        cpu.append(f"processor\t: {i}\nvendor_id\t: AuthenticAMD\ncpu family\t: 26\nmodel\t\t: 68\nmodel name\t: AMD Fake Ryzen 7 9999X3D 8-Core Processor\n"
                   "stepping\t: 0\nmicrocode\t: 0xb404023\ncpu MHz\t\t: 4700.000\ncache size\t: 1024 KB\n"
                   "flags\t\t: fpu vme sse4_2 avx avx2 avx512f avx512bw aes sha_ni svm hypervisor_not ibpb nx\nbugs\t\t: sysret_ss_attrs spectre_v1 spectre_v2\n"
                   "bogomips\t: 8000.00\naddress sizes\t: 48 bits physical, 48 bits virtual\n")
    put(root, "proc/cpuinfo", "\n".join(cpu))
    for i in range(8):
        d = f"sys/devices/system/cpu/cpu{i}"
        put(root, f"{d}/topology/core_id", str(i % 4)); put(root, f"{d}/topology/physical_package_id", "0"); put(root, f"{d}/topology/die_id", "0")
        l3 = "0-1,4-5" if i % 4 < 2 else "2-3,6-7"
        for idx, (lvl, typ, size, shared) in enumerate([(1, "Data", "32K", f"{i % 4},{i % 4 + 4}"), (1, "Instruction", "32K", f"{i % 4},{i % 4 + 4}"),
                                                         (2, "Unified", "1024K", f"{i % 4},{i % 4 + 4}"), (3, "Unified", "32768K", l3)]):
            put(root, f"{d}/cache/index{idx}/level", str(lvl)); put(root, f"{d}/cache/index{idx}/type", typ)
            put(root, f"{d}/cache/index{idx}/size", size); put(root, f"{d}/cache/index{idx}/shared_cpu_list", shared)
            put(root, f"{d}/cache/index{idx}/ways_of_associativity", "16"); put(root, f"{d}/cache/index{idx}/coherency_line_size", "64")
        put(root, f"{d}/cpufreq/cpuinfo_max_freq", str(5700000 - 100000 * (i % 4))); put(root, f"{d}/cpufreq/cpuinfo_min_freq", "400000")
        put(root, f"{d}/cpufreq/scaling_governor", "powersave"); put(root, f"{d}/cpufreq/scaling_driver", "amd-pstate-epp")
        put(root, f"{d}/cpufreq/energy_performance_preference", "balance_performance")
        put(root, f"{d}/cpufreq/amd_pstate_prefcore_ranking", str(255 - 10 * (i % 4))); put(root, f"{d}/cpufreq/amd_pstate_highest_perf", "255")
    put(root, "sys/devices/system/cpu/smt/active", "1"); put(root, "sys/devices/system/cpu/smt/control", "on")
    put(root, "sys/devices/system/cpu/cpu0/cpuidle/state0/name", "POLL"); put(root, "sys/devices/system/cpu/cpu0/cpuidle/state0/desc", "CPUIDLE CORE POLL IDLE")
    put(root, "sys/devices/system/cpu/cpu0/cpuidle/state0/latency", "0"); put(root, "sys/devices/system/cpu/cpu0/cpuidle/state0/residency", "0")
    put(root, "sys/devices/system/cpu/cpu0/cpuidle/state1/name", "C2"); put(root, "sys/devices/system/cpu/cpu0/cpuidle/state1/desc", "ACPI IOPORT 0x814")
    put(root, "sys/devices/system/cpu/cpu0/cpuidle/state1/latency", "350"); put(root, "sys/devices/system/cpu/cpu0/cpuidle/state1/residency", "700")
    put(root, "sys/devices/system/cpu/amd_pstate/status", "active"); put(root, "sys/devices/system/cpu/amd_pstate/prefcore", "enabled")
    put(root, "sys/devices/system/cpu/vulnerabilities/spectre_v2", "Mitigation: Enhanced / Automatic IBRS; IBPB: conditional")
    put(root, "sys/devices/system/cpu/vulnerabilities/meltdown", "Not affected")
    put(root, "sys/devices/system/cpu/vulnerabilities/srbds", "Vulnerable: made up for the test")
    put(root, "sys/class/iommu/ivhd0/x", "")
    # --- PCI
    base = "sys/devices/pci0000:00"
    for rel, ven, dev, cls, cs, cw, ms, mw, drv, extra in PCI:
        d = f"{base}/{rel}"
        bdf = rel.split("/")[-1]
        put(root, f"{d}/vendor", ven); put(root, f"{d}/device", dev); put(root, f"{d}/class", cls); put(root, f"{d}/revision", "0xc0")
        if cs:
            put(root, f"{d}/current_link_speed", cs); put(root, f"{d}/current_link_width", str(cw))
            put(root, f"{d}/max_link_speed", ms); put(root, f"{d}/max_link_width", str(mw))
        put(root, f"{d}/resource", "0x00000000fcc00000 0x00000000fcc03fff 0x0000000000140204\n" + "\n".join(["0x0 0x0 0x0"] * 6))
        put(root, f"{d}/config", _cfg(), "wb")
        put(root, f"{d}/irq", "0"); put(root, f"{d}/numa_node", "-1"); put(root, f"{d}/power_state", "D0")
        put(root, f"{d}/aer_dev_correctable", "RxErr 0\nBadTLP 0\nTOTAL_ERR_COR 0"); put(root, f"{d}/aer_dev_fatal", "Undefined 0\nTOTAL_ERR_FATAL 0")
        if bdf == "0000:05:00.0":
            put(root, f"{d}/aer_dev_correctable", "RxErr 3\nBadTLP 1\nTOTAL_ERR_COR 4")
        put(root, f"{d}/subsystem_vendor", "0x1da2" if "7550" in dev else "0x0000"); put(root, f"{d}/subsystem_device", "0xe490" if "7550" in dev else "0x0000")
        if drv:
            os.makedirs(os.path.join(root, "sys/bus/pci/drivers", drv), exist_ok=True)
            link(root, f"{d}/driver", os.path.relpath(os.path.join(root, "sys/bus/pci/drivers", drv), os.path.join(root, d)))
        for k, v in extra.items():
            put(root, f"{d}/{k}", v)
        if bdf == GPU.split("/")[-1]:
            put(root, f"{d}/resource", "0x0000004000000000 0x00000043ffffffff 0x000000000014220c\n0x0 0x0 0x0\n0x0000004400000000 0x00000044001fffff 0x000000000014220c\n"
                + "\n".join(["0x0 0x0 0x0"] * 3) + "\n0x00000000fc500000 0x00000000fc51ffff 0x0000000000046200")
            put(root, f"{d}/resource0_resize", "0x7fc0")
            put(root, f"{d}/pp_dpm_pcie", "0: 2.5GT/s, x16 *\n1: 32.0GT/s, x16\n")
            put(root, f"{d}/pp_dpm_sclk", "0: 500Mhz *\n1: 2400Mhz\n2: 3000Mhz\n"); put(root, f"{d}/pp_dpm_mclk", "0: 96Mhz\n1: 1250Mhz *\n")
            put(root, f"{d}/mem_info_vram_vendor", "samsung"); put(root, f"{d}/unique_id", "FAKEUNIQUEID0001")
            put(root, f"{d}/pcie_replay_count", "0"); put(root, f"{d}/product_name", "FAKE RX 9070 XT")
            put(root, f"{d}/hwmon/hwmon3/power1_cap", "304000000"); put(root, f"{d}/hwmon/hwmon3/power1_cap_max", "365000000")
            put(root, f"{d}/hwmon/hwmon3/power1_cap_min", "200000000"); put(root, f"{d}/hwmon/hwmon3/power1_cap_default", "304000000")
            put(root, f"{d}/hwmon/hwmon3/name", "amdgpu"); put(root, f"{d}/hwmon/hwmon3/temp1_input", "45000")
        put(root, f"{d}/iommu_group_n", "")
        if bdf in ("0000:03:00.0", "0000:04:00.0"):
            os.makedirs(os.path.join(root, "sys/kernel/iommu_groups", "14" if bdf.startswith("0000:03") else "15"), exist_ok=True)
            link(root, f"{d}/iommu_group", os.path.relpath(os.path.join(root, "sys/kernel/iommu_groups", "14" if bdf.startswith("0000:03") else "15"), os.path.join(root, d)))
        os.remove(os.path.join(root, d, "iommu_group_n"))
        link(root, f"sys/bus/pci/devices/{bdf}", os.path.relpath(os.path.join(root, d), os.path.join(root, "sys/bus/pci/devices")))
    # --- NVMe
    for c, bdf, rel, model, fw in (("nvme0", "0000:04:00.0", "0000:00:02.1/0000:04:00.0", "Fake 990 PRO 2TB", "4B2QJXD7"),
                                    ("nvme1", "0000:05:00.0", "0000:00:02.2/0000:05:00.0", "Fake SN850X 1TB", "620331WD")):
        cd = f"{base}/{rel}/nvme/{c}"
        for k, v in dict(model=model, firmware_rev=fw, serial=SERIALS["nvme0"] if c == "nvme0" else "SN850-FAKE-0002", transport="pcie",
                         state="live", subsysnqn=f"nqn.2014.08.org.nvmexpress:1234{SERIALS['nvme0']}{model}", queue_count="17", sqsize="1023").items():
            put(root, f"{cd}/{k}", v)
        link(root, f"{cd}/device", f"../../../{bdf}")
        link(root, f"sys/class/nvme/{c}", os.path.relpath(os.path.join(root, cd), os.path.join(root, "sys/class/nvme")))
        n = f"{c}n1"
        nd = f"{cd}/{n}"
        size = 3907029168 if c == "nvme0" else 1953525168
        put(root, f"{nd}/size", str(size)); put(root, f"{nd}/nsid", "1"); put(root, f"{nd}/dev", f"259:{1 if c == 'nvme0' else 3}")
        put(root, f"{nd}/wwid", f"eui.0025385b21{c}FAKE"); put(root, f"{nd}/uuid", "99999999-8888-7777-6666-555555555555")
        for k, v in dict(scheduler="[none] mq-deadline kyber bfq", rotational="0", logical_block_size="512", physical_block_size="512",
                         nr_requests="1023", max_hw_sectors_kb="512", max_sectors_kb="512", discard_max_bytes="2199023255040",
                         discard_granularity="512", write_cache="write back", read_ahead_kb="128", zoned="none").items():
            put(root, f"{nd}/queue/{k}", v)
        if c == "nvme0":
            for p, (start, sz, fs, mnt) in {"p1": (2048, 2097152, "vfat", "/boot"), "p2": (2099200, size - 2099200, "ext4", "/")}.items():
                pd = f"{nd}/{n}{p}"
                put(root, f"{pd}/partition", p[1:]); put(root, f"{pd}/start", str(start)); put(root, f"{pd}/size", str(sz)); put(root, f"{pd}/dev", f"259:{1 + int(p[1:])}")
                u = f"E:ID_FS_TYPE={fs}\nE:ID_FS_UUID={SERIALS['fs_uuid']}\nE:ID_FS_LABEL={SERIALS['label'] if p == 'p2' else 'ESP'}\nE:ID_PART_ENTRY_UUID=cccccccc-1111-2222-3333-444444444444\n"
                put(root, f"run/udev/data/b259:{1 + int(p[1:])}", u)
        link(root, f"sys/block/{n}", os.path.relpath(os.path.join(root, nd), os.path.join(root, "sys/block")))
        hw = f"{cd}/hwmon{1 if c == 'nvme0' else 2}"
        put(root, f"{hw}/temp1_input", "41850"); put(root, f"{hw}/temp1_max", "83850"); put(root, f"{hw}/temp1_crit", "88850"); put(root, f"{hw}/temp1_min", "-5150")
        put(root, f"{hw}/name", "nvme")
    put(root, "proc/self/mounts", "/dev/nvme0n1p2 / ext4 rw,relatime,discard 0 0\n/dev/nvme0n1p1 /boot vfat rw,relatime,fmask=0022 0 0\n/dev/sda1 /run/media/user/Games ext4 rw,nosuid,nodev 0 0\ntmpfs /tmp tmpfs rw 0 0\n")
    # --- SATA
    sd = "sys/devices/pci0000:00/0000:00:02.1/0000:07:00.0/ata1/host0/target0:0:0/0:0:0:0"
    for k, v in dict(vendor="ATA     ", model="Fake SATA SSD 500G", rev="2B6Q", state="running", queue_depth="32").items():
        put(root, f"{sd}/{k}", v)
    put(root, f"{sd}/block/sda/size", "976773168"); put(root, f"{sd}/block/sda/dev", "8:0")
    for k, v in dict(scheduler="mq-deadline [none]", rotational="0", logical_block_size="512", physical_block_size="4096", nr_requests="64", discard_max_bytes="2147450880", discard_granularity="512").items():
        put(root, f"{sd}/block/sda/queue/{k}", v)
    put(root, f"{sd}/block/sda/sda1/partition", "1"); put(root, f"{sd}/block/sda/sda1/start", "2048"); put(root, f"{sd}/block/sda/sda1/size", "976771072"); put(root, f"{sd}/block/sda/sda1/dev", "8:1")
    put(root, "run/udev/data/b8:1", "E:ID_FS_TYPE=ext4\nE:ID_FS_LABEL=Games\n")
    link(root, "sys/block/sda", os.path.relpath(os.path.join(root, sd, "block/sda"), os.path.join(root, "sys/block")))
    link(root, f"{sd}/block/sda/device", "../..")
    put(root, "sys/class/ata_link/link1/sata_spd", "6.0 Gbps")
    # --- display
    put(root, "sys/class/drm/card1-DP-1/status", "connected"); put(root, "sys/class/drm/card1-DP-1/enabled", "enabled")
    put(root, "sys/class/drm/card1-DP-1/edid", edid(), "wb"); put(root, "sys/class/drm/card1-DP-1/modes", "2560x1440\n2560x1440\n1920x1080\n")
    link(root, "sys/class/drm/card1-DP-1/device", os.path.relpath(os.path.join(root, base, GPU), os.path.join(root, "sys/class/drm/card1-DP-1")))
    put(root, "sys/class/drm/card1-HDMI-A-1/status", "disconnected")
    link(root, "sys/class/drm/card1-HDMI-A-1/device", os.path.relpath(os.path.join(root, base, GPU), os.path.join(root, "sys/class/drm/card1-HDMI-A-1")))
    put(root, "usr/share/vulkan/icd.d/radeon_icd.x86_64.json", '{"ICD": {"library_path": "libvulkan_radeon.so", "api_version": "1.4.311"}}')
    # --- dm-crypt
    put(root, "sys/block/dm-0/dm/name", "luks-fakefake-0000"); put(root, "sys/block/dm-0/dm/uuid", "CRYPT-LUKS2-0123456789abcdef0123456789abcdef-luks-fakefake-0000")
    put(root, "sys/block/dm-0/size", "2097152"); put(root, "sys/block/dm-0/slaves/nvme1n1", "")


def build_misc(root: str) -> None:
    """USB, network, audio, input, kernel, hwmon and the rest of the System section."""
    base = "sys/devices/pci0000:00"
    # --- USB: root hub, a hub on port 1, a keyboard behind it
    xh = f"{base}/0000:00:14.0"
    for rel, vid, pid, prod, man, speed, cls, ser in (("usb1", "1d6b", "0002", "xHCI Host Controller", "Linux 6.99 xhci-hcd", "480", "09", ""),
                                                     ("usb1/1-1", "05e3", "0610", "USB2.0 Hub", "GenesysLogic", "480", "09", ""),
                                                     ("usb1/1-1/1-1.2", "046d", "c34b", "G915 Keyboard", "Logitech", "12", "00", "FAKEKBDSERIAL01")):
        d = f"{xh}/{rel}"
        name = rel.split("/")[-1]
        for k, v in dict(idVendor=vid, idProduct=pid, product=prod, manufacturer=man, speed=speed, bDeviceClass=cls, version=" 2.00", bMaxPower="100mA").items():
            put(root, f"{d}/{k}", v)
        if ser:
            put(root, f"{d}/serial", ser)
        link(root, f"sys/bus/usb/devices/{name}", os.path.relpath(os.path.join(root, d), os.path.join(root, "sys/bus/usb/devices")))
    put(root, f"{xh}/usb1/1-1/1-1.2/1-1.2:1.0/bInterfaceClass", "03")
    os.makedirs(os.path.join(root, "sys/bus/usb/drivers/usbhid"), exist_ok=True)
    link(root, f"{xh}/usb1/1-1/1-1.2/1-1.2:1.0/driver", os.path.relpath(os.path.join(root, "sys/bus/usb/drivers/usbhid"), os.path.join(root, f"{xh}/usb1/1-1/1-1.2/1-1.2:1.0")))
    # --- network
    import json
    for ifn, bdf, rel, wifi in (("enp6s0", "0000:06:00.0", "0000:00:02.3/0000:06:00.0", False),):
        b = f"sys/devices/{rel}"
        n = f"sys/class/net/{ifn}"
        for k, v in dict(address=SERIALS["mac"], operstate="up", carrier="1", speed="1000", duplex="full", mtu="1500").items():
            put(root, f"{n}/{k}", v)
        for k, v in dict(rx_bytes="123456789012", tx_bytes="9876543210", rx_errors="0", tx_errors="0", rx_dropped="2", tx_dropped="0").items():
            put(root, f"{n}/statistics/{k}", v)
        link(root, f"{n}/device", os.path.relpath(os.path.join(root, base, rel), os.path.join(root, n)))
    put(root, "sys/class/net/wlan0/address", "02:aa:bb:cc:dd:ee"); put(root, "sys/class/net/wlan0/operstate", "up"); put(root, "sys/class/net/wlan0/mtu", "1500")
    put(root, "sys/class/net/wlan0/phy80211/name", "phy0"); put(root, "sys/class/net/wlan0/wireless/link", "60")
    os.makedirs(os.path.join(root, "sys/devices/wifi-fake"), exist_ok=True); link(root, "sys/class/net/wlan0/device", "../../../devices/wifi-fake")
    put(root, "sys/class/net/lo/mtu", "65536"); put(root, "sys/class/net/lo/operstate", "unknown")
    put(root, "sys/class/net/docker0/mtu", "1500"); put(root, "sys/class/net/docker0/operstate", "down")
    put(root, "_replay/ethtool/enp6s0.json", json.dumps({"driver": "igc", "version": "6.99.1-fake", "firmware": "1082:8770", "bus": "0000:06:00.0",
                                                         "features_on": ["rx-checksumming", "scatter-gather", "tx-tcp-segmentation", "rx-gro"], "features_total": 56}))
    put(root, "_replay/run/iw.txt", "Connected to 02:ee:dd:cc:bb:aa (on wlan0)\n\tSSID: HomeNet-FAKE\n\tfreq: 5180\n\tsignal: -52 dBm\n\ttx bitrate: 866.7 MBit/s\n\trx bitrate: 780.0 MBit/s\n")
    # --- audio
    put(root, "proc/asound/cards", " 0 [Generic        ]: HDA-Intel - HD-Audio Generic\n                      HD-Audio Generic at 0xfc600000 irq 90\n")
    put(root, "proc/asound/card0/codec#0", "Codec: Realtek ALC4080\nAddress: 0\nVendor Id: 0x10ec4080\n")
    put(root, "proc/asound/pcm", "00-00: ALC4080 Analog : ALC4080 Analog : playback 1 : capture 1\n00-03: HDMI 0 : HDMI 0 : playback 1\n")
    link(root, "sys/class/sound/card0/device", os.path.relpath(os.path.join(root, base, GPU[:-1] + "1"), os.path.join(root, "sys/class/sound/card0")))
    # --- inputs, Bluetooth, camera, rfkill
    put(root, "proc/bus/input/devices", 'I: Bus=0003 Vendor=046d Product=c34b Version=0111\nN: Name="Logitech G915 Keyboard"\nP: Phys=usb-0000:00:14.0-1.2/input0\nU: Uniq=FAKEKBDUNIQ0001\nH: Handlers=sysrq kbd leds event3\n\n'
                                       'I: Bus=0003 Vendor=046d Product=c08b Version=0111\nN: Name="Logitech G502 Mouse"\nP: Phys=usb-0000:00:14.0-1.3/input0\nU: Uniq=\nH: Handlers=mouse0 event4\n')
    put(root, "sys/class/bluetooth/hci0/x", "")
    put(root, "sys/class/video4linux/video0/name", "FAKE Webcam 1080p"); put(root, "sys/class/video4linux/video0/index", "0")
    put(root, "sys/class/rfkill/rfkill0/type", "bluetooth"); put(root, "sys/class/rfkill/rfkill0/name", "hci0"); put(root, "sys/class/rfkill/rfkill0/soft", "0"); put(root, "sys/class/rfkill/rfkill0/hard", "0")
    # --- kernel, boot, firmware
    put(root, "proc/cmdline", f"BOOT_IMAGE=/vmlinuz-fake root=UUID={SERIALS['fs_uuid']} rw quiet cryptdevice=/dev/nvme1n1p2:luks-fakefake-0000 amd_pstate=active mitigations=auto\n")
    put(root, "proc/sys/kernel/version", "#1 SMP PREEMPT_DYNAMIC Sat Dec 19 10:00:00 UTC 2026"); put(root, "proc/sys/kernel/tainted", "4096"); put(root, "proc/1/comm", "systemd")
    put(root, "proc/stat", "cpu  1 2 3\nbtime 1766000000\n")
    put(root, "sys/devices/system/clocksource/clocksource0/current_clocksource", "tsc"); put(root, "sys/devices/system/clocksource/clocksource0/available_clocksource", "tsc hpet acpi_pm")
    put(root, "proc/modules", "amdgpu 20000000 40 - Live 0x0000000000000000\nnvme 65536 3 - Live 0x0000000000000000\nigc 200000 0 - Live 0x0\n")
    put(root, "proc/interrupts", "           CPU0       CPU1\n  1:       1234          0  IO-APIC   1-edge      i8042\n 24:     500000     900000  PCI-MSI 0-edge      nvme0q1\n NMI:          0          0   Non-maskable interrupts\n")
    g = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
    put(root, f"sys/firmware/efi/efivars/BootCurrent-{g}", b"\x06\x00\x00\x00\x01\x00", "wb"); put(root, f"sys/firmware/efi/efivars/BootOrder-{g}", b"\x07\x00\x00\x00\x01\x00\x00\x00", "wb")
    for n, d in ((1, "Fake Linux Boot Manager"), (0, "UEFI: Fake NVMe 990 PRO FAKESERIAL")):
        put(root, f"sys/firmware/efi/efivars/Boot000{n}-{g}", b"\x07\x00\x00\x00" + struct.pack("<IH", 1, 0) + d.encode("utf-16-le") + b"\0\0", "wb")
    for h, nm, ch in (("hwmon4", "nct6799", {"temp1_input": "36000", "temp1_label": "SYSTIN", "fan1_input": "1250", "in0_input": "1008", "in0_label": "Vcore", "pwm1": "128"}),
                      ("hwmon5", "k10temp", {"temp1_input": "52000", "temp1_label": "Tctl", "temp1_max": "95000"}),
                      ("hwmon6", "spd5118", {"temp1_input": "38250", "temp1_max": "55000"}), ("hwmon7", "drivetemp", {"temp1_input": "30000"})):
        put(root, f"sys/class/hwmon/{h}/name", nm)
        for k, v in ch.items():
            put(root, f"sys/class/hwmon/{h}/{k}", v)
    put(root, "sys/class/thermal/thermal_zone0/type", "acpitz"); put(root, "sys/class/thermal/thermal_zone0/temp", "41000")
    put(root, "sys/class/thermal/thermal_zone0/trip_point_0_type", "critical"); put(root, "sys/class/thermal/thermal_zone0/trip_point_0_temp", "110000")
    put(root, "sys/class/rtc/rtc0/name", "rtc_cmos"); put(root, "sys/class/rtc/rtc0/date", "2026-12-20"); put(root, "sys/class/rtc/rtc0/time", "09:41:00")
    put(root, "sys/class/watchdog/watchdog0/identity", "SP5100 TCO timer"); put(root, "sys/class/watchdog/watchdog0/timeout", "60"); put(root, "sys/class/watchdog/watchdog0/state", "inactive")
    put(root, "sys/firmware/acpi/platform_profile", "balanced"); put(root, "sys/firmware/acpi/platform_profile_choices", "low-power balanced performance")
    for t in ("DSDT", "FACP", "SSDT1", "SSDT2", "HPET"):
        put(root, f"sys/firmware/acpi/tables/{t}", "")
    put(root, "_replay/run/fwupdmgr.txt", json.dumps({"Devices": [{"Name": "System Firmware", "Vendor": "FakeBoard Inc", "Version": "F12a", "Plugin": "uefi_capsule", "Flags": "updatable"},
                                                                  {"Name": "Fake 990 PRO", "Vendor": "Fake Samsung", "Version": "4B2QJXD7", "Plugin": "nvme", "Serial": "FAKESERIAL"}]}))
    put(root, "_replay/run/nvidia-smi.txt", "")


def smartctl_sda() -> dict:
    return {"model_name": "Fake SATA SSD 500G", "serial_number": "FAKE-SATA-SERIAL-77", "firmware_version": "2B6Q",
            "wwn": {"naa": 5, "oui": 9999, "id": 123456789}, "rotation_rate": 0, "sata_version": {"string": "SATA 3.3"},
            "smart_status": {"passed": True}, "temperature": {"current": 34}, "power_on_time": {"hours": 4000}, "power_cycle_count": 600,
            "ata_smart_attributes": {"table": [{"id": 5, "name": "Reallocated_Sector_Ct", "value": 100, "raw": {"value": 0}},
                                                {"id": 177, "name": "Wear_Leveling_Count", "value": 97, "raw": {"value": 12}},
                                                {"id": 241, "name": "Total_LBAs_Written", "value": 99, "raw": {"value": 20_000_000_000}}]}}


def write_replay(root: str) -> None:
    """The privileged answers (NVMe logs, smartctl, free space) as files, so a fixture directory is complete."""
    import json
    logs = {"nvme0_02": smart_log(), "nvme1_02": smart_log(used=85, spare=12, media=2, crit=0x04, read=2 ** 70, written=2 ** 65),
            "nvme0_03": fw_log()}
    for k, v in logs.items():
        put(root, f"_replay/nvme/{k}.bin", v, "wb")
    put(root, "_replay/smartctl/sda.json", json.dumps(smartctl_sda(), indent=1))
    put(root, "_replay/statvfs.json", json.dumps({"/": [1_000_000_000_000, 400_000_000_000], "/boot": [1_000_000_000, 700_000_000],
                                                  "/run/media/user/Games": [500_000_000_000, 20_000_000_000]}))


def fake_ctx(root: str):
    from meat3.hwinfo.util import Ctx
    return Ctx(root)


if __name__ == "__main__":
    build(sys.argv[1])
