"""meat3-baconator CLI and the TUI's Baconator view: against a fake daemon socket and, when it knows the commands, the mock daemon."""
import contextlib
import io
import json
import os
import shutil
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from meat3 import baconator as cli  # noqa: E402
from meat3 import tui  # noqa: E402

CONF = "/tmp/meat3/wdb.conf"
BODY = {
    "ok": True, "accepted": True, "can_write": True,
    "settings": {"mode": "afr", "gpu_a": "", "gpu_b": "", "pattern": "ab", "exec": "owner", "hud": "log",
                 "hud_pos": "top-right", "games": ["Game.exe"], "same_device": False, "log_level": "info", "extra": []},
    "config_file": CONF, "launch_options": f"WDB_ENABLE=1 WDB_CONFIG={CONF} %command%",
    "layer": {"installed": True, "library": "/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so", "manifest": "/m", "version": "0.1"},
    "gpus": [{"pci": "0000:03:00.0", "name": "RX 9070 XT", "vendor": "1002", "device": "7550", "driver": "amdgpu",
              "boot_vga": True, "integrated": False},
             {"pci": "0000:07:00.0", "name": "RX 9070 XT", "vendor": "1002", "device": "7550", "driver": "amdgpu",
              "boot_vga": False, "integrated": False}],
    "pair": {"a": "0000:03:00.0", "b": "0000:07:00.0", "ok": True, "reason": "Two RX 9070 XT found"},
    "games": [{"pid": 4242, "exe": "Game.exe", "steam_appid": "123", "mode": "afr", "afr": "on", "off_reason": "",
               "b_state": "healthy", "frame": 900, "fps_a": 61.2, "fps_b": 60.8, "handovers": 800, "handover_fail": 0,
               "handover_ms_p50": 0.8, "handover_ms_p99": 2.1, "skipped_pct": 49.5, "verify_mismatch": 0, "since_s": 125.0},
              {"pid": 4300, "exe": "Other\x1b[31m", "steam_appid": "", "mode": "afr", "afr": "off", "off_reason": "B lost",
               "b_state": None, "frame": None, "fps_a": None, "fps_b": None, "handovers": None, "handover_fail": None,
               "handover_ms_p50": None, "handover_ms_p99": None, "skipped_pct": None, "verify_mismatch": None,
               "since_s": 3.0}],
}


class FakeDaemon:
    """Answers per MEAT3.md section 3 on a Unix socket; keeps what it was asked."""

    def __init__(self, path, known=True):
        self.body = json.loads(json.dumps(BODY))
        self.sent = []
        outer = self

        class H(socketserver.StreamRequestHandler):
            def handle(self):
                for line in self.rfile:
                    req = json.loads(line)
                    outer.sent.append(req)
                    cmd = req.get("cmd")
                    if not known or cmd not in ("baconator_get", "baconator_set"):
                        r = {"ok": False, "msg": f"unknown cmd {cmd}"}
                    elif cmd == "baconator_get":
                        r = outer.body
                    elif req["settings"].get("mode") not in (None, "recon", "mirror", "afr"):
                        r = {"ok": False, "msg": "mode: must be recon, mirror or afr"}
                    else:
                        outer.body["settings"].update(req["settings"])
                        r = dict(outer.body)
                    self.wfile.write(json.dumps(r).encode() + b"\n")

        self.srv = socketserver.ThreadingUnixStreamServer(path, H)
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def stop(self):
        self.srv.shutdown()
        self.srv.server_close()


def run(sock, *argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        try:
            rc = cli.main(["--socket", sock, *argv])
        except SystemExit as e:           # argparse usage errors
            rc = e.code
    return rc, out.getvalue(), err.getvalue()


class Base(unittest.TestCase):
    known = True

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="meat3-bcn-")
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.sock = os.path.join(self.tmp, "d.sock")
        self.d = FakeDaemon(self.sock, self.known)
        self.addCleanup(self.d.stop)


