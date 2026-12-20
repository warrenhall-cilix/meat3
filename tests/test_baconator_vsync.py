"""Ruling 55: the vsync setting (WDB_VSYNC) through the settings, the generated configuration, per-game profiles and the
CLI; the layer's MIRROR_VSYNC line is documented in wdb/docs/MIRROR_LOG_FORMAT.md."""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from meat3 import baconator as cli  # noqa: E402
from meat3.core import baconator as bcn  # noqa: E402
from meat3.core import config as cfg  # noqa: E402


class VsyncSetting(unittest.TestCase):
    def test_default_is_app_and_writes_nothing(self):
        self.assertEqual(bcn.DEFAULTS["vsync"], "app")
        self.assertEqual(cfg.DEFAULTS["baconator"]["vsync"], "app")
        self.assertEqual(bcn.VSYNCS, ("app", "off", "on"))
        self.assertNotIn("WDB_VSYNC", bcn.render_conf(bcn.validate({})))
        self.assertNotIn("WDB_VSYNC", bcn.render_conf(bcn.validate({"vsync": "app"})))

    def test_off_and_on_are_written(self):
        for v in ("off", "on", "OFF", " On "):
            s = bcn.validate({"vsync": v})
            self.assertEqual(s["vsync"], v.strip().lower())
            self.assertIn(f"WDB_VSYNC={v.strip().lower()}", bcn.render_conf(s).splitlines())

    def test_bad_values_are_refused(self):
        for v in ("yes", "1", "", None, True, "immediate", "fifo"):
            with self.assertRaises(ValueError, msg=repr(v)):
                bcn.validate({"vsync": v})

    def test_own_knob_not_extra(self):
        self.assertIn("WDB_VSYNC", bcn.OWN_KNOBS)
        with self.assertRaises(ValueError):
            bcn.validate({"extra": ["WDB_VSYNC=off"]})

    def test_profile(self):
        prof = bcn.validate_profile({"processes": ["G.exe"], "vsync": "on"})
        self.assertEqual(prof["vsync"], "on")
        s = dict(bcn.validate({"vsync": "off"}), profiles={"G": prof})
        lines = bcn.render_conf(s).splitlines()
        self.assertIn("WDB_VSYNC=off", lines)                 # the global setting
        block = lines[lines.index("[process G.exe]"):]
        self.assertIn("WDB_VSYNC=on", block)                  # the game's own
        # a profile at app overrides a global off: the line is written in the block
        prof = bcn.validate_profile({"processes": ["G.exe"], "vsync": "app"})
        block = bcn.profile_block("G", prof)
        self.assertIn("WDB_VSYNC=app", block)
        cleared = bcn.validate_profile({"vsync": None}, dict(prof))
        self.assertNotIn("vsync", cleared)
        with self.assertRaises(ValueError):
            bcn.validate_profile({"processes": ["G.exe"], "vsync": "maybe"})

    def test_cli_words_and_status(self):
        self.assertEqual(cli.parse_settings(["vsync=off"]), {"vsync": "off"})
        self.assertEqual(cli.parse_profile(["vsync=on"]), {"vsync": "on"})
        self.assertEqual(cli.parse_profile(["vsync=global"]), {"vsync": None})
        body = {"switch": {"on": False}, "settings": bcn.validate({"vsync": "off"})}
        text = "\n".join(t for _s, t in cli.status_lines(body))
        self.assertRegex(text, r"\n    vsync +off\n")
        self.assertIn("vsync=on", cli.profile_text("G", {"processes": ["G.exe"], "vsync": "on"}))


if __name__ == "__main__":
    unittest.main()
