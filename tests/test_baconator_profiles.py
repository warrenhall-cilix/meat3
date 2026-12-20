"""Per-game profiles of Wendy's Double Baconator: validation, the config file's "[process ...]" blocks, the
daemon commands (mock daemon), the scanner's matched profile and the CLI's `profile` command."""
import contextlib
import io
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from meat3 import baconator as cli  # noqa: E402
from meat3.core import baconator as bcn  # noqa: E402
from meat3.core.mockd import MockDaemon  # noqa: E402
from test_baconator import FakeProc  # noqa: E402

DT = {"name": "Darktide", "processes": ["Darktide.exe"], "mode": "mirror", "pattern": "aab"}


def section(text: str, header: str) -> list:
    """The lines of one block of a rendered file, up to the next header."""
    lines = text.splitlines()
    i = lines.index(header)
    out = []
    for ln in lines[i + 1:]:
        if ln.startswith("["):
            break
        out.append(ln)
    return out


class Validate(unittest.TestCase):
    def test_fields_are_normalised(self):
        p = bcn.validate_profile({"name": " Darktide ", "processes": "Darktide.exe, launcher.exe", "mode": "AFR",
                                  "exec": "both", "depth": 3, "enabled": 1})
        self.assertEqual(p, {"name": "Darktide", "processes": ["Darktide.exe", "launcher.exe"], "enabled": True,
                             "mode": "afr", "exec": "both", "depth": "3"})

    def test_defaults_and_removal(self):
        p = bcn.validate_profile({"processes": ["vkcube"], "pace": "off"})
        self.assertEqual(p, {"name": "", "processes": ["vkcube"], "enabled": True, "pace": "off"})
        self.assertNotIn("pace", bcn.validate_profile({"pace": None}, p))     # back to the global setting
        self.assertNotIn("pace", bcn.validate_profile({"pace": ""}, p))

    def test_errors_are_all_named(self):
        with self.assertRaises(ValueError) as e:
            bcn.validate_profile({"processes": ["a/b"], "mode": "turbo", "pattern": "abc", "bogus": 1})
        msg = str(e.exception)
        for word in ("processes:", "mode:", "pattern:", "bogus"):
            self.assertIn(word, msg)
        with self.assertRaises(ValueError):
            bcn.validate_profile({"mode": "afr"})                            # no processes
        with self.assertRaises(ValueError):
            bcn.validate_profile({"processes": []})
        with self.assertRaises(ValueError):
            bcn.validate_profile({"processes": ["x"], "name": "a\nb"})
        with self.assertRaises(ValueError):
            bcn.validate_profile("afr")

    def test_keys(self):
        self.assertEqual(bcn.profile_key(1361210), "1361210")
        self.assertEqual(bcn.profile_key(" Game.exe "), "Game.exe")
        for bad in ("", "a]b", "x\n", "../x", None, True, "a" * 65):
            with self.assertRaises(ValueError):
                bcn.profile_key(bad)

    def test_a_bad_stored_profile_is_left_out_whole(self):
        problems = []
        out = bcn.normalise_profiles({"profiles": {"1": DT, "2": {"processes": ["x"], "mode": "warp"},
                                                   "a]b": DT}}, problems)
        self.assertEqual(list(out), ["1"])
        self.assertEqual(len(problems), 2)
        self.assertEqual(bcn.normalise_profiles({"profiles": "x"}), {})
        self.assertEqual(bcn.normalise_profiles(None), {})

    def test_a_setting_this_version_does_not_know_is_left_out_alone(self):
        # a profile saved by a newer meat3d (review F14): the unknown key goes, the profile (and its dep_profile) stays
        problems = []
        out = bcn.normalise_profiles({"profiles": {"1": {**DT, "warp_drive": "on"}}}, problems)
        self.assertEqual(out["1"], bcn.validate_profile(DT))
        self.assertEqual(len(problems), 1)
        self.assertIn("warp_drive", problems[0])