class ParseTest(unittest.TestCase):
    def test_types(self):
        s = cli.parse_settings(["mode=afr", "same_device=on", "games=A.exe, B.exe", "hud=off", "games=C"])
        self.assertEqual(s, {"mode": "afr", "same_device": True, "games": ["A.exe", "B.exe", "C"], "hud": "off"})

    def test_empty_list_and_extra_commas(self):
        self.assertEqual(cli.parse_settings(["games="]), {"games": []})
        s = cli.parse_settings(["extra=WDB_A=1,2,WDB_B=x"])
        self.assertEqual(s, {"extra": ["WDB_A=1,2", "WDB_B=x"]})

    def test_bad_words(self):
        for bad in (["nokey"], ["=x"], ["same_device=maybe"]):
            with self.assertRaises(ValueError):
                cli.parse_settings(bad)


class FormatTest(unittest.TestCase):
    def test_status_lines_cover_the_gui_groups(self):
        text = "\n".join(t for _s, t in cli.status_lines(BODY))
        for want in ("installed, version 0.1", "RX 9070 XT", "Pairing    ok: Two RX 9070 XT found", "WDB_ENABLE=1", "Game.exe",
                     "61.2", "0.8/2.1", "2m05s", "AFR off: B lost"):
            self.assertIn(want, text)
        self.assertNotIn("\x1b", text)                      # control bytes from the daemon never reach the terminal

    def test_two_identical_cards_are_told_apart_by_role(self):
        # one name for both cards: each GPU line carries its role, so the page says which RX 9070 XT is A and which is B
        lines = [t for _s, t in cli.status_lines(BODY)]
        a = [t for t in lines if "0000:03:00.0" in t and "RX 9070 XT" in t]
        b = [t for t in lines if "0000:07:00.0" in t and "RX 9070 XT" in t]
        self.assertEqual(len(a), 1, lines)
        self.assertEqual(len(b), 1, lines)
        self.assertIn("card A", a[0])
        self.assertNotIn("card B", a[0])
        self.assertIn("card B", b[0])
        self.assertNotIn("card A", b[0])
        # the other way round (gpu_a set to the second card): the roles follow the pair, not the order or boot_vga
        body = dict(BODY, pair=dict(BODY["pair"], a="0000:07:00.0", b="0000:03:00.0"))
        lines = [t for _s, t in cli.status_lines(body)]
        self.assertIn("card B", [t for t in lines if "0000:03:00.0" in t and "RX 9070 XT" in t][0])
        self.assertIn("card A", [t for t in lines if "0000:07:00.0" in t and "RX 9070 XT" in t][0])

    def test_stage2b_figures_in_the_table_and_the_detail_lines(self):
        g = dict(BODY["games"][0], age_p50_ms=21.4, age_p99_ms=33.8, pace_uneven_pct=9.5, transport="dmabuf", depth=2,
                 queued_avg=1.5, mb_frame=14.7, mb_s=850.0, pace_hold_ms=2.1, both_pct=3.2, both_top="query_other\x1b",
                 both_top_pct=71.0, dep_mb_frame=38.5, age_render_ms=11.2, age_queue_ms=4.1, age_xfer_ms=1.9,
                 age_hold_ms=2.3, age_other_ms=0.6)
        text = "\n".join(t for _s, t in cli.status_lines(dict(BODY, games=[g])))
        for want in ("21.4/33.8", "9.5", "transport dmabuf", "depth 2, 1.5 queued", "14.7 MB/frame handed over, 850 MB/s",
                     "pacer hold p99 2.1 ms", "3.2% of the work on both cards", "38.5 MB/frame persistent",
                     "render 11.2 + waiting 4.1 + copy 1.9 + hold 2.3 + other 0.6"):
            self.assertIn(want, text)
        self.assertNotIn("\x1b", text)
        plain = "\n".join(t for _s, t in cli.status_lines(BODY))        # nothing logged: no detail lines
        self.assertNotIn("transport", plain)
        self.assertNotIn("frame age", plain)

    def test_set_words_for_the_stage2b_knobs(self):
        self.assertEqual(cli.parse_settings(["depth=2", "latency=low", "latency_site=present", "report=1", "pace=off",
                                             "present_queue=own", "extra=WDB_AFR_TRANSPORT=hostptr,WDB_AFR_XFER=off"]),
                         {"depth": "2", "latency": "low", "latency_site": "present", "report": "1", "pace": "off",
                          "present_queue": "own", "extra": ["WDB_AFR_TRANSPORT=hostptr", "WDB_AFR_XFER=off"]})

    def test_empty_and_degenerate_bodies(self):
        self.assertIn("nothing running", "\n".join(t for _s, t in cli.status_lines({"ok": True})))
        cli.status_lines({"settings": "x", "layer": 3, "pair": [], "gpus": [1, None], "games": [7]})   # must not raise


