"""Frame generation settings (meat3.core.framegen): defaults, normalise, paths, save/load."""
from __future__ import annotations

import os
import tempfile
import unittest
from unittest import mock

from meat3.core import framegen as fg


class NormaliseTest(unittest.TestCase):
    def test_defaults(self):
        s, w = fg.normalise({})
        self.assertEqual(s, fg.defaults())
        self.assertEqual(w, [])
        self.assertEqual((s["enabled"], s["mult"], s["quality"], s["vrr_off"]), (False, 2, 2, True))
        self.assertEqual(s["dlss"], {"enabled": False})
        self.assertEqual(s["games"], {})

    def test_new_settings(self):
        s = fg.defaults()
        self.assertEqual((s["osd_generated"], s["cap_to_refresh"]), (False, True))
        s, w = fg.normalise({"osd_generated": True, "cap_to_refresh": False})
        self.assertEqual((s["osd_generated"], s["cap_to_refresh"], w), (True, False, []))
        s, w = fg.normalise({"osd_generated": 1, "cap_to_refresh": "no"})
        self.assertEqual((s["osd_generated"], s["cap_to_refresh"]), (False, True))
        self.assertEqual(len(w), 2)

    def test_per_game_override(self):
        s, w = fg.normalise({"games": {"7": {"cap_to_refresh": False, "osd_generated": True}}})
        self.assertEqual(s["games"]["7"], {"cap_to_refresh": False})
        self.assertEqual(len(w), 1)
        self.assertFalse(fg.for_game(s, 7)["cap_to_refresh"])

    def test_clamping(self):
        for raw, want in ((1, 2), (99, 25), (7, 7)):
            self.assertEqual(fg.normalise({"mult": raw})[0]["mult"], want)
        self.assertEqual(fg.normalise({"quality": -3})[0]["quality"], 0)
        self.assertEqual(fg.normalise({"quality": 9})[0]["quality"], 3)

    def test_wrong_type_gets_default_and_warning(self):
        s, w = fg.normalise({"mult": "x", "enabled": 1, "output": 5})
        self.assertEqual((s["mult"], s["enabled"], s["output"]), (2, False, ""))
        self.assertEqual(len(w), 3)

    def test_mv_and_reflex_need_dlss(self):
        s, w = fg.normalise({"use_mv": True, "reflex": True})
        self.assertFalse(s["use_mv"] or s["reflex"])
        self.assertTrue(w)
        s, w = fg.normalise({"use_mv": True, "reflex": True, "dlss": {"enabled": True}})
        self.assertTrue(s["use_mv"] and s["reflex"])
        self.assertEqual(w, [])

    def test_warp_allowed(self):
        self.assertTrue(fg.normalise({"warp": True})[0]["warp"])

    def test_unknown_key_warns(self):
        s, w = fg.normalise({"bogus": 1})
        self.assertNotIn("bogus", s)
        self.assertTrue(any("bogus" in x for x in w))

    def test_per_game_merge(self):
        raw = {"mult": 3, "dlss": {"enabled": True}, "use_mv": True,
               "games": {"1234": {"mult": 4, "title": "Game", "use_mv": False}}}
        s, _ = fg.normalise(raw)
        g = fg.for_game(s, 1234)
        self.assertNotIn("games", g)
        self.assertEqual((g["mult"], g["use_mv"]), (4, False))
        self.assertTrue(g["dlss"]["enabled"])
        o = fg.for_game(s, "999")
        self.assertEqual(o["mult"], 3)
        self.assertTrue(o["use_mv"])
        self.assertNotIn("games", o)

    def test_per_game_dlss_off_drops_mv(self):
        raw = {"dlss": {"enabled": True}, "use_mv": True, "games": {"1": {"dlss": {"enabled": False}}}}
        s, _ = fg.normalise(raw)
        self.assertFalse(fg.for_game(s, "1")["use_mv"])
        self.assertTrue(fg.for_game(s, "2")["use_mv"])

    def test_non_dict(self):
        s, w = fg.normalise([1])
        self.assertEqual(s, fg.defaults())
        self.assertTrue(w)


