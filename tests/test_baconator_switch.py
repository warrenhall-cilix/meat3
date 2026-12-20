"""The Baconator's master switch (docs/baconator.md "The switch"): core rendering, migration, per-game state,
the daemon's baconator_switch, the mock, and the CLI's on / off / toggle and session helpers."""
import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from meat3.core import baconator as bcn  # noqa: E402
from meat3.core import config  # noqa: E402


class Render(unittest.TestCase):
    def test_off_file(self):
        text = bcn.render_conf({"enabled": False, "games": ["Game.exe"], "mode": "afr",
                                "profiles": {"g": {"processes": ["Game.exe"], "enabled": True, "mode": "afr"}}})
        lines = text.splitlines()
        self.assertEqual(lines[1:], ["WDB_MODE=off", "WDB_LIVE=off", "WDB_PROCESS=Game.exe"])
        self.assertNotIn("[process", text)            # a profile cannot turn the switch back on

    def test_on_file(self):
        lines = bcn.render_conf({"enabled": True, "mode": "mirror"}).splitlines()
        self.assertEqual(lines[1:3], ["WDB_MODE=mirror", "WDB_LIVE=on"])

    def test_default_config_is_off(self):
        self.assertIs(config.DEFAULTS["baconator"]["enabled"], False)
        self.assertIn("WDB_MODE=off\n", bcn.render_conf(dict(config.DEFAULTS["baconator"])))

    def test_switch_on_reads_only_true(self):
        self.assertTrue(bcn.switch_on({}))
        self.assertTrue(bcn.switch_on({"enabled": True}))
        for v in (False, 0, "yes", None, "1"):
            self.assertFalse(bcn.switch_on({"enabled": v}), v)

    def test_live_is_not_an_extra(self):
        with self.assertRaises(ValueError):
            bcn.validate({"extra": ["WDB_LIVE=on"]})


class Migrate(unittest.TestCase):
    def test_moves_old_admin_switch_once(self):
        self.assertEqual(bcn.migrate_switch({"enabled": True}), {"scan_always": True, "enabled": False})
        self.assertEqual(bcn.migrate_switch({"enabled": False, "mode": "afr"}), {"scan_always": False, "enabled": False})
        self.assertIsNone(bcn.migrate_switch({"enabled": True, "scan_always": False}))   # already migrated
        self.assertIsNone(bcn.migrate_switch({"mode": "afr"}))
        self.assertIsNone(bcn.migrate_switch(None))


class GameState(unittest.TestCase):
    G = {"exe": "Game.exe", "afr": "on", "mode": "afr", "since_s": 100.0, "profile": ""}

    def st(self, on=True, profiles=None, on_for=None, **kw):
        return bcn.game_switch_state({**self.G, **kw}, on, profiles or {}, on_for)

    def test_reasons(self):
        self.assertEqual(self.st(), (True, ""))
        self.assertEqual(self.st(on=False), (False, "off by the switch"))
        self.assertEqual(self.st(profile="p", profiles={"p": {"enabled": False}}), (False, "off by its profile"))
        self.assertEqual(self.st(profile="p", profiles={"p": {"enabled": True, "mode": "off"}}),
                         (False, "off by its profile"))
        self.assertIn("restart", self.st(live="off")[1])
        self.assertFalse(self.st(live="off")[0])
        w, why = self.st(afr="off", off_reason="GPU B is not identical to GPU A")
        self.assertEqual((w, why), (False, "the layer turned itself off: GPU B is not identical to GPU A"))
        self.assertEqual(self.st(mode="mirror", afr="-"), (True, "mirror mode (one GPU renders)"))

    def test_started_while_off(self):
        self.assertEqual(self.st(on_for=10.0, afr=None), (False, "started while the switch was Off: restart the game"))
        self.assertEqual(self.st(on_for=10.0, afr=None, live="on")[0], True)     # the layer says live=on again
        self.assertEqual(self.st(on_for=500.0, afr=None)[0], True)              # started after the switch went On

    def test_line(self):
        self.assertEqual(bcn.switch_line(False, []), "Off")
        self.assertEqual(bcn.switch_line(True, []), "On: 0 games running with it")
        g = [{"exe": "A.exe", "with_it": True}, {"exe": "B.exe", "with_it": True}]
        self.assertEqual(bcn.switch_line(True, g), "On: 2 games running with it")
        g.append({"exe": "C.exe", "with_it": False, "why": "started while the switch was Off: restart the game"})
        self.assertEqual(bcn.switch_line(True, g), "Off for C.exe until it is restarted")

    def test_live_parsed_from_stats(self):
        st = bcn.GameState()
        st.feed_line("100 T1/x INFO AFR_STATS state=on frames_a=1 frames_b=1 live=off")
        self.assertEqual(st.to_dict()["live"], "off")
        st.feed_line("200 T1/x INFO AFR_STATS state=on frames_a=2 frames_b=2 live=on")
        self.assertEqual(st.to_dict()["live"], "on")
        st.feed_line("300 T1/x INFO MIRROR_STATS why=periodic b_state=degraded live=off_restart_needed")
        self.assertEqual(st.to_dict()["live"], "off_restart_needed")
        st.feed_line("400 T1/x WARN AFR_OFF dev=D0 reason=live_off frame=9")
        d = st.to_dict()
        self.assertEqual((d["afr"], d["off_reason"]), ("off", "the switch went Off (WDB_LIVE=off)"))
        self.assertIn("restart", bcn.game_switch_state({**d, "live": "on"}, True, {})[1])
        self.assertIn("restart", bcn.game_switch_state({"live": "off_restart_needed"}, True, {})[1])

    def test_body_carries_the_switch(self):
        b = bcn.body({"enabled": False}, True, True, {}, [], [dict(self.G)])
        self.assertEqual(b["switch"], {"on": False, "line": "Off"})
        self.assertEqual(b["games"][0]["why"], "off by the switch")
        b = bcn.body({}, True, True, {}, [], [])             # no key: the daemon's config always has one
        self.assertFalse(b["switch"]["on"])