class CliTest(Base):
    def test_status_text_and_json(self):
        rc, out, _ = run(self.sock, "status")
        self.assertEqual(rc, 0)
        self.assertIn("Running now", out)
        rc, out, _ = run(self.sock, "status", "--json")
        self.assertEqual(json.loads(out)["pair"]["ok"], True)

    def test_launch(self):
        rc, out, _ = run(self.sock, "launch")
        self.assertEqual((rc, out.strip()), (0, BODY["launch_options"]))
        rc, out, _ = run(os.path.join(self.tmp, "none.sock"), "launch")      # daemon down: the line is fixed
        self.assertEqual((rc, out.strip()), (0, cli.LAUNCH_OPTIONS))

    def test_set_sends_typed_values(self):
        rc, out, _ = run(self.sock, "set", "same_device=true", "games=A,B", "pattern=aab")
        self.assertEqual(rc, 0)
        self.assertEqual(self.d.sent[-1], {"cmd": "baconator_set",
                                           "settings": {"same_device": True, "games": ["A", "B"], "pattern": "aab"}})
        self.assertIn("next game start", out)

    def test_set_refused_and_usage(self):
        rc, _, err = run(self.sock, "set", "mode=nope")
        self.assertEqual(rc, 1)
        self.assertIn("must be recon", err)
        rc, _, err = run(self.sock, "set", "junk")
        self.assertEqual(rc, 2)
        self.assertEqual(run(self.sock, "bogus")[0], 2)

    def test_daemon_down(self):
        rc, _, err = run(os.path.join(self.tmp, "none.sock"), "status")
        self.assertEqual(rc, 1)
        self.assertIn("cannot talk to meat3d", err)

    def test_session_gate_and_helper(self):
        # the real helper (meat3.osd.baconator), with the session file redirected under the test's directory
        env_file = Path(self.tmp) / "environment.d" / "90-meat3-baconator.conf"
        with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp}):
            self.d.body["settings"]["games"] = []
            rc, _, err = run(self.sock, "session", "on")
            self.assertEqual(rc, 1)
            self.assertIn("games list is empty", err)
            self.assertFalse(env_file.exists())
            self.d.body["settings"]["games"] = ["Game.exe"]
            rc, out, _ = run(self.sock, "session", "on")
            self.assertEqual(rc, 0)
            self.assertIn(str(env_file), out)
            text = env_file.read_text()
            self.assertIn("WDB_ENABLE=1\n", text)
            self.assertIn(f"WDB_CONFIG={CONF}\n", text)
            rc, out, _ = run(self.sock, "session", "off")          # off is always allowed
            self.assertEqual(rc, 0)
            self.assertFalse(env_file.exists())

    def test_session_off_needs_no_daemon(self):
        # the way out when meat3d is down: removing the file never contacts it
        env_file = Path(self.tmp) / "environment.d" / "90-meat3-baconator.conf"
        with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp}):
            self.assertEqual(run(self.sock, "session", "on")[0], 0)
            self.assertTrue(env_file.exists())
            rc, out, err = run(os.path.join(self.tmp, "dead.sock"), "session", "off")
        self.assertEqual(rc, 0, err)
        self.assertFalse(env_file.exists())
        self.assertIn("removed", out)

    def test_emptying_the_games_list_removes_the_session_file(self):
        # the GUI's rule, here too: no WDB_ENABLE=1 for the whole session without a process list
        env_file = Path(self.tmp) / "environment.d" / "90-meat3-baconator.conf"
        with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp}):
            self.assertEqual(run(self.sock, "session", "on")[0], 0)
            rc, out, _ = run(self.sock, "set", "games=Other.exe")
            self.assertEqual(rc, 0)
            self.assertTrue(env_file.exists())                    # still a list: kept
            rc, out, _ = run(self.sock, "set", "games=")
            self.assertEqual(rc, 0)
            self.assertFalse(env_file.exists())
            self.assertIn("session file removed", out)
            rc, out, _ = run(self.sock, "set", "games=")         # nothing to remove: says nothing about it
            self.assertNotIn("session file", out)

    def test_clean_replaces_c1_controls(self):
        self.assertEqual(cli._clean("a\u009b2Jb"), "a?2Jb")
        self.assertEqual(cli._clean("x\u202eexe.txt\x1b[31m"), "x?exe.txt?[31m")
        self.assertEqual(cli._clean("Cyberpunk 2077.exe"), "Cyberpunk 2077.exe")

    def test_session_refuses_a_bad_config_path(self):
        self.d.body["config_file"] = "/tmp/has space/wdb.conf"
        with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": self.tmp}):
            rc, _, err = run(self.sock, "session", "on")
        self.assertEqual(rc, 1)
        self.assertIn("config path", err)
        self.assertFalse((Path(self.tmp) / "environment.d").exists())