class Render(unittest.TestCase):
    def test_no_profiles_writes_no_sections(self):
        self.assertNotIn("[", bcn.render_conf({}))

    def test_blocks(self):
        s = bcn.normalise({"mode": "afr", "games": ["Other.exe"]})
        s["profiles"] = {"1361210": DT,
                         "vkcube": {"processes": ["vkcube"], "enabled": False, "mode": "afr"},
                         "Game.exe": {"processes": ["Game.exe"], "mode": "off"},
                         "x.exe": {"processes": ["x.exe"], "hud": "off", "depth": "auto", "latency": "low"}}
        text = bcn.render_conf(s)
        lines = text.splitlines()
        self.assertEqual(lines[-1], "[all]")
        # the global block stays first and whole
        self.assertLess(lines.index("WDB_MODE=afr"), lines.index("[process Darktide.exe]"))
        self.assertEqual(section(text, "[process Darktide.exe]"),
                         ["WDB_PROCESS=Darktide.exe", "WDB_MODE=mirror", "WDB_AFR_PATTERN=aab", "# profile Game.exe"])
        self.assertEqual(section(text, "[process vkcube]")[:2], ["WDB_MODE=off", "WDB_HUD=0"])
        self.assertEqual(section(text, "[process Game.exe]")[:2], ["WDB_MODE=off", "WDB_HUD=0"])
        self.assertEqual(section(text, "[process x.exe]")[:4],
                         ["WDB_PROCESS=x.exe", "WDB_HUD=0", "WDB_AFR_DEPTH=", "WDB_AFR_LATENCY=low"])
        # every knob a block writes is one a file accepted only via an unmapped owner may set (config.cpp allowlist)
        allowed = Path(ROOT, "wdb/src/common/config.cpp").read_text()
        for ln in lines:
            if ln.split("=")[0] in bcn.PENDING_LAYER_KNOBS:
                continue        # meat3/core/baconator.py PENDING_LAYER_KNOBS: not in this tree's layer yet
            if ln.startswith("WDB_"):
                self.assertIn('"' + ln.split("=")[0] + '"', allowed.split("BEGIN unmapped-file knobs")[1]
                              .split("END unmapped-file knobs")[0], ln)

    def test_match_profile_takes_the_last_block(self):
        profiles = {"a": {"processes": ["Game.exe"]}, "b": {"processes": ["game.EXE", "x"]}, "c": {"processes": ["y"]}}
        self.assertEqual(bcn.match_profile(profiles, ["/x/wine64-preloader", "Z:\\G\\GAME.exe"]), "b")
        self.assertEqual(bcn.match_profile(profiles, ["/usr/bin/vkcube"]), "")
        self.assertEqual(bcn.match_profile({}, ["/usr/bin/vkcube"]), "")


class MockCommands(unittest.TestCase):
    def setUp(self):
        self.d = MockDaemon(None)

    def test_set_list_del(self):
        req = {"cmd": "baconator_profile_set", "key": "1091620",
               "profile": {"name": "Cyberpunk 2077", "processes": ["Cyberpunk2077.exe"], "mode": "mirror"}}
        r = self.d.handle(req)
        self.assertFalse(r["ok"])                                   # the Experimental notice first
        self.assertIn("experimental", r["msg"])
        self.d.handle({"cmd": "experimental_set", "settings": {"experimental.accepted": True}})
        r = self.d.handle(req)
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["profiles"]["1091620"]["mode"], "mirror")
        self.assertEqual(r["games"][0]["profile"], "1091620")      # the running game shows the profile it matched
        self.assertEqual(r["settings"], bcn.DEFAULTS)              # the global settings are untouched
        r = self.d.handle({"cmd": "baconator_profile_set", "key": "1091620", "profile": {"mode": None, "pace": "off"}})
        self.assertEqual(r["profiles"]["1091620"],
                         {"name": "Cyberpunk 2077", "processes": ["Cyberpunk2077.exe"], "enabled": True, "pace": "off"})
        r = self.d.handle({"cmd": "baconator_profile_set", "key": "1091620", "profile": {"mode": "warp"}})
        self.assertFalse(r["ok"])
        self.assertEqual(set(self.d.handle({"cmd": "baconator_profile_list"})["profiles"]), {"1091620"})
        r = self.d.handle({"cmd": "baconator_profile_del", "key": "1091620"})
        self.assertTrue(r["ok"])
        self.assertEqual(r["games"][0]["profile"], "")
        self.assertFalse(self.d.handle({"cmd": "baconator_profile_del", "key": "1091620"})["ok"])
        self.assertFalse(self.d.handle({"cmd": "baconator_profile_set", "key": "a/b", "profile": DT})["ok"])