class PathsTest(unittest.TestCase):
    def test_xdg(self):
        env = {"XDG_CONFIG_HOME": "/c", "XDG_DATA_HOME": "/d", "XDG_STATE_HOME": "/s"}
        with mock.patch.dict(os.environ, env):
            self.assertEqual(fg.config_path(), "/c/meat3/framegen.json")
            self.assertEqual(fg.data_dir(), "/d/meat3")
            self.assertEqual(fg.state_dir(), "/s/meat3")

    def test_defaults_under_home(self):
        with mock.patch.dict(os.environ, {"HOME": "/h"}, clear=True):
            self.assertEqual(fg.config_path(), "/h/.config/meat3/framegen.json")
            self.assertEqual(fg.data_dir(), "/h/.local/share/meat3")
            self.assertEqual(fg.state_dir(), "/h/.local/state/meat3")


class SaveLoadTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def test_round_trip_and_atomic(self):
        p = os.path.join(self.tmp.name, "sub", "framegen.json")
        s, _ = fg.normalise({"enabled": True, "mult": 4, "output": "DP-2", "dlss": {"enabled": True},
                             "use_mv": True, "games": {"7": {"title": "T", "quality": 1}}})
        fg.save(s, p)
        self.assertEqual(os.listdir(os.path.dirname(p)), ["framegen.json"])
        s2, w = fg.load(p)
        self.assertEqual(s2, s)
        self.assertEqual(w, [])

    def test_overwrite_leaves_no_temp(self):
        p = os.path.join(self.tmp.name, "f.json")
        fg.save(fg.defaults(), p)
        fg.save(dict(fg.defaults(), mult=5), p)
        self.assertEqual(os.listdir(self.tmp.name), ["f.json"])
        self.assertEqual(fg.load(p)[0]["mult"], 5)

    def test_load_missing_and_corrupt(self):
        p = os.path.join(self.tmp.name, "none.json")
        self.assertEqual(fg.load(p), (fg.defaults(), []))
        with open(p, "w") as f:
            f.write("{nope")
        s, w = fg.load(p)
        self.assertEqual(s, fg.defaults())
        self.assertTrue(w)


class GeneratorTest(unittest.TestCase):
    def test_default(self):
        self.assertEqual(fg.defaults()["generator"], "builtin")
        self.assertEqual(fg.normalise({})[0]["generator"], "builtin")

    def test_invalid_value(self):
        s, w = fg.normalise({"generator": "nvidia"})
        self.assertEqual(s["generator"], "builtin")
        self.assertEqual(len(w), 1)
        s, w = fg.normalise({"generator": 3})
        self.assertEqual((s["generator"], len(w)), ("builtin", 1))

    def test_amd_without_mv_falls_back(self):
        s, w = fg.normalise({"generator": "amd"})
        self.assertEqual(s["generator"], "builtin")
        self.assertTrue(any("motion vectors" in x and "DLSS" in x for x in w))
        s, w = fg.normalise({"generator": "amd", "dlss": {"enabled": True}})
        self.assertEqual(s["generator"], "builtin")
        self.assertTrue(w)

    def test_amd_with_dlss_and_mv_stays(self):
        s, w = fg.normalise({"generator": "amd", "use_mv": True, "dlss": {"enabled": True}})
        self.assertEqual((s["generator"], w), ("amd", []))

    def test_per_game_override(self):
        raw = {"use_mv": True, "dlss": {"enabled": True}, "games": {"1": {"generator": "amd"}, "2": {"generator": "x"}}}
        s, w = fg.normalise(raw)
        self.assertEqual(s["games"]["1"]["generator"], "amd")
        self.assertNotIn("generator", s["games"]["2"])
        self.assertEqual(len(w), 1)
        self.assertEqual(fg.for_game(s, 1)["generator"], "amd")
        self.assertEqual(fg.for_game(s, 2)["generator"], "builtin")

    def test_per_game_amd_without_mv(self):
        s, w = fg.normalise({"games": {"1": {"generator": "amd"}}})
        self.assertEqual(s["games"]["1"]["generator"], "builtin")
        self.assertTrue(any("game 1" in x and "motion vectors" in x for x in w))

    def test_for_game_falls_back_when_game_drops_mv(self):
        s, _ = fg.normalise({"generator": "amd", "use_mv": True, "dlss": {"enabled": True},
                             "games": {"1": {"use_mv": False}}})
        self.assertEqual(fg.for_game(s, 1)["generator"], "builtin")
        self.assertEqual(fg.for_game(s, 9)["generator"], "amd")

if __name__ == "__main__":
    unittest.main()
