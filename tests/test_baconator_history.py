"""Rulings 66 and 68.10: the history setting (WDB_AFR_HISTORY=sync|own|own_pairs) through the settings, the generated configuration, per-game
profiles and the CLI; the layer's AFR_DEP_OWN line is documented in wdb/docs/MIRROR_LOG_FORMAT.md."""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from meat3 import baconator as cli  # noqa: E402
from meat3.core import baconator as bcn  # noqa: E402
from meat3.core import config as cfg  # noqa: E402


class HistorySetting(unittest.TestCase):
    def test_default_writes_nothing(self):
        self.assertEqual(bcn.DEFAULTS["history"], "sync")
        self.assertEqual(cfg.DEFAULTS["baconator"]["history"], "sync")
        self.assertEqual(bcn.HISTORIES, ("sync", "own", "own_pairs"))
        self.assertNotIn("WDB_AFR_HISTORY", bcn.render_conf(bcn.validate({})))
        self.assertNotIn("WDB_AFR_HISTORY", bcn.render_conf(bcn.validate({"history": "sync"})))

    def test_own_is_written(self):
        for v in ("own", " OWN "):
            s = bcn.validate({"history": v})
            self.assertEqual(s["history"], "own")
            self.assertIn("WDB_AFR_HISTORY=own", bcn.render_conf(s).splitlines())
        for v in ("both", "", 1, None):
            with self.assertRaises(ValueError):
                bcn.validate({"history": v})

    def test_own_pairs_is_written(self):
        """Ruling 68.10: own_pairs is a third value, written as such; own keeps its meaning."""
        for v in ("own_pairs", " Own_Pairs "):
            s = bcn.validate({"history": v})
            self.assertEqual(s["history"], "own_pairs")
            self.assertIn("WDB_AFR_HISTORY=own_pairs", bcn.render_conf(s).splitlines())
        self.assertIn("WDB_AFR_HISTORY=own", bcn.render_conf(bcn.validate({"history": "own"})).splitlines())
        for v in ("own_pair", "pairs", "own pairs"):
            with self.assertRaises(ValueError):
                bcn.validate({"history": v})
        prof = bcn.validate_profile({"processes": ["G.exe"], "history": "own_pairs"})
        self.assertIn("WDB_AFR_HISTORY=own_pairs", bcn.render_conf(dict(bcn.validate({}), profiles={"G": prof})))
        self.assertEqual(cli.parse_settings(["history=own_pairs"]), {"history": "own_pairs"})
        body = {"switch": {"on": False}, "settings": bcn.validate({"history": "own_pairs"})}
        self.assertRegex("\n".join(t for _s, t in cli.status_lines(body)), r"\n    history +own_pairs\n")

    def test_own_knob_not_through_extra(self):
        self.assertIn("WDB_AFR_HISTORY", bcn.OWN_KNOBS)
        with self.assertRaises(ValueError):
            bcn.validate({"extra": ["WDB_AFR_HISTORY=own"]})

    def test_per_game(self):
        prof = bcn.validate_profile({"processes": ["G.exe"], "history": "own"})
        self.assertEqual(prof["history"], "own")
        s = dict(bcn.validate({}), profiles={"G": prof})
        text = bcn.render_conf(s)
        block = text[text.index("[process"):]
        self.assertIn("WDB_AFR_HISTORY=own", block)
        self.assertNotIn("WDB_AFR_HISTORY", text[:text.index("[process")])
        cleared = bcn.validate_profile({"history": None}, dict(prof))
        self.assertNotIn("history", cleared)
        with self.assertRaises(ValueError):
            bcn.validate_profile({"processes": ["G.exe"], "history": "maybe"})

    def test_cli_words_and_status(self):
        self.assertEqual(cli.parse_settings(["history=own"]), {"history": "own"})
        self.assertEqual(cli.parse_profile(["history=own"]), {"history": "own"})
        self.assertEqual(cli.parse_profile(["history=global"]), {"history": None})
        body = {"switch": {"on": False}, "settings": bcn.validate({"history": "own"})}
        text = "\n".join(t for _s, t in cli.status_lines(body))
        self.assertRegex(text, r"\n    history +own\n")
        self.assertIn("history=own", cli.profile_text("G", {"processes": ["G.exe"], "history": "own"}))


if __name__ == "__main__":
    unittest.main()
