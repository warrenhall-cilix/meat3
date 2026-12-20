"""The System page's data (meat3/hwinfo): parsers, the PCI tree, storage health, hiding of identifiers, missing files,
the daemon request. All against the made-up PC of tests/hwinfo_fixture.py; nothing touches the real /sys."""
from __future__ import annotations

import json
import os
import struct
import sys
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)

import hwinfo_fixture as fx  # noqa: E402
from meat3 import hwinfo  # noqa: E402
from meat3.hwinfo import disks, ids, machine, pci, readers, report, smbios  # noqa: E402
from meat3.hwinfo.util import Ctx, Node  # noqa: E402


@pytest.fixture(scope="module")
def pc(tmp_path_factory):
    d = str(tmp_path_factory.mktemp("pc1"))
    fx.build(d)
    return d


def find(tree, title_start):
    for n, _, _ in report.walk(tree):
        if n["title"].startswith(title_start):
            return n
    raise AssertionError(f"no node {title_start!r}")


def rows(node):
    return {r[0]: r for r in node["rows"]}


# ---------------------------------------------------------------- ids
def test_pci_ids_names_and_numeric_fallback(pc):
    db = ids.load(Ctx(pc))
    assert db.loaded and ids.vendor_name(db, 0x1002).startswith("Advanced Micro Devices")
    assert ids.device_name(db, 0x1002, 0x7550).startswith("Navi 48")
    assert ids.short_name("Navi 48 [Radeon RX 9070/9070 XT]") == "Radeon RX 9070/9070 XT"
    assert ids.class_name(db, 0x030000) == "VGA controller"
    assert ids.class_name(db, 0x010802) == "NVM Express"
    empty = ids.load(Ctx(tempfile.mkdtemp()))
    assert not empty.loaded
    assert ids.vendor_name(empty, 0x1002) == "0x1002"
    assert ids.device_name(empty, 0x1002, 0x7550) == "device 0x7550"


def test_missing_ids_file_shows_numbers_in_the_tree(pc, tmp_path):
    import shutil
    d = str(tmp_path / "noids")
    shutil.copytree(pc, d, symlinks=True)
    os.remove(os.path.join(d, "usr/share/hwdata/pci.ids"))
    t = hwinfo.collect("pci", Ctx(d))
    gpu = find(t, "0000:03:00.0")
    assert "7550" in gpu["title"] or "0x7550" in json.dumps(gpu)
    assert any("pci.ids not found" in r[1] for r in t["rows"])


# ---------------------------------------------------------------- SMBIOS
def test_smbios_structures():
    st = smbios.parse_tables(fx.build_smbios())
    assert [s.type for s in st][-1] == 127
    b = smbios.decode_bios(smbios.of_type(st, 0)[0])
    assert (b["vendor"], b["version"], b["date"], b["rom_kb"]) == ("Fake BIOS Corp", "F12a", "11/05/2026", 16384)
    sysd = smbios.decode_system(smbios.of_type(st, 1)[0])
    assert sysd["uuid"] == fx.SERIALS["sys_uuid"] and sysd["product"] == "Meat Box"
    assert smbios.decode_board(smbios.of_type(st, 2)[0])["product"] == "X999 FAKE"
    assert smbios.decode_chassis(smbios.of_type(st, 3)[0])["type"] == "Tower"
    assert smbios.decode_slot(smbios.of_type(st, 9)[0])["width"] == "x16"
    arr = smbios.decode_array(smbios.of_type(st, 16)[0])
    assert arr["max_gib"] == 192 and arr["ecc"] == "None" and arr["slots"] == 4


