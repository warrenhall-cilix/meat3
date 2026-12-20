"""meat3-baconator games / add-game: against a fake daemon socket and a fake Steam library under a redirected HOME."""
import json
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))

from test_baconator_cli import Base, run  # noqa: E402


class SteamCli(Base):
    def setUp(self):
        super().setUp()
        self.home = Path(self.tmp) / "home"
        apps = self.home / ".local/share/Steam/steamapps"
        for appid, name, inst, exe in (("1", "Space Game", "SG", "SpaceGame.exe"), ("2", "Space Racer", "SR", "Racer.exe"),
                                       ("3", "Bad Name", "BN", "Bäd.exe")):
            apps.mkdir(parents=True, exist_ok=True)
            (apps / f"appmanifest_{appid}.acf").write_text(
                '"AppState" { "appid" "%s" "name" "%s" "installdir" "%s" }' % (appid, name, inst))
            f = apps / "common" / inst / exe
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_bytes(b"MZ" + b"\0" * 10)
        p = mock.patch.dict(os.environ, {"HOME": str(self.home)})
        p.start()
        self.addCleanup(p.stop)

    def test_games_text_and_json(self):
        rc, out, _ = run(self.sock, "games")
        self.assertEqual(rc, 0)
        self.assertIn("SpaceGame.exe", out)
        self.assertIn("3 game(s)", out)
        rc, out, _ = run(self.sock, "games", "--json")
        d = json.loads(out)
        by = {g["appid"]: g for g in d["games"]}
        self.assertEqual(by["1"]["executables"], ["SpaceGame.exe"])
        self.assertEqual(by["1"]["problem"], "")
        self.assertIn("process name", by["3"]["problem"])

    def test_games_without_steam(self):
        with mock.patch.dict(os.environ, {"HOME": str(Path(self.tmp) / "none")}):
            rc, out, _ = run(self.sock, "games")
        self.assertEqual(rc, 0)
        self.assertIn("no Steam library", out)

    def test_add_game_by_name_and_id(self):
        rc, out, err = run(self.sock, "add-game", "Space", "Game")
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.d.body["settings"]["games"], ["Game.exe", "SpaceGame.exe"])
        rc, out, _ = run(self.sock, "add-game", "2")
        self.assertEqual(self.d.body["settings"]["games"], ["Game.exe", "SpaceGame.exe", "Racer.exe"])
        rc, out, _ = run(self.sock, "add-game", "1")
        self.assertEqual((rc, "already" in out), (0, True))

    def test_add_game_ambiguous_missing_and_refused(self):
        rc, _, err = run(self.sock, "add-game", "space")
        self.assertEqual(rc, 1)
        self.assertIn("matches 2 games", err)
        rc, _, err = run(self.sock, "add-game", "nothing here")
        self.assertEqual(rc, 1)
        rc, _, err = run(self.sock, "add-game", "Bad Name")             # the daemon's rule is the CLI's rule
        self.assertEqual((rc, self.d.body["settings"]["games"]), (1, ["Game.exe"]))


if __name__ == "__main__":
    unittest.main()