class OldDaemonTest(Base):
    known = False

    def test_status_says_so(self):
        rc, _, err = run(self.sock, "status")
        self.assertEqual(rc, 1)
        self.assertIn("unknown cmd", err)

    def test_tui_poll_degrades_to_one_line(self):
        t = TuiBase.make(self.sock)
        self.addCleanup(t.c.close)
        t.poll_baconator()
        self.assertIsNone(t.bcn)
        self.assertIn("update meat3", t.bcn_msg)
        scr = FakeScreen(80, 10)
        t.scr = scr
        t.draw_baconator(1, 8)
        self.assertEqual(len([r for r in scr.text() if r.strip()]), 1)


class DoctorTest(Base):
    def make_layer(self, machine=0x3E, name="libVkLayer_wdb_afr.so", rel=False):
        d = Path(self.tmp) / "layer"
        (d / "il").mkdir(parents=True, exist_ok=True)
        lib = d / name
        lib.write_bytes(b"\x7fELF" + bytes([2, 1, 1, 0]) + bytes(8) + struct.pack("<HH", 3, machine) + bytes(40))
        man = d / "il" / cli.MANIFEST
        man.write_text(json.dumps({"layer": {"library_path": f"../{name}" if rel else str(lib)}}))
        return str(d / "il")

    def run_doctor(self, dirs):
        conf = Path(self.tmp) / "wdb.conf"
        conf.write_text("# x\n")
        self.d.body["config_file"] = str(conf)
        with mock.patch.object(cli, "ROOT_UID", os.getuid()):
            return cli.doctor_checks(self.sock, dirs)

    def test_settings_file_someone_else_could_write(self):
        conf = Path(self.tmp) / "wdb.conf"
        with mock.patch.object(cli.platform, "machine", return_value="x86_64"):
            self.assertTrue(self.run_doctor([self.make_layer()])[-1][0])
            os.chmod(conf, 0o666)                       # a file others can write: its writer decides every game's settings
            last = self.run_doctor([self.make_layer()])[-1]
            self.assertFalse(last[0])
            self.assertIn("written by others", last[1])
            os.chmod(conf, 0o644)
            os.chmod(self.tmp, 0o777)                   # the same for its directory
            self.addCleanup(os.chmod, self.tmp, 0o700)
            self.assertFalse(self.run_doctor([self.make_layer()])[-1][0])
            os.chmod(self.tmp, 0o755)
            with mock.patch.object(cli, "ROOT_UID", os.getuid() + 1):
                last = cli.doctor_checks(self.sock, [self.make_layer()])[-1]
            self.assertFalse(last[0])
            self.assertIn("not root", last[1])

    def test_all_ok(self):
        with mock.patch.object(cli.platform, "machine", return_value="x86_64"):
            for rel in (False, True):
                checks = self.run_doctor([self.make_layer(rel=rel)])
                self.assertTrue(all(c[0] for c in checks), checks)

    def test_problems(self):
        with mock.patch.object(cli.platform, "machine", return_value="x86_64"):
            checks = self.run_doctor([os.path.join(self.tmp, "nowhere")])
            self.assertFalse(checks[1][0])
            checks = self.run_doctor([self.make_layer(machine=0xB7)])
            self.assertIn("another machine", [c for c in checks if not c[0]][0][1])
        self.d.body["pair"] = {"ok": False, "reason": "Only one GPU", "a": "", "b": ""}
        checks = self.run_doctor([self.make_layer()])
        self.assertTrue(any(not c[0] and "Only one GPU" in c[1] for c in checks))

    def test_exit_status_and_output(self):
        with mock.patch.object(cli, "manifest_dirs", return_value=[os.path.join(self.tmp, "nowhere")]):
            rc, out, _ = run(self.sock, "doctor")
        self.assertEqual(rc, 1)
        self.assertIn("problem", out)
        self.assertIn("hint:", out)

    def test_missing_conf_and_dead_daemon(self):
        # the daemon's real /tmp/meat3/wdb.conf exists wherever meat3d runs (found on Linux in the e2e container)
        with mock.patch.object(cli, "CONFIG_FILE", os.path.join(self.tmp, "no-wdb.conf")):
            checks = cli.doctor_checks(os.path.join(self.tmp, "none.sock"), [])
        self.assertFalse(checks[0][0])
        self.assertFalse(checks[-1][0])

    def test_gpu_a_reported_and_ambiguity_warned(self):
        # an older daemon's pair (no a_how): the card, no reason, ok
        ok, what, hint = cli.gpu_a_check(BODY["gpus"], BODY["pair"])
        self.assertTrue(ok)
        self.assertEqual((what, hint), ("GPU A: RX 9070 XT (0000:03:00.0)", ""))
        # the owner's machine: one discrete card next to the boot display iGPU
        ok, what, hint = cli.gpu_a_check(BODY["gpus"], dict(BODY["pair"], a_how="only_discrete", a_ambiguous=False))
        self.assertTrue(ok)
        self.assertIn("the only discrete GPU", what)
        # two candidates, nothing set: a warning, not a failure
        self.d.body["pair"] = dict(BODY["pair"], a_how="boot_vga_discrete", a_ambiguous=True,
                                   a_candidates=["0000:03:00.0", "0000:07:00.0"])
        with mock.patch.object(cli.platform, "machine", return_value="x86_64"):
            checks = self.run_doctor([self.make_layer()])
        self.assertTrue(all(c[0] for c in checks), checks)
        warn = [c for c in checks if c[1].startswith("GPU A:")][0]
        self.assertTrue(warn[2].startswith(cli.WARNING))
        self.assertIn("0000:03:00.0, 0000:07:00.0", warn[1])
        conf = Path(self.tmp) / "wdb.conf"
        with mock.patch.object(cli, "manifest_dirs", return_value=[self.make_layer()]), \
                mock.patch.object(cli, "CONFIG_FILE", str(conf)), \
                mock.patch.object(cli, "ROOT_UID", os.getuid()), \
                mock.patch.object(cli.platform, "machine", return_value="x86_64"):
            rc, out, _ = run(self.sock, "doctor")
        self.assertIn("warn     GPU A: RX 9070 XT (0000:03:00.0)", out)
        self.assertIn("hint: several discrete GPUs and gpu_a is automatic", out)
        self.assertEqual(rc, 0, out)

    def test_elf_problem(self):
        p = Path(self.tmp) / "x"
        p.write_bytes(b"#!/bin/sh\n" + bytes(30))
        self.assertEqual(cli.elf_problem(str(p)), "not an ELF file")
        self.assertIn("cannot read", cli.elf_problem(str(p) + "y"))