class Daemon(unittest.TestCase):
    def setUp(self):
        from meat3.daemon import meat3d
        from meat3.backends.baconator import BaconatorBackend
        self.d = meat3d
        self.tmp = tempfile.mkdtemp(prefix="meat3-bcn-sw-")
        os.chmod(self.tmp, 0o755)
        self.saved = (config.PATH, meat3d.BACONATOR_CONF)
        config.PATH = os.path.join(self.tmp, "etc", "config.json")
        config._cfg, config._user = None, {}
        config.load()
        meat3d.BACONATOR_CONF = os.path.join(self.tmp, "meat3", "wdb.conf")

        class Sc:
            filter_games, profiles, config_file = None, {}, ""

            def poll(self):
                return []

            def close(self):
                pass
        self.bb = BaconatorBackend(scanner=Sc(), layer={"installed": False})
        self.st = meat3d.State([self.bb])
        self.h = meat3d.Handler.__new__(meat3d.Handler)
        self.h.state = self.st

    def tearDown(self):
        self.bb.close()
        config.PATH, self.d.BACONATOR_CONF = self.saved
        config._cfg, config._user = None, {}

    def conf(self):
        with open(self.d.BACONATOR_CONF) as f:
            return f.read()

    def test_switch(self):
        r = self.h.dispatch({"cmd": "baconator_switch", "on": True}, True)
        self.assertFalse(r["ok"])                                    # On needs the notice
        r = self.h.dispatch({"cmd": "baconator_switch", "on": False}, True)
        self.assertTrue(r["ok"], r)                                  # Off never does
        self.assertIn("WDB_LIVE=off\n", self.conf())
        self.assertFalse(self.h.dispatch({"cmd": "baconator_switch", "on": "yes"}, True)["ok"])
        self.assertFalse(self.h.dispatch({"cmd": "baconator_switch", "on": False}, False)["ok"])   # read-only user
        config.update_user({"experimental": {"accepted": True}})
        self.st.reload_config()
        r = self.h.dispatch({"cmd": "baconator_switch", "on": True}, True)
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["switch"], {"on": True, "line": "On: 0 games running with it"})
        self.assertIn("WDB_MODE=afr\nWDB_LIVE=on\n", self.conf())
        self.assertIs(config.user_settings()["baconator"]["enabled"], True)
        r = self.h.dispatch({"cmd": "baconator_get"}, True)
        self.assertTrue(r["switch"]["on"])
        r = self.h.dispatch({"cmd": "baconator_switch", "on": False}, True)
        self.assertEqual(r["switch"]["line"], "Off")
        self.assertIn("WDB_MODE=off\nWDB_LIVE=off\n", self.conf())


class Mock(unittest.TestCase):
    def test_switch(self):
        from meat3.core.mockd import MockDaemon
        d = MockDaemon(None)
        self.assertTrue(d.handle({"cmd": "baconator_get"})["switch"]["on"])
        r = d.handle({"cmd": "baconator_switch", "on": False})
        self.assertEqual(r["switch"], {"on": False, "line": "Off"})
        self.assertEqual(r["games"][0]["why"], "off by the switch")


class Cli(unittest.TestCase):
    def run_cli(self, argv, bodies):
        from meat3 import baconator as cli
        calls = []

        def fake_call(path, req):
            calls.append(req)
            return bodies.pop(0)
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(cli, "call", fake_call), mock.patch.object(cli, "session_after_on", lambda b: []), \
                redirect_stdout(out), redirect_stderr(err):
            rc = cli.main(argv)
        return rc, out.getvalue(), err.getvalue(), calls

    def test_on_off_toggle(self):
        on = {"ok": True, "switch": {"on": True, "line": "On: 0 games running with it"}, "settings": {"games": []}}
        off = {"ok": True, "switch": {"on": False, "line": "Off"}, "settings": {"games": []}}
        rc, out, _, calls = self.run_cli(["on"], [on])
        self.assertEqual((rc, calls), (0, [{"cmd": "baconator_switch", "on": True}]))
        self.assertIn("On", out)
        rc, out, _, calls = self.run_cli(["off"], [off])
        self.assertEqual(calls, [{"cmd": "baconator_switch", "on": False}])
        rc, out, _, calls = self.run_cli(["toggle"], [on, off])
        self.assertEqual(calls, [{"cmd": "baconator_get"}, {"cmd": "baconator_switch", "on": False}])
        rc, _, err, _ = self.run_cli(["on"], [{"ok": False, "msg": "accept the experimental-features notice first"}])
        self.assertEqual(rc, 1)
        self.assertIn("notice", err)

    def test_status_prints_the_switch_first(self):
        from meat3 import baconator as cli
        lines = cli.status_lines({"switch": {"on": False, "line": "Off"}})
        self.assertEqual(lines[1], ("warn", "  Switch     Off   (meat3-baconator on)"))


