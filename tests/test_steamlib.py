"""meat3.osd.steamlib: the KeyValues parser, library discovery and executable guessing, on fake trees in a temp dir."""
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from meat3.osd import steamlib as sl  # noqa: E402


def manifest(appid, name, installdir, size=1000, last=0):
    return (f'"AppState"\n{{\n\t"appid"\t\t"{appid}"\n\t"Universe"\t\t"1"\n\t"name"\t\t"{name}"\n'
            f'\t"installdir"\t\t"{installdir}"\n\t"SizeOnDisk"\t\t"{size}"\n\t"LastPlayed"\t\t"{last}"\n}}\n')


def write(path, data=b"", mode=None):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data if isinstance(data, bytes) else data.encode())
    if mode is not None:
        path.chmod(mode)
    return path


class KeyValues(unittest.TestCase):
    def test_nested_and_escapes(self):
        p: list = []
        d = sl.parse_kv('// c\n"Root" { "A" "x\\"y\\\\z\\n" "Sub" { "k" "v" } bare value\n"B"\t\t"2" }', p)
        self.assertEqual(d["root"]["a"], 'x"y\\z\n')
        self.assertEqual(d["root"]["sub"], {"k": "v"})
        self.assertEqual(d["root"]["bare"], "value")
        self.assertEqual(d["root"]["b"], "2")
        self.assertEqual(p, [])

    def test_bom_and_odd_whitespace(self):
        d = sl.parse_kv('﻿\r\n  "a"\r\n\r\n   "1"\t\n"b"   {\r\n"c" "2"}', [])
        self.assertEqual(d, {"a": "1", "b": {"c": "2"}})

    def test_malformed_never_raises(self):
        for text in ('"a" {', '"a"', '}', '{{{', '"a" "b" } "c" "d"', '"unterminated', '"a" { "b" { "c"',
                     '{ "a" "b" }', "", "\x00\x01 \x02", '"k" "v" "k" "w"', "{" * 500 + "}" * 500,
                     '"a" "' + "\\" , 12345, None):
            problems: list = []
            sl.parse_kv(text, problems)         # must not raise
        p: list = []
        d = sl.parse_kv('"a" "b" } "c" "d"', p)
        self.assertEqual(d, {"a": "b", "c": "d"})
        self.assertTrue(p)
        self.assertEqual(sl.parse_kv('"k" "v" "k" "w"')["k"], "w")

    def test_deep_nesting_is_bounded(self):
        p: list = []
        sl.parse_kv('"a" {' * 200, p)
        self.assertTrue(any("deep" in x for x in p))