# ----------------------------------------------------------------------------- TUI view
class FakeScreen:
    def __init__(self, w, h):
        self.w, self.h = w, h
        self.rows = [[" "] * w for _ in range(h)]

    def getmaxyx(self):
        return self.h, self.w

    def addstr(self, y, x, text, attr=0):
        for i, ch in enumerate(text):
            if 0 <= x + i < self.w:
                self.rows[y][x + i] = ch

    def text(self):
        return ["".join(r) for r in self.rows]


class TuiBase:
    @staticmethod
    def make(sock):
        t = tui.Tui.__new__(tui.Tui)
        t.c = tui.Client(sock)
        t.view = 0
        t.sel = {v: 0 for v in range(len(tui.VIEWS))}
        t.scroll = {v: 0 for v in range(len(tui.VIEWS))}
        t.bcn, t.bcn_msg = None, ""
        t.cp = {k: 0 for k in ("accent", "dim", "ok", "warn", "crit", "title", "bar", "bar2", "head")}
        t.msg, t.msg_t = "", 0.0
        return t


class TuiViewTest(Base):
    def setUp(self):
        super().setUp()
        self.t = TuiBase.make(self.sock)
        self.addCleanup(self.t.c.close)

    def test_five_views(self):
        self.assertEqual(len(tui.VIEWS), 5)

    def test_key_5_polls_and_draws(self):
        t = self.t
        t.scr = FakeScreen(120, 40)
        self.assertTrue(t.key("5"))
        self.assertEqual(t.view, 4)
        self.assertEqual(self.d.sent[-1], {"cmd": "baconator_get"})
        t.draw_baconator(1, 38)
        text = "\n".join(t.scr.text())
        for want in ("Wendy's Double Baconator", "Two RX 9070 XT found", "Game.exe", "61.2", "AFR off: B lost"):
            self.assertIn(want, text)

    def test_scroll_and_cycle(self):
        t = self.t
        t.scr = FakeScreen(100, 8)
        t.view = 3
        t.key("\t")                                         # Overclock -> Baconator
        self.assertEqual(t.view, 4)
        t.key("j")
        t.key("j")
        self.assertEqual(t.scroll[4], 2)
        t.draw_baconator(1, 6)
        t.key("\t")
        self.assertEqual(t.view, 0)
        t.scroll[4] = 10 ** 6
        t.draw_baconator(1, 6)                              # clamped, not blank
        self.assertTrue(any(r.strip() for r in t.scr.text()))

    def test_narrow_screen_does_not_raise(self):
        self.t.poll_baconator()
        for w, h in ((20, 5), (1, 1)):
            self.t.scr = FakeScreen(w, h)
            self.t.draw_baconator(1, max(0, h - 2))


