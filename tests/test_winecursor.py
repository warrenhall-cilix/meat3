"""meat3.core.winecursor with a made-up /proc; no Wine is started."""
import os
import tempfile
import threading
import unittest
from unittest import mock

from meat3.core import winecursor as wc


class WineCursorTest(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.proc = os.path.join(t.name, "proc")
        self.dist = os.path.join(t.name, "Proton-GE Latest", "files")
        os.makedirs(os.path.join(self.dist, "bin"))
        self.wine = os.path.join(self.dist, "bin", "wine")
        with open(self.wine, "w"):
            pass
        os.chmod(self.wine, 0o755)
        os.makedirs(os.path.join(self.proc, "self"))
        self.log = os.path.join(t.name, "cur.log")

    def add(self, pid, maps=None, **env):
        d = os.path.join(self.proc, str(pid))
        os.makedirs(d)
        with open(os.path.join(d, "environ"), "wb") as f:
            f.write(b"\0".join(os.fsencode(f"{k}={v}") for k, v in env.items()) + b"\0")
        with open(os.path.join(d, "maps"), "w") as f:
            f.write(maps if maps is not None else f"7f00-7f01 r-xp 00000000 00:1b 12 {self.dist}/lib/wine/x86_64-unix/ntdll.so\n")

    GAME = dict(SteamAppId="7", WINEPREFIX="/p", WINE_GRAPHICS_DRIVER="wayland")

    def test_finds_the_game_and_cleans_the_environment(self):
        self.add(10, **self.GAME, LD_PRELOAD="/x.so", WDB_TW_EXPORT="1", VK_LAYER_PATH="/l", HOME="/h")
        wine, env = wc.find_session("7", self.proc)
        self.assertEqual(wine, self.wine)
        self.assertEqual(env, dict(self.GAME, HOME="/h", DISABLE_MANGOHUD="1"))

    def test_leaves_everything_else_alone(self):
        self.add(10, **dict(self.GAME, SteamAppId="8"))
        self.add(11, **dict(self.GAME, WINE_GRAPHICS_DRIVER="x11"))
        self.add(12, maps="", **self.GAME)
        self.add(13, maps="7f00 /usr/lib/container/lib/wine/x86_64-unix/ntdll.so\n", **self.GAME)
        self.assertIsNone(wc.find_session("7", self.proc))
        self.assertIsNone(wc.find_session("", self.proc))

    def test_run_ends_with_the_game(self):
        stop = threading.Event()
        p = mock.Mock()
        p.poll.side_effect = lambda: 0 if p.terminate.called else None
        with mock.patch.object(wc.subprocess, "Popen", return_value=p) as popen:
            threading.Timer(0.05, stop.set).start()
            self.assertTrue(wc.run("7", stop, "/a/b.log", exe=self.wine, find=lambda a: ("/w", {"A": "1"})))
        self.assertEqual(popen.call_args.args[0], ["/w", self.wine, "Z:\\a\\b.log"])
        p.terminate.assert_called_once()

    def test_run_without_the_program_or_the_game(self):
        self.assertFalse(wc.run("7", threading.Event(), self.log, exe="/no/such"))
        stop = threading.Event()
        stop.set()
        self.assertFalse(wc.run("7", stop, self.log, exe=self.wine, find=lambda a: None))


if __name__ == "__main__":
    unittest.main()