class Session(unittest.TestCase):
    def test_state_and_apply(self):
        from meat3.osd import baconator as helper
        with tempfile.TemporaryDirectory() as d, mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": d}):
            env = "WDB_ENABLE=1\nWDB_CONFIG=/tmp/meat3/wdb.conf\nPATH=/usr/bin\n"
            run = mock.Mock(return_value=mock.Mock(returncode=0, stdout=env))
            s = helper.session_state("/tmp/meat3/wdb.conf", run=run, environ={}, steam=False)
            self.assertEqual((s["file"], s["systemd"], s["this_process"], s["steam"]), (False, True, False, False))
            run = mock.Mock(return_value=mock.Mock(returncode=0, stdout="PATH=/usr/bin\n"))
            self.assertFalse(helper.session_state("/tmp/meat3/wdb.conf", run=run, environ={}, steam=None)["systemd"])
            run = mock.Mock(return_value=mock.Mock(returncode=0, stdout=""))
            done = helper.apply_to_session("/tmp/meat3/wdb.conf", run=run)
            self.assertEqual(done, ["systemd", "dbus"])
            argv = run.call_args_list[0][0][0]
            self.assertEqual(argv, ["systemctl", "--user", "set-environment", "WDB_ENABLE=1",
                                    "WDB_CONFIG=/tmp/meat3/wdb.conf"])
            run = mock.Mock(side_effect=FileNotFoundError())
            self.assertEqual(helper.apply_to_session("/tmp/meat3/wdb.conf", run=run), [])

    def test_steam_detection(self):
        from meat3.osd import baconator as helper
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(helper.steam_has_vars("/tmp/meat3/wdb.conf", proc=d))
            for pid, comm, env in (("10", b"steam\n", b"A=1\0WDB_ENABLE=1\0WDB_CONFIG=/tmp/meat3/wdb.conf\0"),
                                   ("11", b"bash\n", b"")):
                os.makedirs(os.path.join(d, pid))
                with open(os.path.join(d, pid, "comm"), "wb") as f:
                    f.write(comm)
                with open(os.path.join(d, pid, "environ"), "wb") as f:
                    f.write(env)
            self.assertIs(helper.steam_has_vars("/tmp/meat3/wdb.conf", proc=d), True)
            self.assertIs(helper.steam_has_vars("/other.conf", proc=d), False)
            self.assertIsNone(helper.steam_has_vars("/tmp/meat3/wdb.conf", proc=d, uid=os.getuid() + 1))

    def test_advice(self):
        from meat3.osd import baconator as helper
        self.assertEqual(helper.session_advice({"file": True, "systemd": True, "this_process": True}, []), "")
        self.assertEqual(helper.session_advice({"file": True, "systemd": False, "steam": True}, []), "")
        self.assertIn("Restart Steam", helper.session_advice({"file": True, "systemd": True, "steam": False}, []))
        msg = helper.session_advice({"file": True, "systemd": True, "this_process": False}, ["systemd"])
        self.assertIn("Restart Steam", msg)
        msg = helper.session_advice({"file": True, "systemd": False, "this_process": False}, [])
        self.assertIn("log out and back in", msg.lower())
        self.assertIn("games list", helper.session_advice({"file": False, "systemd": False, "this_process": False},
                                                          [], games=False))


if __name__ == "__main__":
    unittest.main()


class Tui(unittest.TestCase):
    def test_b_flips_the_switch(self):
        from meat3 import tui
        t = tui.Tui.__new__(tui.Tui)
        sent, flashes = [], []

        class C:
            def call(self, req):
                sent.append(req)
                return {"ok": True, "switch": {"on": req["on"], "line": "On" if req["on"] else "Off"}}
        t.c, t.view = C(), 4
        t.flash = flashes.append
        t.bcn, t.bcn_msg = {"ok": True, "switch": {"on": True, "line": "On: 1 game running with it"}}, ""
        self.assertTrue(t.key("b"))
        self.assertEqual(sent, [{"cmd": "baconator_switch", "on": False}])
        self.assertEqual(flashes[-1], "Wendy's Double Baconator: Off")
        self.assertFalse(t.bcn["switch"]["on"])
        t.bcn = None
        t.key("b")
        self.assertEqual(len(sent), 1)                  # nothing known yet: nothing sent