class MockDaemonTest(unittest.TestCase):
    """The CLI against the real mock daemon (skipped while it does not know the baconator commands)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="meat3-bcn-mock-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.sock = str(cls.tmp / "mock.sock")
        cls.mock = subprocess.Popen([sys.executable, "-m", "meat3.core.mockd", "--socket", cls.sock,
                                     "--osd-file", str(cls.tmp / "osd.txt"), "--rate", "0.5"],
                                    cwd=str(ROOT), stdout=subprocess.DEVNULL)
        cls.addClassCleanup(lambda: (cls.mock.terminate(), cls.mock.wait(5)))
        t0 = time.monotonic()
        while not os.path.exists(cls.sock):
            assert time.monotonic() - t0 < 10, "mockd did not start"
            time.sleep(0.05)
        try:
            cls.known = bool(cli.call(cls.sock, {"cmd": "baconator_get"}).get("ok"))
        except cli.DaemonError:
            cls.known = False

    def setUp(self):
        if not self.known:
            self.skipTest("the mock daemon has no baconator commands yet")

    def test_status_set_launch(self):
        rc, out, _ = run(self.sock, "status")
        self.assertEqual(rc, 0)
        self.assertIn("RX 9070 XT", out)
        rc, out, _ = run(self.sock, "launch")
        self.assertIn("%command%", out)
        r = cli.call(self.sock, {"cmd": "baconator_get"})
        if r.get("accepted") and r.get("can_write"):
            rc, _, _ = run(self.sock, "set", "pattern=aab")
            self.assertEqual(rc, 0)
            self.assertEqual(cli.fetch(self.sock)["settings"]["pattern"], "aab")
        rc, _, err = run(self.sock, "set", "mode=nonsense")
        self.assertEqual(rc, 1)

    def test_tui_view_against_mock(self):
        t = TuiBase.make(self.sock)
        self.addCleanup(t.c.close)
        t.scr = FakeScreen(120, 40)
        t.poll_baconator()
        self.assertIsNotNone(t.bcn)
        t.draw_baconator(1, 38)
        self.assertIn("Baconator", "\n".join(t.scr.text()))


if __name__ == "__main__":
    unittest.main()