class FakeSteam(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="steamlib-"))
        self.home = self.tmp / "home"
        self.root = self.home / ".local" / "share" / "Steam"
        (self.root / "steamapps" / "common").mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def game(self, lib, appid, name, installdir, files, **kw):
        write(Path(lib) / "steamapps" / f"appmanifest_{appid}.acf", manifest(appid, name, installdir, **kw))
        for rel, data in files.items():
            write(Path(lib) / "steamapps" / "common" / installdir / rel, data)

    def test_empty_when_no_steam(self):
        r = sl.scan(str(self.tmp / "nothing"))
        self.assertEqual((r.roots, r.libraries, r.games), ([], [], []))

    def test_roots_dedup_symlinks(self):
        (self.home / ".steam").mkdir()
        os.symlink(self.root, self.home / ".steam" / "steam")
        os.symlink(self.root, self.home / ".steam" / "root")
        self.assertEqual(sl.find_roots(str(self.home)), [os.path.realpath(self.root)])

    def test_flatpak_root(self):
        fp = self.home / ".var/app/com.valvesoftware.Steam/.local/share/Steam"
        (fp / "steamapps").mkdir(parents=True)
        self.assertIn(os.path.realpath(fp), sl.find_roots(str(self.home)))

    def test_lists_games_with_windows_exes(self):
        self.game(self.root, "1234", "Space Game", "SpaceGame",
                  {"SpaceGame.exe": b"M" * 5000, "UnityCrashHandler64.exe": b"M" * 9000, "unins000.exe": b"M" * 99,
                   "Launcher.exe": b"M" * 100, "SpaceGame/Binaries/Win64/SpaceGame-Win64-Shipping.exe": b"M" * 90000,
                   "a/b/c/d/Deep.exe": b"M" * 1, "readme.txt": b"hi"}, size=4242, last=1700000000)
        r = sl.scan(str(self.home))
        self.assertEqual(len(r.games), 1)
        g = r.games[0]
        self.assertEqual((g.appid, g.name, g.size, g.last_played, g.kind), ("1234", "Space Game", 4242, 1700000000, "windows"))
        self.assertEqual(g.exe_names, ["SpaceGame-Win64-Shipping.exe", "SpaceGame.exe"])     # real UE layout (depth 3), junk and too-deep out

    def test_native_elf_games(self):
        self.game(self.root, "7", "Native", "Native",
                  {"bin/native": b"\x7fELF" + b"\0" * 100, "native.sh": b"#!/bin/sh\n", "lib/libx.so": b"\x7fELF",
                   "data.bin": b"\x7fELF", "crashhandler": b"\x7fELF" + b"\0" * 500})
        for rel in ("bin/native", "native.sh", "lib/libx.so", "crashhandler"):
            (self.root / "steamapps/common/Native" / rel).chmod(0o755)
        g = sl.scan(str(self.home)).games[0]
        self.assertEqual((g.kind, g.exe_names), ("native", ["native"]))

    def test_libraryfolders_old_and_new_format(self):
        lib2 = self.tmp / "lib2"
        lib3 = self.tmp / "lib3"
        for lib in (lib2, lib3):
            (lib / "steamapps").mkdir(parents=True)
        self.game(lib2, "2", "Two", "Two", {"Two.exe": b"M"})
        self.game(lib3, "3", "Three", "Three", {"Three.exe": b"M"})
        write(self.root / "steamapps/libraryfolders.vdf",
              f'"libraryfolders"\n{{\n"0" {{ "path" "{self.root}" "apps" {{ "1" "5" }} }}\n"1" {{ "path" "{lib2}" }}\n'
              f'"2" "{lib3}"\n"3" {{ "path" "/does/not/exist" }}\n"contentstatsid" "123"\n}}\n')
        r = sl.scan(str(self.home))
        self.assertEqual([g.name for g in r.games], ["Three", "Two"])
        self.assertEqual(len(r.libraries), 3)
        self.assertTrue(any("/does/not/exist" in p for p in r.problems))

    def test_malformed_files_are_skipped_and_reported(self):
        self.game(self.root, "10", "Good", "Good", {"Good.exe": b"M"})
        apps = self.root / "steamapps"
        write(apps / "appmanifest_11.acf", '"AppState" { "appid" "11" "name" ')            # truncated, no installdir
        write(apps / "appmanifest_12.acf", b"\xff\xfe\x00garbage")
        write(apps / "appmanifest_13.acf", "")
        write(apps / "appmanifest_14.acf", '"AppState" { "appid" "x" "installdir" "Y" }')
        write(apps / "libraryfolders.vdf", "}}} not vdf {{{")
        r = sl.scan(str(self.home))
        self.assertEqual([g.name for g in r.games], ["Good"])
        self.assertGreaterEqual(len([p for p in r.problems if "appmanifest" in p]), 3)

    def test_tools_and_runtimes_skipped(self):
        self.game(self.root, "228980", "Steamworks Common Redistributables", "Steamworks Shared", {"a.exe": b"M"})
        self.game(self.root, "1493710", "Proton Experimental", "Proton - Experimental", {"proton": b"M"})
        self.game(self.root, "1628350", "Steam Linux Runtime 3.0 (sniper)", "SteamLinuxRuntime_sniper", {})
        self.game(self.root, "999", "Some Redistributable Pack", "R", {})
        self.game(self.root, "100", "Real Game", "RealGame", {"Real.exe": b"M"})
        r = sl.scan(str(self.home))
        self.assertEqual([g.name for g in r.games], ["Real Game"])
        self.assertEqual({s[0] for s in r.skipped}, {"228980", "1493710", "1628350", "999"})

    def test_installdir_escape_and_symlinks_are_not_followed(self):
        outside = self.tmp / "outside"
        write(outside / "Secret.exe", b"M" * 10)
        self.game(self.root, "20", "Escape", "../../../../outside", {})
        self.game(self.root, "21", "Linked", "Linked", {"Real.exe": b"M"})
        common = self.root / "steamapps/common"
        os.symlink(outside, common / "Linked" / "evil")
        os.symlink(outside / "Secret.exe", common / "Linked" / "Link.exe")
        os.symlink(outside, common / "LinkedDir")
        self.game(self.root, "22", "DirLink", "LinkedDir", {})
        by = {g.appid: g for g in sl.scan(str(self.home)).games}
        self.assertEqual(by["20"].path, "")
        self.assertEqual(by["20"].exes, [])
        self.assertEqual(by["21"].exe_names, ["Real.exe"])
        self.assertEqual(by["22"].exes, [])

    def test_game_names_that_start_with_helper_words_are_kept(self):
        for n in ("Crashday", "Crash Drive 2", "PatchQuest", "Updated", "Configurator", "Reporter", "Cefalu", "ProtonGame"):
            self.assertIsNone(sl.NOT_EXE_RE.search(n), n)
        for n in ("unins000", "UnityCrashHandler64", "DarktideLauncher", "crashpad_handler", "EasyAntiCheat_Setup",
                  "vc_redist.x64".split(".")[0], "Launcher", "setup", "CrashReporter", "cefsubprocess"):
            self.assertTrue(sl.NOT_EXE_RE.search(n), n)

    def test_native_and_windows_both_offered(self):
        self.game(self.root, "5", "Both", "Both", {"Game.exe": b"M" * 10, "bin/game": b"\x7fELF" + b"\0" * 100})
        (self.root / "steamapps/common/Both/bin/game").chmod(0o755)
        g = sl.scan(str(self.home)).games[0]
        self.assertEqual(g.exe_names, ["Game.exe", "game"])

    def test_wide_top_level_still_finds_exe(self):
        d = self.root / "steamapps/common/Wide"
        d.mkdir(parents=True)
        for i in range(700):
            write(d / f"a{i:03d}.pak", b"x")
        write(d / "Wide.exe", b"M")
        self.assertEqual([e.name for e in sl.guess_executables(str(d))], ["Wide.exe"])

    def test_conditional_suffix(self):
        p: list = []
        self.assertEqual(sl.parse_kv('"a" { "x" "1" [$WIN32] "y" "2" }', p), {"a": {"x": "1", "y": "2"}})
        self.assertTrue(p)

    def test_bounded_work(self):
        d = self.root / "steamapps/common/Big"
        d.mkdir(parents=True)
        for i in range(200):
            write(d / f"f{i:03d}.txt", b"x")
        for i in range(200):
            write(d / "sub" / f"g{i:03d}.txt", b"x")
        write(d / "sub" / "zz.exe", b"M")              # below the top level, after 200 files: a budget of 50 never reaches it
        self.assertEqual(sl.guess_executables(str(d), max_files=50), [])
        self.assertEqual([e.name for e in sl.guess_executables(str(d))], ["zz.exe"])

    def test_nothing_is_written(self):
        self.game(self.root, "1", "A", "A", {"A.exe": b"M"})
        def snap():
            return sorted((str(p), p.stat().st_mtime_ns) for p in self.tmp.rglob("*"))
        before = snap()
        sl.scan(str(self.home))
        self.assertEqual(before, snap())

    def test_resolve(self):
        self.game(self.root, "1", "Euro Truck Simulator 2", "ets2", {})
        self.game(self.root, "2", "Truck Racing", "tr", {})
        self.game(self.root, "3", "Euro Truck", "et", {})
        games = sl.scan(str(self.home)).games
        self.assertEqual([g.appid for g in sl.resolve(games, "1")], ["1"])
        self.assertEqual([g.appid for g in sl.resolve(games, "euro truck")], ["3"])          # exact name beats substring
        self.assertEqual(len(sl.resolve(games, "truck")), 3)
        self.assertEqual(sl.resolve(games, "nope"), [])
        self.assertEqual(sl.resolve(games, ""), [])


if __name__ == "__main__":
    unittest.main()
