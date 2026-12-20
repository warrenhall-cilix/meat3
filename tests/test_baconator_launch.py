"""The launch-options / session-file helper of Wendy's Double Baconator (meat3.osd.baconator)."""
from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from meat3.osd import baconator


class LaunchOptionsTest(unittest.TestCase):
    def test_fixed_line(self):
        self.assertEqual(baconator.launch_options("/tmp/meat3/wdb.conf"),
                         "WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%")
        self.assertEqual(baconator.launch_options(), baconator.launch_options(baconator.DEFAULT_CONFIG_FILE))

    def test_hostile_paths_refused(self):
        for bad in ("", "/tmp/a b", "/tmp/a'b", '/tmp/a"b', "/tmp/$HOME", "/tmp/`x`", "/tmp/a\\b", "/tmp/a\nb", "/tmp/a#b"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                baconator.launch_options(bad)


class SessionFileTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        p = mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp.name})
        p.start()
        self.addCleanup(p.stop)

    def test_env_file_follows_xdg(self):
        self.assertEqual(baconator.env_file(), Path(self.tmp.name) / "environment.d" / "90-meat3-baconator.conf")

    def test_round_trip(self):
        self.assertFalse(baconator.global_enabled())
        p = baconator.set_global(True, "/tmp/meat3/wdb.conf")
        self.assertTrue(baconator.global_enabled())
        lines = p.read_text().splitlines()
        self.assertTrue(lines[0].startswith("#"))
        self.assertEqual(lines[1:], ["WDB_ENABLE=1", "WDB_CONFIG=/tmp/meat3/wdb.conf"])
        self.assertFalse(list(p.parent.glob("*.tmp")))           # the atomic write left nothing behind
        baconator.set_global(False)
        self.assertFalse(baconator.global_enabled())
        baconator.set_global(False)                              # removing twice is not an error

    def test_bad_path_writes_nothing(self):
        with self.assertRaises(ValueError):
            baconator.set_global(True, "/tmp/with space/wdb.conf")
        self.assertFalse(baconator.global_enabled())
        self.assertFalse(baconator.env_file().parent.exists())

    def test_rewrite_replaces(self):
        baconator.set_global(True, "/tmp/meat3/wdb.conf")
        baconator.set_global(True, "/tmp/meat3/other.conf")
        self.assertIn("WDB_CONFIG=/tmp/meat3/other.conf", baconator.env_file().read_text())


    def test_drop_if_unlisted(self):
        # the rule the GUI and the CLI share: an accepted empty games list removes the session file
        baconator.set_global(True, "/tmp/meat3/wdb.conf")
        self.assertFalse(baconator.drop_if_unlisted({"games": ["Game.exe"]}))
        self.assertFalse(baconator.drop_if_unlisted({"mode": "afr"}))        # games not part of the change
        self.assertFalse(baconator.drop_if_unlisted(None))
        self.assertTrue(baconator.global_enabled())
        self.assertTrue(baconator.drop_if_unlisted({"games": []}))
        self.assertFalse(baconator.global_enabled())
        self.assertFalse(baconator.drop_if_unlisted({"games": []}))          # nothing left to remove

if __name__ == "__main__":
    unittest.main()
