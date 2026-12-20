"""meat3.core.steamcmd: Steam's command, the cheat protection check and the card names. Nothing is started."""
import os
import tempfile
import unittest
from unittest import mock

from meat3.core import steamcmd as sc

SUMMARY = """GPU0:
\tapiVersion         = 1.4.335
\tvendorID           = 0x1002
\tdeviceID           = 0x7550
\tdeviceName         = AMD Radeon RX 9070 XT (RADV GFX1201)
GPU1:
\tvendorID           = 0x1002
\tdeviceID           = 0x7550
\tdeviceName         = AMD Radeon RX 9070 XT (RADV GFX1201)
GPU2:
\tvendorID           = 0x1002
\tdeviceID           = 0x13c0
\tdeviceName         = AMD Ryzen 7 9800X3D 8-Core Processor (RADV RAPHAEL_MENDOCINO)
"""


class SteamCmdTest(unittest.TestCase):
    def test_parse(self):
        cmd = ["/s/wrap", "--", "/s/reaper", "--", "/l/_v2-entry-point", "--verb=x", "--", "/p 11/proton", "run", "/g/A.EXE", "-a", "b c"]
        p = sc.parse(cmd)
        self.assertEqual(sc.without_container(p), ["/s/wrap", "--", "/s/reaper", "--", "/p 11/proton", "run", "/g/A.EXE", "-a", "b c"])
        self.assertEqual(sc.without_container(sc.parse(["/p/proton", "run", "g.exe"])), ["/p/proton", "run", "g.exe"])
        for other in ([], ["/usr/bin/game"], ["/l/_v2-entry-point", "--", "/g/game.x86_64"], ["/p/proton", "run"]):
            self.assertIsNone(sc.parse(other))

    def test_cheat_protection(self):
        with tempfile.TemporaryDirectory() as t:
            top = os.path.join(t, "steamapps", "common", "My Game")
            os.makedirs(os.path.join(top, "bin", "x64"))
            exe = os.path.join(top, "bin", "x64", "g.exe")
            open(exe, "w").close()
            self.assertEqual(sc.game_dir(exe), top)
            self.assertEqual(sc.cheat_protection("5", exe), "")
            self.assertIn("ARC Raiders", sc.cheat_protection("1808500", exe))
            with mock.patch.object(sc, "SCAN_MAX", 0):
                self.assertIn("too large", sc.cheat_protection("5", exe))
            os.makedirs(os.path.join(top, "EasyAntiCheat"))             # beside bin, not below the exe
            self.assertIn("cheat protection", sc.cheat_protection("5", exe))

    def test_motion_vectors(self):
        with tempfile.TemporaryDirectory() as t:
            exe = os.path.join(t, "g.exe")
            self.assertTrue(sc.has_motion_vectors(exe))                 # not there: not judged
            open(exe, "w").close()
            self.assertFalse(sc.has_motion_vectors(exe))
            os.mkdir(os.path.join(t, "d4r"))
            self.assertTrue(sc.has_motion_vectors(exe))

    def test_card_names(self):
        with mock.patch("shutil.which", return_value="/usr/bin/vulkaninfo"):
            names = sc.vulkan_names(run=lambda *a, **k: mock.Mock(stdout=SUMMARY))
            self.assertEqual(sc.vulkan_names(run=mock.Mock(side_effect=OSError)), {})
        a, b = ({"pci": p, "vendor": "0x1002", "device": "0x7550"} for p in ("a", "b"))
        igpu = {"pci": "i", "vendor": "0x1002", "device": "0x13c0"}
        self.assertEqual(sc.name_filter([a, b, igpu], "b", names), "AMD Radeon RX 9070 XT (RADV GFX1201)")
        self.assertEqual(sc.name_filter([a, b], "b", names), "")
        self.assertEqual(sc.name_filter([a, b, igpu], "b", {}), "")     # unknown: no filter rather than one that matches nothing

    def test_card_uuids(self):
        text = "".join(f"GPU{n}:\n\tpciDomain   = 0\n\tpciBus      = {b}\n\tpciDevice   = 0\n\tpciFunction = 0\n"
                       f"\tdeviceUUID                        = 00000000-{b:02x}00-0000-0000-000000000000\n" for n, b in enumerate((3, 119)))
        with mock.patch("shutil.which", return_value="/usr/bin/vulkaninfo"):
            self.assertEqual(sc.vulkan_uuids(run=lambda *a, **k: mock.Mock(stdout=text)),
                             {"0000:03:00.0": "00000000030000000000000000000000", "0000:77:00.0": "00000000770000000000000000000000"})

    def test_cards_with_same_id(self):
        def reg(*luids):
            return "".join("[System\\\\ControlSet001\\\\Enum\\\\PCI\\\\VEN_1002&DEV_7550&SUBSYS_0&REV_00\\\\%08d\\\\Properties\\\\"
                           "{60B193CB-5276-4D0F-96FC-F173ABAD3EC6}\\\\0002] 1797727336\n#time=1\n@=hex(ffff0009):%s,03\n\n" % (n, v)
                           for n, v in enumerate(luids))
        with tempfile.TemporaryDirectory() as t:
            self.assertFalse(sc.cards_with_same_id(t))
            os.mkdir(os.path.join(t, "pfx"))
            for luids, same in ((("f2", "f3", "f4"), False), (("f2", "f2", "f3"), True)):
                with open(os.path.join(t, "pfx", "system.reg"), "w") as f:
                    f.write(reg(*luids))
                self.assertIs(sc.cards_with_same_id(t), same)

    def test_environment(self):
        e = sc.game_environment({"LD_LIBRARY_PATH": "/steam", "SYSTEM_LD_LIBRARY_PATH": "/host", "WAYLAND_DISPLAY": "w", "A": "mine",
                                 "MEAT3_FG_EXTRA_ENV": "A=theirs\nB=x=y\n"})
        self.assertEqual((e["LD_LIBRARY_PATH"], e["PROTON_ENABLE_WAYLAND"], e["A"], e["B"]), ("/host", "1", "mine", "x=y"))
        self.assertNotIn("LD_LIBRARY_PATH", sc.game_environment({"LD_LIBRARY_PATH": "/steam"}))


if __name__ == "__main__":
    unittest.main()
