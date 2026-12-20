"""Ruling 53 cross-check: which card is device A by default, on the same fake sysfs trees, in
  1. the kit      scripts/kit_gpus.sh gpu_a_bdf      (run through bash, here),
  2. meat3        meat3.core.baconator sysfs_gpus + choose_a   (called directly, here),
  3. the layer    wdb/src/layer/mirror/policy.cpp choose_gpu_a (C++: NOT run here; see below).
Fails when the kit and meat3 disagree with each other or with the table of expectations. The layer is held to the same
table by recorded expectations: tests/unit/test_mirror_route.cpp "policy: GPU A default, ruling 53" feeds the layer the
same scenarios (the same cards, boot_vga flags and connector counts) and checks the same card and the same rule name;
the table below is the single list both sides were written from. When you change a row, change that unit test too
(scripts/test-afr-lavapipe.sh --steps 1 runs it).
Run: /usr/bin/python3 -m unittest discover -s wdb/tests/tools   (from the repository root)
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WDB = os.path.abspath(os.path.join(HERE, "..", ".."))
ROOT = os.path.abspath(os.path.join(WDB, ".."))
sys.path.insert(0, ROOT)
from meat3.core import baconator as bcn  # noqa: E402

LOW, HIGH, IGPU = "0000:03:00.0", "0000:0a:00.0", "0000:0e:00.0"
GIB = 1 << 30

# name: (cards, expected A, expected rule). A card: (bdf, vram GiB, boot_vga, connected connectors, igpu)
SCENARIOS = {
    "identical, monitor on the higher address, boot_vga on the lower": (
        [(LOW, 16, 1, 0), (HIGH, 16, 0, 1)], HIGH, "connected_display"),
    "both with monitors, the higher has more": (
        [(LOW, 16, 1, 1), (HIGH, 16, 0, 2)], HIGH, "connected_display"),
    "both with the same number of monitors, boot_vga on the higher": (
        [(LOW, 16, 0, 1), (HIGH, 16, 1, 1)], HIGH, "boot_vga_discrete"),
    "both with the same number of monitors, no boot_vga": (
        [(LOW, 16, 0, 1), (HIGH, 16, 0, 1)], LOW, "first_discrete"),
    "neither with a monitor, boot_vga on the higher": (
        [(LOW, 16, 0, 0), (HIGH, 16, 1, 0)], HIGH, "boot_vga_discrete"),
    "neither with a monitor, no boot_vga": (
        [(LOW, 16, 0, 0), (HIGH, 16, 0, 0)], LOW, "first_discrete"),
    "different sizes, monitor on the smaller (VRAM is not in the order)": (
        [(LOW, 24, 0, 0), (HIGH, 16, 0, 1)], HIGH, "connected_display"),
    "different sizes, no monitor: the lowest address, not the larger": (
        [(LOW, 16, 0, 0), (HIGH, 24, 0, 0)], LOW, "first_discrete"),
    "an integrated GPU with the only monitor and boot_vga, two discrete cards": (
        [(LOW, 16, 0, 0), (HIGH, 16, 0, 0), (IGPU, 4, 1, 1, True)], LOW, "first_discrete"),
    "an integrated GPU with the monitor, boot_vga on a discrete card": (
        [(LOW, 16, 0, 0), (HIGH, 16, 1, 0), (IGPU, 4, 0, 1, True)], HIGH, "boot_vga_discrete"),
    "an integrated GPU with the only monitor, one discrete card": (
        [(HIGH, 16, 0, 0), (IGPU, 4, 1, 1, True)], HIGH, "only_discrete"),
}


def w(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text + "\n")


def build(root, cards):
    """A fake /sys: flat PCI devices (no bridge: the kit tells discrete from integrated by device ID and VRAM, as
    meat3 does by device ID), connectors under <bdf>/drm/card9/card9-<name>/status."""
    for c in cards:
        bdf, vram, boot, conn = c[:4]
        igpu = len(c) > 4 and c[4]
        d = os.path.join(root, "bus", "pci", "devices", bdf)
        w(d + "/vendor", "0x1002")
        w(d + "/class", "0x030000")
        w(d + "/device", "0x13c0" if igpu else "0x7550")
        w(d + "/boot_vga", str(boot))
        w(d + "/mem_info_vram_total", str(vram * GIB))
        for i in range(conn):
            w(f"{d}/drm/card9/card9-DP-{i + 1}/status", "connected")
        w(f"{d}/drm/card9/card9-HDMI-A-1/status", "disconnected")
        w(f"{d}/drm/card9/card9-DP-9/status", "unknown")


def kit_a(root):
    out = subprocess.run(["bash", "-c", '. "$1/scripts/kit_gpus.sh"; kit_init_min_vram; gpu_a_bdf', "kit", WDB],
                         env=dict(os.environ, WDB_SYSFS_ROOT=root), capture_output=True, text=True, timeout=60)
    return out.stdout.strip()


class PickACrossCheck(unittest.TestCase):
    def test_kit_and_meat3_agree_on_every_tree(self):
        for name, (cards, want, rule) in SCENARIOS.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as root:
                build(root, cards)
                kit = kit_a(root)
                ch = bcn.choose_a(bcn.sysfs_gpus(root))
                self.assertEqual(ch["pci"], kit, f"meat3 {ch['pci']} and the kit {kit} disagree")
                self.assertEqual(kit, want, f"the kit chose {kit}, expected {want}")
                self.assertEqual(ch["how"], rule)

    def test_connector_count_ignores_other_states(self):
        with tempfile.TemporaryDirectory() as root:
            build(root, [(LOW, 16, 0, 2)])
            self.assertEqual([g["connectors"] for g in bcn.sysfs_gpus(root)], [2])

    def test_knob_beats_the_monitor(self):
        with tempfile.TemporaryDirectory() as root:
            build(root, [(LOW, 16, 0, 0), (HIGH, 16, 0, 3)])
            ch = bcn.choose_a(bcn.sysfs_gpus(root), LOW)
            self.assertEqual((ch["pci"], ch["how"]), (LOW, "knob"))


if __name__ == "__main__":
    unittest.main()