class ScannerProfile(unittest.TestCase):
    ENV = b"WDB_ENABLE=1\0WDB_CONFIG=" + bcn.CONFIG_FILE.encode() + b"\0"

    def setUp(self):
        self.fp = FakeProc()
        self.sc = bcn.Scanner(self.fp.proc, clock=lambda: 100.0, self_pid=1)
        self.sc.hz = 100
        self.addCleanup(self.fp.cleanup)
        self.addCleanup(self.sc.close)

    def test_profile_is_reported_and_its_processes_pass_the_filter(self):
        self.sc.filter_games = ["Other.exe"]
        self.sc.profiles = {"1361210": {"processes": ["Darktide.exe"], "enabled": True}}
        self.fp.add(1600, env=self.ENV, argv0=b"C:\\Games\\Darktide.exe")
        self.fp.add(1601, env=self.ENV, argv0=b"C:\\Games\\Other.exe")
        self.fp.add(1602, env=b"WDB_ENABLE=1\0WDB_CONFIG=/home/u/own.conf\0", argv0=b"C:\\Games\\Darktide.exe")
        games = {g["pid"]: g for g in self.sc.poll()}
        self.assertEqual(games[1600]["profile"], "1361210")      # filtered in by its own block's WDB_PROCESS
        self.assertEqual(games[1601]["profile"], "")
        self.assertEqual(games[1602]["profile"], "")             # not meat3's file: no profile of ours applies


class Cli(unittest.TestCase):
    def setUp(self):
        self.d = MockDaemon(None)
        self.d.handle({"cmd": "experimental_set", "settings": {"experimental.accepted": True}})
        self.sent = []

        def call(_path, req):
            self.sent.append(req)
            return self.d.handle(req)
        self._orig = cli.call
        cli.call = call
        self.addCleanup(setattr, cli, "call", self._orig)
        game = SimpleNamespace(appid="1361210", name="Warhammer 40,000: Darktide", exe_names=["Darktide.exe"])
        self._scan = cli.steamlib.scan
        cli.steamlib.scan = lambda: SimpleNamespace(games=[game], roots=["/s"], libraries=["/s"], problems=[])
        self.addCleanup(setattr, cli.steamlib, "scan", self._scan)

    def run_cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                rc = cli.main(["--socket", "/nonexistent", *argv])
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue(), err.getvalue()

    def test_status_shows_profiles_and_the_matched_one(self):
        self.d.handle({"cmd": "baconator_profile_set", "key": "1091620",
                       "profile": {"name": "Cyberpunk 2077", "processes": ["Cyberpunk2077.exe"], "mode": "mirror"}})
        text = "\n".join(t for _s, t in cli.status_lines(self.d.handle({"cmd": "baconator_get"})))
        self.assertIn("Profiles", text)
        self.assertIn("mode=mirror", text)
        self.assertIn("Profile", cli.GAME_COLS[-1][0])
        row = cli.game_row({"exe": "x", "profile": "1091620"})
        self.assertTrue(row.endswith("1091620"), row)
        self.assertTrue(cli.game_row({"exe": "x"}).endswith("global"))
        hostile = cli.profile_text("k", {"name": "\x1b[31m", "processes": [1, "\x1b"], "mode": "\x1b[2J"})
        self.assertNotIn("\x1b", hostile)

    def test_parse(self):
        self.assertEqual(cli.parse_profile(["mode=afr", "enabled=no", "processes=A.exe, B.exe", "pace=global"]),
                         {"mode": "afr", "enabled": False, "processes": ["A.exe", "B.exe"], "pace": None})
        with self.assertRaises(ValueError):
            cli.parse_profile(["mode"])

    def test_set_by_steam_name_list_and_rm(self):
        rc, out, err = self.run_cli("profile", "list")
        self.assertEqual(rc, 0)
        self.assertIn("no per-game profiles", out)
        rc, out, err = self.run_cli("profile", "set", "darktide", "mode=mirror", "pattern=aab")
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.sent[-1]["key"], "1361210")
        self.assertEqual(self.sent[-1]["profile"]["processes"], ["Darktide.exe"])
        self.assertEqual(self.sent[-1]["profile"]["name"], "Warhammer 40,000: Darktide")
        rc, out, _ = self.run_cli("profile", "list")
        self.assertIn("1361210", out)
        self.assertIn("mode=mirror, pattern=aab", out)
        # an existing key: only the patch is sent
        rc, out, err = self.run_cli("profile", "set", "1361210", "pattern=global")
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.sent[-1]["profile"], {"pattern": None})
        rc, out, err = self.run_cli("profile", "rm", "1361210")
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.sent[-1], {"cmd": "baconator_profile_del", "key": "1361210"})

    def test_set_by_exe_name_and_refusals(self):
        rc, out, err = self.run_cli("profile", "set", "vkcube", "mode=afr", "exec=both")
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.sent[-1]["profile"]["processes"], ["vkcube"])
        rc, _, err = self.run_cli("profile", "set", "vkcube", "mode=warp")
        self.assertEqual(rc, 1)
        self.assertIn("mode", err)
        rc, _, err = self.run_cli("profile", "set")
        self.assertEqual(rc, 2)
        rc, _, err = self.run_cli("profile", "set", "a/b")
        self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