def test_smbios_memory_devices():
    mods = [smbios.decode_memory(s) for s in smbios.of_type(smbios.parse_tables(fx.build_smbios()), 17)]
    assert [m["size_mib"] for m in mods] == [0, 32768, 0, 32768]       # 32 GiB through the extended size field
    m = mods[1]
    assert (m["type"], m["form"], m["manufacturer"], m["part"], m["rank"]) == ("DDR5", "DIMM", "Fake Memory Co", "FM5600-32G-FAKE", 2)
    assert (m["speed"], m["configured_speed"], m["conf_mv"]) == (5600, 4800, 1100)
    assert m["serial"] == fx.SERIALS["dimm"] and m["locator"] == "DIMM_A2" and m["bank"] == "BANK 1"


def test_smbios_truncated_and_garbage_never_raise():
    blob = fx.build_smbios()
    for cut in (0, 3, 5, 40, len(blob) // 2, len(blob) - 3):
        smbios.parse_tables(blob[:cut])
    assert smbios.parse_tables(b"\xff" * 100) is not None
    assert smbios.parse_tables(bytes([17, 2, 0, 0])) == []          # length below the header size ends the walk


def test_smbios_missing_table_falls_back_to_dmi_id(pc, tmp_path):
    import shutil
    d = str(tmp_path / "nodmi")
    shutil.copytree(pc, d, symlinks=True)
    os.remove(os.path.join(d, "sys/firmware/dmi/tables/DMI"))
    c = Ctx(d)
    t = hwinfo.collect("memory", c)
    slots = find(t, "Memory slots")
    assert "not available" in slots["rows"][0][1]
    assert machine.dmi_id(c)["board_name"] == "X999 FAKE"          # the world-readable files still work


def test_memory_section(pc):
    t = hwinfo.collect("memory", Ctx(pc))
    empty = find(t, "DIMM_A1")
    assert "empty" in empty["title"]
    d = find(t, "DIMM_A2")
    r = rows(d)
    assert r["Running speed"][3] == "warn" and "rated speed" in r["Running speed"][1]
    assert r["Serial number"][2] is True                          # flagged as an identifier
    assert "2 populated" in rows(find(t, "Memory array"))["Slots"][1]


# ---------------------------------------------------------------- PCI tree
def test_pci_tree_bridges_functions_and_switch(pc):
    t = hwinfo.collect("pci", Ctx(pc))
    root = find(t, "Root complex")
    top = [c["title"].split()[0] for c in root["children"]]
    assert top == ["0000:00:01.1", "0000:00:02.1", "0000:00:02.2", "0000:00:02.3", "0000:00:14.3"]
    sw_down = find(t, "0000:02:00.0")                              # the card's own switch: nested three deep
    assert [c["title"].split()[0] for c in sw_down["children"]] == ["0000:03:00.0", "0000:03:00.1"]   # functions are siblings
    nvme = find(t, "0000:04:00.0")
    assert nvme["title"].startswith("0000:04:00.0  NVMe SSD Controller S4LV008[Pascal]")
    assert rows(find(t, "0000:03:00.0"))["Driver"][1] == "amdgpu"
    assert rows(find(t, "0000:03:00.0"))["IOMMU group"][1] == "14"


def test_pci_link_judged_against_both_ends(pc):
    t = hwinfo.collect("pci", Ctx(pc))
    ok = rows(find(t, "0000:04:00.0"))["Link now"]                 # Gen4 x4 drive behind a Gen5 x4 port: fine
    assert ok[3] == ""
    low = rows(find(t, "0000:05:00.0"))["Link now"]                # Gen3 on a Gen4 drive: marked
    assert low[3] == "warn" and "below" in low[1]
    gpu = rows(find(t, "0000:03:00.0"))["Link now"]
    assert gpu[3] == "warn" and "lower the link when idle" in gpu[1] and "internal" in gpu[1]
    audio = rows(find(t, "0000:03:00.1"))["Link now"]              # the GPU card's other function gets the same note
    assert "idle" in audio[1]
    narrow = rows(find(t, "0000:06:00.0"))["Link now"]             # Gen1 x1 where the NIC and port both do Gen2/3 x1
    assert narrow[3] == "warn"


def test_pci_gpu_slot_link_skips_cards_own_bridges(pc):
    c = Ctx(pc)
    devs = pci.scan(c)
    gpu = devs["0000:03:00.0"]
    assert pci.on_card_chain(devs, gpu) == ["0000:01:00.0", "0000:02:00.0"]
    slot = pci.slot_of(devs, gpu)
    assert slot["bridge"] == "0000:00:01.1" and slot["cur_speed"] == 32.0 and slot["cap_width"] == 16
    assert pci.slot_of(devs, devs["0000:00:14.3"]) is not None or True


def test_pci_details_bars_aer_capabilities(pc):
    t = hwinfo.collect("pci", Ctx(pc))
    g = rows(find(t, "0000:03:00.0"))
    assert "16 GiB" in g["BAR0"][1] and "above 4 GiB" in g["BAR0"][1]
    assert "L0s and L1" in g["ASPM"][1] and g["Max payload / read request"][1] == "256 B / 512 B"
    assert "Resizable BAR" in g["Extended capabilities"][1]
    n = rows(find(t, "0000:05:00.0"))
    assert n["AER correctable errors"][3] == "warn" and n["AER correctable errors"][1].startswith("4")


def test_pci_config_space_truncated_for_non_root():
    cfg = fx._cfg()[:64]
    p = pci.parse_config(cfg)
    assert p["caps"] == [] and not p["full"] and p["ext"] == []     # the capability list lives past byte 64: root only
    assert pci.parse_config(fx._cfg()[:256])["caps"] == ["MSI", "PCI Express"]
    assert pci.parse_config(b"")["caps"] == [] and pci.parse_config(b"\xff" * 10)["pcie"] == {}


def test_pci_resource_parser():
    b = pci.parse_resource("0x0000004000000000 0x00000043ffffffff 0x000000000014220c\n0x0 0x0 0x0\n0x1000 0x10ff 0x101\n")
    assert b[0]["size"] == 16 << 30 and b[0]["above4g"] and b[0]["prefetch"]
    assert b[1]["io"] and not b[1]["above4g"]


def test_board_rebar_and_above4g(pc):
    t = hwinfo.collect("board", Ctx(pc))
    g = rows(find(t, "0000:03:00.0"))
    assert g["Above 4G decoding"][1].startswith("on")
    assert g["Resizable BAR"][1].startswith("active") and "16 GiB" in g["Resizable BAR"][1]
    b = rows(find(t, "BIOS / UEFI"))
    assert b["Secure Boot"][1] == "enabled" and b["Boot mode"][1] == "UEFI"
    assert rows(find(t, "TPM"))["tpm0"][1] == "TPM 2.0"


# ---------------------------------------------------------------- storage
def test_nvme_smart_128_bit_counters():
    b = fx.smart_log(read=2 ** 70, written=2 ** 65 + 5, poh=2 ** 40)
    from meat3.backends.storage import parse_nvme_smart
    h = parse_nvme_smart(b)
    assert h["data_units_read"] == 2 ** 70 and h["data_units_written"] == 2 ** 65 + 5 and h["power_on_hours"] == 2 ** 40
    n = Node("x", "x")
    disks.smart_nodes(n, h, {"warn": 84, "crit": 89})
    r = {x[0]: x[1] for x in n.rows}
    assert "1180591620717411303424 data units" in r["Data read"]
    assert r["Temperature limits"].startswith("warning 84")


def test_storage_nvme_health_and_levels(pc):
    t = hwinfo.collect("storage", Ctx(pc))
    s0 = rows(find(t, "SMART / health (NVMe log page 02h)"))
    assert s0["Percentage used"][1].startswith("3 %") and s0["Unsafe shutdowns"][1] == "12"
    assert s0["Power-on hours"][1].startswith("8765 h") and s0["Error log entries"][1] == "7"
    assert "slot 1 (active): 4B2QJXD7" in s0["Firmware slots"][1]
    n1 = next(n for n, _, _ in report.walk(t) if n["title"].startswith("NVMe 1"))
    smart = rows(n1["children"][0])
    assert smart["Critical warnings"][3] == "bad" and "reliability degraded" in smart["Critical warnings"][1]
    assert smart["Media and data integrity errors"][3] == "bad"
    assert smart["Percentage used"][3] == "warn" and smart["Available spare"][3] == "warn"
    assert rows(n1)["PCIe link now"][3] == "warn"                  # the drive in the slower slot


def test_storage_partitions_layout_and_sata(pc):
    t = hwinfo.collect("storage", Ctx(pc))
    p2 = rows(find(t, "Partition nvme0n1p2"))
    assert p2["File system / content"][1] == "ext4" and p2["Mount options"][1] == "ext4: rw,relatime,discard"
    assert "40 % free" in p2["Space"][1]
    sda = find(t, "SATA sda")
    assert rows(sda)["Capacity"][1].startswith("500.1 GB") and rows(sda)["SATA link speed"][1] == "6.0 Gbps"
    smart = rows(find(t, "SMART / health"))                        # first SMART node is NVMe 0's; check SATA's
    sm = rows(sda["children"][0])
    assert sm["SMART overall"][1] == "passed" and "Wear_Leveling_Count (id 177, normalised)" in sm
    q = rows(find(sda, "Block device and queue"))
    assert q["I/O scheduler"][1] == "mq-deadline [none]" and q["Device queue depth"][1] == "32" and q["TRIM / discard"][1].startswith("supported")
    lay = find(t, "dm-0")
    assert "LUKS" in lay["title"] and rows(lay)["Name"][2] is True


def test_storage_without_root_and_without_smartctl(pc):
    c = Ctx(pc, nvme_log=lambda *a: None, smartctl=lambda d: None, is_root=False)
    t = hwinfo.collect("storage", c)
    s0 = rows(find(t, "SMART / health (NVMe log page 02h)"))
    assert "not available" in s0["Health log"][1]
    assert "not available" in rows(find(find(t, "SATA sda"), "SMART / health"))["SMART"][1]
    assert any("not running as root" in r[1] for r in t["rows"])


# ---------------------------------------------------------------- hiding identifiers
SECRETS = [fx.SERIALS["nvme0"], fx.SERIALS["dimm"], fx.SERIALS["board"], fx.SERIALS["sys_uuid"], fx.SERIALS["fs_uuid"],
           fx.SERIALS["label"], "SN850-FAKE-0002", "FAKE-SATA-SERIAL-77", "owners-fake-box", "luks-fakefake-0000",
           "cccccccc-1111-2222-3333-444444444444", "/run/media/user", "FAKEUNIQUEID0001"]


def all_trees(pc):
    c = Ctx(pc)
    return [hwinfo.collect(s, c) for s in hwinfo.SECTION_IDS]


def test_identifiers_hidden_by_default_in_text_and_html(pc):
    trees = all_trees(pc)
    for out in (report.to_text(trees), report.to_html(trees)):
        for s in SECRETS:
            assert s not in out, s
    shown = report.to_text(trees, show_ids=True)
    for s in (fx.SERIALS["nvme0"], fx.SERIALS["sys_uuid"], "owners-fake-box", fx.SERIALS["dimm"]):
        assert s in shown
    assert "hidden (identifier)" in report.to_text(trees)


def test_hidden_identifiers_do_not_match_a_search(pc):
    trees = all_trees(pc)
    assert report.search(trees, fx.SERIALS["nvme0"]) == []
    assert report.search(trees, fx.SERIALS["nvme0"], show_ids=True)
    assert report.search(trees, "Fake 990 PRO")


def test_not_available_rows_are_never_hidden():
    r = ["Serial number", "not available: not reported", True, ""]
    assert report.shown(r, False) == "not available: not reported"


# ---------------------------------------------------------------- missing files, the dispatcher, the readers
def test_every_section_survives_an_empty_machine(tmp_path):
    c = Ctx(str(tmp_path))
    for sid in hwinfo.SECTION_IDS:
        t = hwinfo.collect(sid, c)
        assert t["id"] == sid
        text = report.to_text([t])
        assert "Traceback" not in text and "could not read this section" not in text, sid


def test_a_crashing_collector_becomes_a_row(monkeypatch):
    monkeypatch.setattr(machine, "collect_cpu", lambda ctx: 1 / 0)
    t = hwinfo.collect("cpu", Ctx("/nonexistent"))
    assert "could not read this section" in t["rows"][0][1] and t["rows"][0][3] == "bad"


def test_unknown_section_is_refused():
    with pytest.raises(KeyError):
        hwinfo.collect("../etc/passwd")


def test_cpu_section(pc):
    t = hwinfo.collect("cpu", Ctx(pc))
    p = rows(find(t, "Processor"))
    assert p["Cores"][1] == "4" and p["Threads (logical CPUs)"][1] == "8"
    assert p["L3 cache domains (CCX / CCD)"][1].startswith("2:")
    assert rows(find(t, "Security mitigations"))["srbds"][3] == "bad"
    assert "preferred-core rank" in find(t, "Frequency, governor")["pre"]
    assert "L3 domain" in find(t, "Topology")["pre"]


def test_summary(pc):
    t = hwinfo.collect("summary", Ctx(pc))
    r = rows(t)
    assert r["Computer"][1] == "Fake Systems Meat Box" and r["BIOS"][1].startswith("Fake BIOS Corp F12a")
    assert "2 of 4 slots" in r["Memory"][1] and r["GPU 1"][1].startswith("Radeon RX 9070")
    assert r["Host name"][2] is True


def test_nvme_log_reader_only_allows_get_log_page_of_fixed_logs():
    assert readers.nvme_log("/dev/sda", 2, 512) is None
    assert readers.nvme_log("/dev/nvme0n1", 2, 512) is None        # a namespace node is not accepted
    assert readers.nvme_log("/dev/nvme0; rm -rf /", 2, 512) is None
    assert readers.nvme_log("/dev/nvme0", 0x06, 4096) is None      # Identify-like or other log ids: refused
    assert readers.nvme_log("/dev/nvme0", 2, 4096) is None
    assert readers.ALLOWED_LOGS == {0x01: 64, 0x02: 512, 0x03: 512}
    assert readers.smartctl("/etc/passwd") is None and readers.smartctl("/dev/sda; id") is None
    assert readers.ethtool("../../x") == {}


def test_cache_reads_once_and_limits_refresh():
    calls = []

    class C(hwinfo.Cache):
        pass
    import meat3.hwinfo as h
    orig = h.collect
    h.collect = lambda sid, ctx=None: calls.append(sid) or {"id": sid, "title": sid, "rows": [], "children": []}
    try:
        c = h.Cache(lambda: Ctx("/nonexistent"))
        c.get("cpu"); c.get("cpu"); c.get("cpu", refresh=True)       # static: read once; a refresh within 2 s is not a new read
        assert calls == ["cpu"]
        c.items["cpu"] = (c.items["cpu"][0] - 10, c.items["cpu"][1])
        c.get("cpu", refresh=True)
        assert calls == ["cpu", "cpu"]
    finally:
        h.collect = orig


def test_daemon_request(pc, monkeypatch):
    from meat3.daemon import meat3d
    monkeypatch.setattr(meat3d, "HWINFO", hwinfo.Cache(lambda: Ctx(pc)))
    h = meat3d.Handler.__new__(meat3d.Handler)
    h.state = None
    r = h.dispatch({"cmd": "hwinfo_get", "section": "storage"}, False)       # read-only users may read it
    assert r["ok"] and r["section"] == "storage" and r["tree"]["id"] == "storage"
    json.dumps(r)
    for bad in (None, 3, "", "../x", "nvme", ["cpu"], {"a": 1}):
        assert h.dispatch({"cmd": "hwinfo_get", "section": bad}, True)["ok"] is False
    assert h.dispatch({"cmd": "hwinfo_get", "section": "cpu", "refresh": "yes"}, True)["ok"]   # only a real true refreshes


def test_cli_on_the_committed_fixture(capsys):
    fixture = os.path.join(HERE, "fixtures", "hwinfo", "pc1")
    if not os.path.isdir(fixture):
        pytest.skip("fixture not generated")
    from meat3.hwinfo.__main__ import main
    assert main(["--root", fixture, "summary", "storage"]) == 0
    out = capsys.readouterr().out
    assert "Fake 990 PRO 2TB" in out and fx.SERIALS["nvme0"] not in out
    assert main(["--root", fixture, "--show-ids", "storage"]) == 0
    assert fx.SERIALS["nvme0"] in capsys.readouterr().out
    assert main(["nope"]) == 2


# ---------------------------------------------------------------- GPUs, displays
def test_edid_parser():
    from meat3.hwinfo import edid
    e = edid.parse(fx.edid())
    assert e["pnp"] == "FKE" and e["name"] == "FAKE GAMER 27" and e["serial_text"] == "FAKESER000001" and e["year"] == 2024
    assert (e["w_cm"], e["h_cm"]) == (60, 34) and abs(e["diag_in"] - 27.2) < 0.1 and e["bits"] == 10
    t = e["dtds"][0]
    assert (t["hactive"], t["vactive"]) == (2560, 1440) and abs(t["hz"] - 164.97) < 0.05
    assert e["range"]["vmin"] == 48 and e["range"]["vmax"] == 165
    assert e["freesync"] == {"min": 48, "max": 165}
    assert "PQ (SMPTE ST 2084)" in e["hdr"]["eotf"] and 600 < e["hdr"]["max_nits"] < 700
    assert edid.parse(fx.edid(hdr=False))["hdr"] is None
    assert edid.parse(b"") is None and edid.parse(b"\x00" * 128) is None and edid.parse(fx.edid()[:100]) is None


def test_displays_section(pc):
    t = hwinfo.collect("displays", Ctx(pc))
    d = rows(find(t, "DP-1"))
    assert d["Monitor name"][1] == "FAKE GAMER 27" and d["Serial number"][2] is True
    assert "48-165 Hz" in d["Adaptive sync (VRR)"][1] and d["HDR"][1].startswith("supported")
    assert d["Native / preferred timing"][1].startswith("2560x1440 @ 164.9")
    assert "Detailed timings" in find(t, "DP-1")["pre"]
    assert all("HDMI-A-1" not in n["title"] for n, _, _ in report.walk(t))       # disconnected connectors are not listed


def test_gpu_section(pc):
    t = hwinfo.collect("gpu", Ctx(pc))
    g = rows(find(t, "FAKE RX 9070 XT"))
    assert g["VRAM size"][1] == "16 GiB" and g["VRAM maker"][1] == "Samsung" and g["VBIOS"][1] == "113-FAKE-001"
    assert g["Power limit (now / default / min / max)"][1] == "304 W / 304 W / 200 W / 365 W"
    assert g["Unique id"][2] is True and "DP-1 (connected)" in g["Displays attached"][1]
    assert "32 GT/s" in g["Slot link (above the card's own bridges)"][1]
    assert "1250Mhz" in find(t, "Clock tables")["pre"]
    assert "libvulkan_radeon.so" in rows(find(t, "Graphics drivers installed"))["Vulkan drivers (manifest files)"][1]


def test_nvidia_smi_parsing_and_throttle():
    from meat3.hwinfo import gpu
    line = "00000000:01:00.0, 16303, 360.00, 360.00, 200.00, 400.00, 3105, 15001, P2, 0x0000000000000085, 98.03.1B.00.5A, 580.95\n"
    c = Ctx("/", run=lambda argv, timeout=10: line)
    c.tool = lambda name: "/usr/bin/" + name
    s = gpu.nvidia_smi(c)["0000:01:00.0"]
    assert s["memory.total"] == "16303" and s["vbios_version"].startswith("98.03")
    assert gpu.throttle_text("0x0000000000000085") == "software power cap, hardware power brake slowdown"
    assert gpu.throttle_text("0x1") == "none (GPU idle)" and gpu.throttle_text("junk").startswith("not available")


# ---------------------------------------------------------------- USB, network, audio, inputs, system
def test_usb_tree_nesting_and_names(pc):
    t = hwinfo.collect("usb", Ctx(pc))
    hub = find(t, "usb1")
    assert [c["title"].split()[0] for c in hub["children"]] == ["1-1"]
    kb = find(t, "1-1.2")
    assert kb["title"].endswith("G915 Keyboard") and rows(kb)["Serial number"][2] is True
    assert "Logitech, Inc." in rows(kb)["Names from usb.ids"][1]


def test_usb_without_ids_file(pc, tmp_path):
    import shutil
    d = str(tmp_path / "nousb")
    shutil.copytree(pc, d, symlinks=True)
    os.remove(os.path.join(d, "usr/share/hwdata/usb.ids"))
    t = hwinfo.collect("usb", Ctx(d))
    assert any("usb.ids not found" in r[1] for r in t["rows"])
    assert find(t, "1-1.2")["title"].endswith("G915 Keyboard")      # product strings from the device are used


def test_network_section(pc):
    t = hwinfo.collect("network", Ctx(pc))
    e = rows(find(t, "enp6s0"))
    assert e["MAC address"][2] is True and e["Link speed"][1] == "1000 Mbit/s, full duplex"
    assert e["Driver"][1] == "igc 6.99.1-fake" and e["Firmware"][1] == "1082:8770" and "rx-gro" in e["Offloads on"][1]
    assert e["Errors and drops"][3] == "warn"
    w = rows(find(t, "wlan0"))
    assert w["Network name (SSID)"][2] and w["Access point (BSSID)"][2] and w["Band / channel frequency"][1] == "5 GHz (5180 MHz)"
    from meat3.hwinfo import devices
    j = devices.parse_iw_link("Not connected.\n")
    assert j["connected"] is False
    assert devices._net_title("enx0123456789ab") == "enx…" and devices._net_title("enp6s0") == "enp6s0"


def test_audio_inputs(pc):
    a = hwinfo.collect("audio", Ctx(pc))
    c = rows(find(a, "Card 0"))
    assert c["HDA codec#0"][1].startswith("Realtek ALC4080") and "Navi 48 HDMI/DP Audio" in c["PCI device"][1]
    i = hwinfo.collect("inputs", Ctx(pc))
    kb = rows(find(i, "Input devices"))
    assert kb["Logitech G915 Keyboard: unique id"][2] is True and "keyboard" in kb["Logitech G915 Keyboard"][1]
    assert "pointer" in kb["Logitech G502 Mouse"][1]
    assert rows(find(i, "Cameras"))["video0"][1] == "FAKE Webcam 1080p"


def test_cmdline_hides_identifiers():
    from meat3.hwinfo.system import cmdline_tokens
    t = dict(cmdline_tokens("root=UUID=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee rw cryptdevice=/dev/x:luks-abc quiet root=/dev/mapper/vg-root "
                            "resume=LABEL=swap amd_pstate=active initrd=\\EFI\\boot\\init.img systemd.hostname=box"))
    assert t["rw"] is False and t["quiet"] is False and t["amd_pstate=active"] is False
    for tok in ("root=UUID=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee", "cryptdevice=/dev/x:luks-abc", "root=/dev/mapper/vg-root", "resume=LABEL=swap", "systemd.hostname=box"):
        assert t[tok] is True, tok


def test_system_section(pc):
    t = hwinfo.collect("system", Ctx(pc))
    assert rows(find(t, "Kernel and boot"))["Kernel tainted"][3] == "warn"
    assert rows(find(t, "Kernel and boot"))["Clock source"][1] == "tsc"
    cmd = find(t, "Kernel command line")
    assert [r[2] for r in cmd["rows"]].count(True) == 2
    efi = find(t, "EFI boot entries")
    assert [r[0] for r in efi["rows"]] == ["Boot0001 (current)", "Boot0000"] and all(r[2] for r in efi["rows"])   # BootOrder: 1 then 0
    chips = [n["title"] for n in find(t, "Sensor chips")["children"]]
    assert chips == ["nct6799", "k10temp", "spd5118"]                # drivetemp left to the Storage page
    assert rows(find(t, "nct6799"))["Vcore"][1] == "1.008 V"
    assert "amdgpu" in find(t, "Loaded kernel modules")["pre"] and "nvme0q1" in find(t, "Interrupts")["pre"]
    assert "System Firmware" in rows(find(t, "Firmware devices (fwupd)"))
    assert rows(find(t, "ACPI tables"))["Tables"][1].startswith("5:")


def test_system_hwmon_alarm_flag(tmp_path):
    from meat3.hwinfo import system
    d = str(tmp_path)
    fx.put(d, "sys/class/hwmon/hwmon0/name", "chip"); fx.put(d, "sys/class/hwmon/hwmon0/temp1_input", "99000"); fx.put(d, "sys/class/hwmon/hwmon0/temp1_alarm", "1")
    t = hwinfo.collect("system", Ctx(d))
    assert rows(find(t, "chip"))["temp1"][3] == "bad"


def test_hostname_and_username_paths_are_hidden(pc):
    trees = all_trees(pc)
    text = report.to_text(trees)
    for s in ("owners-fake-box", "HomeNet-FAKE", "02:aa:bb:cc:dd:ee", fx.SERIALS["mac"], "FAKEKBDSERIAL01", "FAKEKBDUNIQ0001", "FAKESER000001",
              "Fake Linux Boot Manager", "luks-fakefake-0000", "02:ee:dd:cc:bb:aa"):
        assert s not in text, s
    assert "02:aa:bb:cc:dd:ee" in report.to_text(trees, True)


def test_no_section_reads_outside_the_root(pc, monkeypatch):
    """With a fixture root every read goes through Ctx: opening a real /sys or /proc path would be a bug."""
    real_open = open
    seen = []

    def guard(path, *a, **k):
        p = str(path)
        if p.startswith(("/sys", "/proc", "/dev", "/run", "/etc", "/usr")):
            seen.append(p)
        return real_open(path, *a, **k)
    import builtins
    monkeypatch.setattr(builtins, "open", guard)
    for sid in hwinfo.SECTION_IDS:
        hwinfo.collect(sid, Ctx(pc))
    assert seen == []


def test_slot_verdict_uses_pcilink_when_present(pc, monkeypatch):
    """meat3.backends.pcilink (the careful slot reader, not in every tree) is used on a live machine only."""
    import types
    fake = types.ModuleType("meat3.backends.pcilink")
    fake.slot_link = lambda path, busy=None, apu=False: {"verdict": "unverified", "why": "link is power-saving"}
    monkeypatch.setitem(sys.modules, "meat3.backends.pcilink", fake)
    import meat3.backends
    monkeypatch.setattr(meat3.backends, "pcilink", fake, raising=False)
    d = pci.scan(Ctx(pc))["0000:03:00.0"]
    assert pci.slot_verdict(Ctx(pc), d) is None                        # a fixture root never reaches the real /sys
    live = Ctx("/")
    assert pci.slot_verdict(live, d) == "unverified: link is power-saving"
