"""Frame generation page (meat3.gui.framegen), offscreen. Skipped when PySide6 is not installed."""
from __future__ import annotations

import json
import os
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

try:
    from PySide6.QtWidgets import QApplication
    from meat3.gui.framegen import FrameGenPage
except ImportError:                                  # pragma: no cover
    QApplication = None

from tests.test_dlss_import import fake_pe

GPUS = [{"pci": "0000:03:00.0", "name": "Card A", "vendor": "0x10de", "integrated": False},
        {"pci": "0000:07:00.0", "name": "Card B", "vendor": "0x10de", "integrated": False}]


@unittest.skipIf(QApplication is None, "PySide6 not installed")
class FrameGenPageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.app = QApplication.instance() or QApplication(["meat3-test"])

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.cfg = os.path.join(self.tmp.name, "framegen.json")
        self.dd = os.path.join(self.tmp.name, "dlss")

    def page(self, gpus=GPUS):
        return FrameGenPage(gpus=gpus, config_path=self.cfg, dlss_dir=self.dd)

    def saved(self):
        with open(self.cfg) as f:
            return json.load(f)

    def test_steam_set_up_and_play(self):
        games = [{"appid": "10", "name": "Other"}, {"appid": "1962700", "name": "Subnautica 2"}]
        with mock.patch("meat3.core.steam.installed_games", return_value=games), \
                mock.patch("meat3.core.steam.launch_option", return_value=("/x/fg %command%", "")), \
                mock.patch.dict(os.environ, {"MEAT3_FG_STEAM_APP": "1962700"}), \
                mock.patch("meat3.core.steam.open_link", return_value="") as link:
            p = self.page()
            self.assertEqual(p.cmb_steam.currentText(), "Subnautica 2")
            p.btn_steam_setup.click()
            p.btn_steam_play.click()
        self.assertEqual(QApplication.clipboard().text(), "/x/fg %command%")
        self.assertEqual([c.args for c in link.call_args_list], [("gameproperties", "1962700"), ("rungameid", "1962700")])

    def test_steam_set_up_is_off_when_the_wrapper_is_missing(self):
        with mock.patch("meat3.core.steam.installed_games", return_value=[{"appid": "10", "name": "Other"}]), \
                mock.patch("meat3.core.steam.launch_option", return_value=("meat3-fg %command%", "not installed")):
            p = self.page()
        self.assertFalse(p.btn_steam_setup.isEnabled())
        self.assertIn("not installed", p.lbl_steam.text())

    def test_builds_without_gpus(self):
        p = self.page([])
        self.assertEqual(p.cmb_fg.count(), 1)
        self.assertEqual(p.cmb_fg.itemText(0), "Automatic")
        self.assertNotEqual(p.lbl_status.text(), "Ready")
        self.assertFalse(os.path.exists(self.cfg))        # loading saves nothing

    def test_combos_list_gpus(self):
        p = self.page()
        self.assertEqual(p.cmb_game.count(), 3)
        self.assertEqual(p.cmb_fg.itemText(2), "Card B (0000:07:00.0)")

    def test_osd_box_announces_change_once(self):
        p = self.page()
        seen = []
        p.osd_rows_changed.connect(lambda: seen.append(1))
        p.chk_osd.setChecked(True)
        p.sld_mult.setValue(5)          # an unrelated change must not announce again
        self.assertEqual(len(seen), 1)
        p.chk_osd.setChecked(False)
        self.assertEqual(len(seen), 2)

    def test_slider_saves(self):
        p = self.page()
        p.sld_mult.setValue(25)
        self.assertEqual(self.saved()["mult"], 25)
        self.assertEqual(p.lbl_mult.text(), "25×")

    def test_mv_reflex_need_dlss(self):
        p = self.page()
        self.assertFalse(p.chk_mv.isEnabled() or p.chk_reflex.isEnabled())
        self.assertTrue(p.chk_mv.toolTip())
        p.chk_dlss.setChecked(True)
        self.assertTrue(p.chk_mv.isEnabled() and p.chk_reflex.isEnabled())
        p.chk_mv.setChecked(True)
        p.chk_reflex.setChecked(True)
        s = self.saved()
        self.assertTrue(s["use_mv"] and s["reflex"] and s["dlss"]["enabled"])
        p.chk_dlss.setChecked(False)
        s = self.saved()
        self.assertFalse(s["use_mv"] or s["reflex"] or s["dlss"]["enabled"])
        self.assertFalse(p.chk_mv.isChecked() or p.chk_mv.isEnabled())

    def test_import_valid_and_rejected(self):
        p = self.page()
        good = os.path.join(self.tmp.name, "nvngx_dlss.dll")
        bad = os.path.join(self.tmp.name, "other.dll")
        with open(good, "wb") as f:
            f.write(fake_pe())
        with open(bad, "wb") as f:
            f.write(fake_pe())
        # every known file always has a row saying what it is for and whether it is required
        self.assertEqual(p.table.rowCount(), 4)
        self.assertEqual(p.table.item(0, 3).text(), "Missing (required)")
        self.assertEqual(p.table.item(1, 3).text(), "Missing (required)")      # _nvngx.dll
        self.assertEqual(p.table.item(2, 3).text(), "Not added (optional)")
        self.assertIn("Required", p.table.item(0, 1).text())
        p.import_paths([good])
        self.assertEqual(p.table.rowCount(), 4)
        self.assertEqual(p.table.item(0, 0).text(), "nvngx_dlss.dll")
        self.assertEqual(p.table.item(0, 3).text(), "Installed")
        res = p.import_paths([bad])
        self.assertFalse(res[0]["ok"])
        self.assertEqual(p.table.rowCount(), 5)
        self.assertEqual(p.table.item(4, 3).text(), "Rejected: " + res[0]["problem"])
        self.assertTrue(res[0]["problem"])

    def test_warp_round_trip(self):
        p = self.page()
        p.chk_warp.setChecked(True)
        self.assertTrue(self.saved()["warp"])
        q = self.page()
        self.assertTrue(q.chk_warp.isChecked())

    def test_card_choice_round_trip(self):
        p = self.page()
        p.cmb_fg.setCurrentIndex(2)
        self.assertEqual(self.saved()["fg_pci"], "0000:07:00.0")
        q = self.page()  # keep the page alive: a temporary is deleted before its combo box is read
        self.assertEqual(q.cmb_fg.currentIndex(), 2)

    def test_generator_round_trip(self):
        p = self.page()
        self.assertEqual(p.cmb_gen.currentData(), "builtin")
        p.chk_dlss.setChecked(True)
        p.chk_mv.setChecked(True)
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
        self.assertEqual(self.saved()["generator"], "amd")
        q = self.page()
        self.assertEqual(q.cmb_gen.currentData(), "amd")

    def test_amd_ticks_nothing_and_status_explains(self):
        p = self.page()
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
        self.assertFalse(p.chk_mv.isChecked() or p.chk_dlss.isChecked())
        self.assertIn("motion vectors", p.lbl_status.text())

    def test_slider_disabled_for_amd(self):
        p = self.page()
        p.sld_mult.setValue(5)
        self.assertTrue(p.sld_mult.isEnabled())
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
        self.assertFalse(p.sld_mult.isEnabled())
        self.assertIn("2×", p.sld_mult.toolTip())
        self.assertEqual(p.sld_mult.value(), 5)
        self.assertEqual(self.saved()["mult"], 5)
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("builtin"))
        self.assertTrue(p.sld_mult.isEnabled())

    def test_setup_box_says_one_thing_to_do(self):
        p = self.page()
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
        text = p.lbl_parts.text()
        self.assertNotIn(".dll", text)                    # never a list of file names
        self.assertNotIn(".exe", text)
        if p.btn_parts.isVisibleTo(p):
            self.assertIn("Install missing parts", text)
        with mock.patch("meat3.gui.framegen.framegen.missing_parts", return_value=[]), \
                mock.patch("meat3.gui.framegen.framegen.find_model", return_value=""):
            p.refresh_parts()
            self.assertIn("Proton Experimental", p.lbl_parts.text())
            self.assertTrue(p.btn_proton.isVisibleTo(p))
            self.assertFalse(p.btn_parts.isVisibleTo(p))
        got = []
        p.install_requested.connect(lambda: got.append(1))
        with mock.patch("meat3.gui.framegen.framegen.missing_parts", return_value=["/x"]):
            p.refresh_parts()
            p.btn_parts.click()
        self.assertEqual(got, [1])

    def _amd_page(self, model: str, proton: str):
        """The page on AMD's generator with every other part installed. Returns (page, status text)."""
        patch = lambda n, v: mock.patch("meat3.gui.framegen.framegen." + n, return_value=v)      # noqa: E731
        with patch("missing_parts", []), patch("find_model", model), patch("find_proton", proton):
            p = self.page()
            p.chk_dlss.setChecked(True)
            p.chk_mv.setChecked(True)
            p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
            p.refresh_parts()
            p.refresh_status()
        self.assertEqual((p.settings["generator"], p.settings["use_mv"]), ("amd", True))
        return p, p.lbl_status.text()

    def test_no_model_warning_when_the_model_is_there(self):
        p, status = self._amd_page("/steam/Proton - Experimental/contrib/amdxcffx64.dll", "/steam/Proton - Experimental")
        self.assertNotIn("Proton Experimental", status)
        self.assertFalse(p.btn_proton.isVisibleTo(p))

    def test_model_warning_always_comes_with_its_button(self):
        for model, proton in (("", "/ge"), ("/prefix/amdxcffx64.dll", ""), ("", "")):
            p, status = self._amd_page(model, proton)
            self.assertIn("Proton Experimental", status, (model, proton))
            self.assertTrue(p.btn_proton.isVisibleTo(p), (model, proton))

    def test_small_window_scrolls_instead_of_overlapping(self):
        p = self.page()
        p.cmb_gen.setCurrentIndex(p.cmb_gen.findData("amd"))
        for size in ((1000, 1150), (700, 600), (520, 480)):
            p.resize(*size)
            p.show()
            for _ in range(3):
                self.app.processEvents()
            self.assertEqual(p.height(), size[1])
            rows = [p.cmb_gen, p.chk_enabled, p.cmb_fg]
            for a, b in zip(rows, rows[1:]):
                self.assertLess(a.geometry().bottom(), b.geometry().top(), (size, type(a).__name__))
            self.assertGreaterEqual(p.lbl_parts.height(), p.lbl_parts.heightForWidth(p.lbl_parts.width()), size)
        p.hide()

    def test_cap_and_osd_checkboxes_round_trip(self):
        p = self.page()
        self.assertTrue(p.chk_cap.isChecked())
        self.assertFalse(p.chk_osd.isChecked())
        p.chk_cap.setChecked(False)
        p.chk_osd.setChecked(True)
        s = self.saved()
        self.assertFalse(s["cap_to_refresh"])
        self.assertTrue(s["osd_generated"])
        q = self.page()
        self.assertFalse(q.chk_cap.isChecked())
        self.assertTrue(q.chk_osd.isChecked())


if __name__ == "__main__":
    unittest.main()
