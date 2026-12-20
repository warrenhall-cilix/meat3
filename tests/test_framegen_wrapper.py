"""The meat3-fg launch wrapper (meat3.framegen), everything mocked."""
from __future__ import annotations

import io
import json
import os
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from meat3 import framegen as w
from meat3.core import framegen as core
from tests.test_framegen_launch import A, B, gpu

CMD = ["/games/sn2", "-foo"]


_real_refresh = w.display_refresh


class Exec(Exception):
    pass


class FakeProc:
    def __init__(self, code=0):
        self.code, self.terminated, self.killed = code, False, False

    def wait(self, timeout=None):
        return self.code

    def poll(self):
        return None

    def terminate(self):
        self.terminated = True

    def kill(self):
        self.killed = True

    def send_signal(self, sig):
        pass


class WrapperTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.state = os.path.join(self.tmp.name, "state")
        self.settings = dict(core.defaults(), enabled=True, mult=3, output="DP-1", vrr_off=True)
        self.gpus = [dict(gpu(A), name="Card A", vendor="0x1002", device="0x1"), dict(gpu(B), name="Card B", vendor="0x1002", device="0x2")]
        self.ex = mock.Mock(side_effect=Exec)
        self.calls = []
        self.notes = []
        self.procs = []
        patches = [
            mock.patch.object(w.os, "execvp", self.ex),
            mock.patch.object(core, "state_dir", lambda: self.state),
            mock.patch.object(w.core, "load", lambda: (self.settings, [])),
            mock.patch.object(w, "sysfs_gpus", lambda: self.gpus),
            mock.patch.object(w.core, "preflight", lambda *a, **k: []),
            mock.patch.object(w.shutil, "which", lambda n: "/usr/bin/" + n),
            mock.patch.object(w, "remove_stale_socket", lambda: None),
            mock.patch.object(w.steamcmd, "vulkan_names", lambda: {("0x1002", "0x1"): "Radeon A (RADV)", ("0x1002", "0x2"): "Radeon B (RADV)"}),
            mock.patch.object(w.steamcmd, "vulkan_uuids", lambda: {A: "0a", B: "0b"}),
            mock.patch.object(w, "_notify", self.notes.append),
            mock.patch.object(w, "_busy", lambda: False),
            mock.patch.object(w.kwinrule, "install", mock.Mock(return_value="")),      # never the real kwinrulesrc
            # never ask the real kscreen-doctor; MEAT3_FG_REFRESH still works
            mock.patch.object(w, "display_refresh", lambda o: _real_refresh(o) if os.environ.get("MEAT3_FG_REFRESH") else 0.0),
            mock.patch.dict(w.os.environ, {"SteamAppId": "1", "MEAT3_CWD": "", "DRI_PRIME": "x", "VK_LAYER_PATH": "y"}),
        ]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)

    def run_main(self, argv):
        with redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()) as out:
            try:
                rc = w.main(argv)
            except Exec:
                rc = "exec"
        return rc, out.getvalue()

    def last(self):
        with open(os.path.join(self.state, "fg-last.json")) as f:
            return json.load(f)

    def fake_popen(self, game_raises=False, code=7):
        def popen(argv, **kw):
            self.calls.append((list(argv), kw))
            if argv[0] == "/games/sn2" and game_raises:
                raise OSError("boom")
            p = FakeProc(code if argv[0] == "/games/sn2" else 0)
            self.procs.append((argv[0], p))
            return p
        return popen

    def fake_run(self):
        def run(argv, **kw):
            self.calls.append((list(argv), kw))
            return mock.Mock(returncode=0)
        return run

    def test_display_refresh(self):
        doc = {"outputs": [
            {"name": "DP-1", "enabled": True, "priority": 2, "currentModeId": "a",
             "modes": [{"id": "a", "refreshRate": 143.97}, {"id": "b", "refreshRate": 60.0}]},
            {"name": "HDMI-A-1", "enabled": True, "priority": 1, "currentModeId": "b",
             "modes": [{"id": "b", "refreshRate": 59.94}]},
            {"name": "DP-2", "enabled": False, "priority": 0, "currentModeId": "b", "modes": [{"id": "b", "refreshRate": 30}]}]}
        run = mock.Mock(return_value=mock.Mock(returncode=0, stdout=json.dumps(doc)))
        env = {k: v for k, v in os.environ.items() if k != "MEAT3_FG_REFRESH"}
        with mock.patch.dict(w.os.environ, env, clear=True), mock.patch.object(w.subprocess, "run", run):
            self.assertEqual(_real_refresh("DP-1"), 143.97)
            self.assertEqual(_real_refresh(""), 59.94)          # lowest positive priority
            self.assertEqual(_real_refresh("nope"), 59.94)
            self.assertEqual(run.call_args[0][0], ["kscreen-doctor", "-j"])
            self.assertEqual(run.call_args[1]["timeout"], 5)
        with mock.patch.dict(w.os.environ, env, clear=True), mock.patch.object(w.subprocess, "run", side_effect=FileNotFoundError):
            self.assertEqual(_real_refresh("DP-1"), 0.0)
        with mock.patch.dict(w.os.environ, dict(env, MEAT3_FG_REFRESH="165"), clear=True), \
                mock.patch.object(w.subprocess, "run", side_effect=FileNotFoundError):
            self.assertEqual(_real_refresh("DP-1"), 165.0)

    def test_dry_run_shows_cap(self):
        with mock.patch.dict(w.os.environ, {"MEAT3_FG_REFRESH": "165"}):
            _, out = self.run_main(["--dry-run"] + CMD)
        d = json.loads(out)
        self.assertEqual(d["fps_cap"], 55)            # mult 3
        self.assertEqual(d["refresh_hz"], 165.0)
        self.assertEqual(d["env"]["DXVK_FRAME_RATE"], "55")
        self.settings["cap_to_refresh"] = False
        with mock.patch.dict(w.os.environ, {"MEAT3_FG_REFRESH": "165"}):
            _, out = self.run_main(["--dry-run"] + CMD)
        self.assertEqual(json.loads(out)["fps_cap"], 0)
        self.assertNotIn("DXVK_FRAME_RATE", json.loads(out)["env"])

    def test_osd_file_in_viewer_cmd_and_cleanup(self):
        osd = os.path.join(self.tmp.name, "osd", "osd.txt")
        self.settings["osd_generated"] = True
        with mock.patch.object(w.core, "fg_osd_file", lambda: osd), \
                mock.patch.object(w.subprocess, "Popen", self.fake_popen()), \
                mock.patch.object(w.signal, "signal", lambda *a: None):
            _, out = self.run_main(["--dry-run"] + CMD)
            self.assertEqual(json.loads(out)["viewer_cmd"][-2:], ["--osd-file", osd])
            created = []
            orig = w.osd_prepare
            def prep():
                orig()
                created.append(os.path.isdir(os.path.dirname(osd)))
                with open(osd, "w") as f:
                    f.write("Generated fps: 1\n")
            with mock.patch.object(w, "osd_prepare", prep):
                self.run_main(CMD)
        self.assertEqual(created, [True])
        self.assertEqual(oct(os.stat(os.path.dirname(osd)).st_mode & 0o777), "0o700")
        self.assertFalse(os.path.exists(osd))
        self.assertTrue(os.path.isdir(os.path.dirname(osd)))

    def test_disabled_execs_plain(self):
        self.settings["enabled"] = False
        rc, _ = self.run_main(CMD)
        self.assertEqual(rc, "exec")
        self.ex.assert_called_once_with(CMD[0], CMD)
        self.assertFalse(os.path.exists(os.path.join(self.state, "fg-last.json")))

    def test_preflight_problem_execs_plain(self):
        with mock.patch.object(w.core, "preflight", lambda *a, **k: ["viewer missing"]):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, "exec")
        self.ex.assert_called_once_with(CMD[0], CMD)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertEqual(d["problems"], ["viewer missing"])

    def test_exception_execs_plain(self):
        with mock.patch.object(w, "sysfs_gpus", side_effect=RuntimeError("x")):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, "exec")
        self.ex.assert_called_once_with(CMD[0], CMD)
        self.assertFalse(self.last()["ok"])

    def test_dry_run(self):
        with mock.patch.object(w.subprocess, "Popen") as po, mock.patch.object(w.subprocess, "run") as run:
            rc, out = self.run_main(["--dry-run", "--"] + CMD)
            self.assertEqual(rc, 0)
            po.assert_not_called()
            run.assert_not_called()
        d = json.loads(out)
        self.assertEqual(d["problems"], [])
        self.assertEqual(d["env"]["DRI_PRIME"], "pci-0000_07_00_0")
        self.assertIn("WDB_TW_LAYER", d["env"])
        self.assertEqual(d["game_cmd"], CMD)
        i = d["viewer_cmd"].index("--fg-mult")
        self.assertEqual(d["viewer_cmd"][i + 1], "3")
        self.ex.assert_not_called()

    def test_dry_run_dlss(self):
        self.settings["dlss"] = {"enabled": True}
        self.settings["reflex"] = True
        _, out = self.run_main(["--dry-run"] + CMD)
        d = json.loads(out)
        self.assertEqual(d["game_cmd"], CMD + ["-graphicsadapter=0"])
        self.assertEqual(d["env"]["LOW_LATENCY_LAYER"], "1")
        self.assertEqual(d["env"]["ROCR_VISIBLE_DEVICES"], "1")
        self.assertEqual(d["env"]["VKD3D_FILTER_DEVICE_NAME"], "Radeon B (RADV)")

    def vrr_calls(self, policy, **settings):
        """The kscreen-doctor switches of one vrr_set + vrr_restore, with DP-2 as the main monitor."""
        doc = {"outputs": [{"name": "DP-3", "enabled": True, "priority": 2, "vrrPolicy": 2},
                           {"name": "DP-2", "enabled": True, "priority": 1, "vrrPolicy": policy}]}
        calls = []

        def run(argv, **kw):
            calls.append(argv[1])
            return mock.Mock(returncode=0, stdout=json.dumps(doc))
        with mock.patch.object(w.subprocess, "run", run):
            was = w.vrr_set(dict({"vrr_off": True, "output": ""}, **settings))
            if was:
                w.vrr_restore(was)
        return [c for c in calls if c != "-j"]

    def test_vrr_without_a_monitor_name_takes_the_main_one(self):
        self.assertEqual(self.vrr_calls(2), ["output.DP-2.vrrpolicy.never", "output.DP-2.vrrpolicy.automatic"])

    def test_vrr_is_switched_off_even_when_the_saved_setting_says_no(self):
        self.settings["vrr_off"] = False
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            self.run_main(CMD)
        ks = [c[0][1] for c in self.calls if c[0][0] == "kscreen-doctor" and c[0][1] != "-j"]
        self.assertEqual(ks, ["output.DP-1.vrrpolicy.never", "output.DP-1.vrrpolicy.automatic"])

    def test_builtin_viewer_is_held_above_the_game_too(self):
        js = os.path.join(self.tmp.name, "above.js")
        open(js, "w").close()

        def run(argv, **kw):
            self.calls.append((list(argv), kw))
            return mock.Mock(returncode=0, stdout="7")
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen()), mock.patch.object(w.subprocess, "run", run), \
                mock.patch.object(w, "KWIN_SCRIPT", js):
            self.run_main(CMD)
        w.kwinrule.install.assert_called_once()
        q = [c[0][3].rsplit(".", 1)[1] for c in self.calls if c[0][0] == "qdbus6"]
        self.assertEqual(q, ["loadScript", "run", "unloadScript"])

    def test_vrr_goes_back_to_what_it_was(self):
        self.assertEqual(self.vrr_calls(1), ["output.DP-2.vrrpolicy.never", "output.DP-2.vrrpolicy.always"])
        self.assertEqual(self.vrr_calls(0), [])
        self.assertEqual(self.vrr_calls(2, vrr_off=False), [])

    STEAM = ["/s/reaper", "SteamLaunch", "AppId=7", "--", "/s/_v2-entry-point", "--verb=waitforexitandrun", "--", "/s/proton", "waitforexitandrun"]

    def test_steam_command_without_container_and_motion_vectors(self):
        self.settings.update(generator="amd", use_mv=True, mult=25, dlss={"enabled": True})
        game = os.path.join(self.tmp.name, "g.exe")
        open(game, "w").close()
        rc, _ = self.run_main(self.STEAM + [game])              # no motion data: the game exactly as Steam wanted it
        self.assertEqual((rc, self.ex.call_args.args[1]), ("exec", self.STEAM + [game]))
        self.assertIn("motion data", self.notes[0])
        kit, top = os.path.join(self.tmp.name, "kit"), os.path.join(self.tmp.name, "steamapps", "common", "W")
        for f in [os.path.join(kit, n) for n in w.mvkit.KIT_FILES] + [os.path.join(top, n) for n in
                  ("start.exe", "bin/x64/w.exe", "bin/x64_dx12/w.exe", "bin/x64_dx12/libxess.dll")]:
            os.makedirs(os.path.dirname(f), exist_ok=True)
            open(f, "w").close()
        with mock.patch.object(w.mvkit, "KIT", kit), mock.patch.object(w.mvkit.shutil, "which", return_value="/usr/bin/bwrap"), \
                mock.patch.dict(w.os.environ, {"SteamAppId": "292030"}):
            _, out = self.run_main(["--dry-run"] + self.STEAM + [os.path.join(top, "start.exe")])
        d = json.loads(out)
        c = d["game_cmd"]
        self.assertEqual(c[:5], self.STEAM[:4] + ["bwrap"])
        self.assertEqual(c[c.index("--overlay") + 3], os.path.join(top, "bin", "x64_dx12"))     # only that folder
        self.assertEqual(c[c.index("--overlay") - 1], kit)
        self.assertEqual(c[-3:], ["/s/proton", "waitforexitandrun", os.path.join(top, "start.exe")])
        self.assertEqual(d["generator"], "amd")
        self.assertEqual(d["env"]["DXVK_FILTER_DEVICE_UUID"], "0b")
        self.ex.reset_mock()
        _, out = self.run_main(["--dry-run"] + self.STEAM + [game])
        self.assertIn("motion data", json.loads(out)["problems"][0])
        self.ex.assert_not_called()
        w.os.environ["MEAT3_FG_WITHOUT_MOTION"] = "1"
        _, out = self.run_main(["--dry-run"] + self.STEAM + [game, "-x"])
        d = json.loads(out)
        self.assertEqual(d["game_cmd"], self.STEAM[:4] + ["/s/proton", "waitforexitandrun", game, "-x"])
        self.assertEqual(d["generator"], "builtin")
        self.assertEqual(d["env"]["DXVK_FILTER_DEVICE_UUID"], "0b")
        self.assertEqual(d["viewer_cmd"][d["viewer_cmd"].index("--fg-mult") + 1], "2")

    def test_protected_game_starts_exactly_as_steam_wanted(self):
        game = os.path.join(self.tmp.name, "g.exe")
        open(game, "w").close()
        os.mkdir(os.path.join(self.tmp.name, "EasyAntiCheat"))
        w.os.environ["LD_LIBRARY_PATH"] = "/steam/rt"
        rc, _ = self.run_main(self.STEAM + [game])
        self.assertEqual(rc, "exec")
        self.assertEqual(self.ex.call_args.args[1], self.STEAM + [game])
        self.assertEqual(w.os.environ["LD_LIBRARY_PATH"], "/steam/rt")
        self.assertIn("cheat protection", self.notes[0])
        self.assertEqual(self.calls, [])

    def test_identical_cards_no_name_filter(self):
        self.gpus[1]["device"] = self.gpus[0]["device"]
        _, out = self.run_main(["--dry-run"] + CMD)
        self.assertNotIn("DXVK_FILTER_DEVICE_NAME", json.loads(out)["env"])

    def test_happy_path(self):
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        self.ex.assert_not_called()
        ks = [c[0][1] for c in self.calls if c[0][0] == "kscreen-doctor" and c[0][1] != "-j"]
        self.assertEqual(ks, ["output.DP-1.vrrpolicy.never", "output.DP-1.vrrpolicy.automatic"])
        viewer = [p for n, p in self.procs if n == core_viewer()][0]
        self.assertTrue(viewer.terminated)
        d = self.last()
        self.assertTrue(d["ok"])
        self.assertEqual((d["exit"], d["mult"], d["fg_pci"], d["game_pci"]), (7, 3, A, B))
        game_env = [c[1]["env"] for c in self.calls if c[0][0] == "/games/sn2"][0]
        self.assertEqual(game_env["WDB_TW_LAYER"], "1")

    def test_last_run_not_ok_when_viewer_dies(self):
        def popen(argv, **kw):
            p = FakeProc(7 if argv[0] == "/games/sn2" else 0)
            if argv[0] != "/games/sn2":
                p.poll, p.returncode = (lambda: 2), 2
            return p
        with mock.patch.object(w.subprocess, "Popen", popen), mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertIn("viewer ended", d["problems"][0])

    def test_vrr_restored_when_game_fails(self):
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen(game_raises=True)), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, "exec")        # falls back to the plain command
        ks = [c[0][1] for c in self.calls if c[0][0] == "kscreen-doctor" and c[0][1] != "-j"]
        self.assertEqual(ks, ["output.DP-1.vrrpolicy.never", "output.DP-1.vrrpolicy.automatic"])
        self.assertTrue([p for n, p in self.procs if n == core_viewer()][0].terminated)
        self.ex.assert_called_once_with(CMD[0], CMD)

    def test_viewer_env_clean(self):
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            self.run_main(CMD)
        venv = [c[1]["env"] for c in self.calls if c[0][0] == core_viewer()][0]
        for k in core.VIEWER_ENV_DROP:
            self.assertNotIn(k, venv)
        self.assertIn("SteamAppId", venv)

    def test_doctor(self):
        rc, out = self.run_main(["doctor"])
        self.assertEqual((rc, out.strip()), (0, "ready"))
        with mock.patch.object(w.core, "preflight", lambda *a, **k: ["p1", "p2"]):
            rc, out = self.run_main(["doctor"])
        self.assertEqual((rc, out.split()), (1, ["p1", "p2"]))


class BlockingProc(FakeProc):
    """A process that runs until terminated."""
    def __init__(self):
        super().__init__(0)
        self.done = threading.Event()

    def wait(self, timeout=None):
        if not self.done.wait(timeout if timeout is not None else 10):
            raise w.subprocess.TimeoutExpired("x", timeout)
        return 0

    def poll(self):
        return 0 if self.done.is_set() else None

    def terminate(self):
        self.terminated = True
        self.done.set()


class AmdWrapperTest(unittest.TestCase):
    run_main, last, fake_run, fake_popen = (WrapperTest.run_main, WrapperTest.last, WrapperTest.fake_run,
                                                   WrapperTest.fake_popen)

    def setUp(self):
        WrapperTest.setUp(self)
        self.settings.update(generator="amd", use_mv=True, dlss={"enabled": True})
        self.shm = os.path.join(self.tmp.name, "wdb-fgb")
        patches = [mock.patch.object(w, "SHM_PATH", self.shm),
                   mock.patch.object(w, "RESTART_PAUSE", 0.01),
                   mock.patch.object(w.core, "find_proton", lambda env: "/p/GE"),
                   mock.patch.object(w, "BRIDGE", "/b/fgbridge"), mock.patch.object(w, "HELPER_DIR", "/h"),
                   mock.patch.object(w, "XPASS", os.path.join(self.tmp.name, "no-xpass")),
                   mock.patch.object(w, "KWIN_SCRIPT", os.path.join(self.tmp.name, "no.js"))]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)
        self.helpers = []

    def amd_popen(self, bridge_raises=False):
        second = threading.Event()

        def popen(argv, **kw):
            self.calls.append((list(argv), kw))
            if argv[0] == "/b/fgbridge":
                if bridge_raises:
                    raise OSError("no bridge")
                p = FakeProc()
            elif argv[0] == "python3":
                if not self.helpers:
                    p = FakeProc(3)                      # the game's buffers changed: exits with 3 at once
                else:
                    p = BlockingProc()
                    second.set()
                self.helpers.append(p)
            else:                                        # the game: runs until the second helper is up
                game = FakeProc(7)
                game.wait = lambda timeout=None: (second.wait(5), 7)[1]
                p = game
            self.procs.append((argv[0], p))
            return p
        return popen

    def test_dry_run_amd(self):
        _, out = self.run_main(["--dry-run"] + CMD)
        d = json.loads(out)
        self.assertNotIn("viewer_cmd", d)
        self.assertEqual(d["generator"], "amd")
        self.assertEqual(d["bridge_cmd"], ["/b/fgbridge", "--pci", A])
        self.assertEqual(d["helper_cmd"], core.helper_argv("/p/GE", helper_dir="/h"))
        self.assertEqual(d["helper_env"]["DRI_PRIME"], "pci-0000_03_00_0")
        self.assertEqual(d["helper_env"]["FSR4_UPGRADE"], "1")

    def test_happy_path_amd(self):
        open(self.shm, "w").close()
        with mock.patch.object(w.subprocess, "Popen", self.amd_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        names = [c[0][0] for c in self.calls if c[0][0] in ("/b/fgbridge", "python3", "/games/sn2")]
        self.assertEqual(sorted(names), ["/b/fgbridge", "/games/sn2", "python3", "python3"])
        self.assertEqual(names[0], "/b/fgbridge")
        self.assertEqual(names.count("python3"), 2)        # restarted once after exit code 3
        self.assertNotIn(core.VIEWER, [c[0][0] for c in self.calls])
        h = [c for c in self.calls if c[0][0] == "python3"][0]
        self.assertEqual(h[1]["cwd"], "/h")
        self.assertEqual(h[1]["env"]["FSR4_UPGRADE"], "1")
        self.assertEqual(h[1]["env"]["DRI_PRIME"], "pci-0000_03_00_0")
        self.assertTrue(dict(self.procs)["/b/fgbridge"].terminated)
        self.assertTrue(self.helpers[1].terminated)
        ks = [c[0][1] for c in self.calls if c[0][0] == "kscreen-doctor" and c[0][1] != "-j"]
        self.assertEqual(ks, ["output.DP-1.vrrpolicy.never", "output.DP-1.vrrpolicy.automatic"])
        d = self.last()
        self.assertEqual((d["ok"], d["generator"], d["exit"]), (True, "amd", 7))
        self.assertFalse(os.path.exists(self.shm))
        for n in ("fg-bridge.log", "fg-helper.log"):
            self.assertTrue(os.path.exists(os.path.join(self.state, n)))

    def test_last_run_not_ok_without_amd_model(self):
        """The helper refuses (exit 4) when AMD's trained model is missing: the game runs, the record must not say ok."""
        def popen(argv, **kw):
            self.calls.append((list(argv), kw))
            if argv[0] == "python3":
                p = FakeProc(4)
                self.helpers.append(p)
            elif argv[0] == "/b/fgbridge":
                p = FakeProc()
            else:
                p = FakeProc(7)
                p.wait = lambda timeout=None: (time.sleep(0.2), 7)[1]
            return p
        with mock.patch.object(w.subprocess, "Popen", popen), mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertEqual(len(self.helpers), 1)
        self.assertIn("trained model", " ".join(d["problems"]))

    def test_last_run_not_ok_when_bridge_dies(self):
        def popen(argv, **kw):
            p = FakeProc(7 if argv[0] == "/games/sn2" else 0)
            if argv[0] == "/b/fgbridge":
                p.poll, p.returncode = (lambda: 1), 1
            return p
        with mock.patch.object(w.subprocess, "Popen", popen), mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertIn("bridge ended", " ".join(d["problems"]))

    def test_kwin_rule_installed_for_amd_and_failure_is_recorded(self):
        with mock.patch.object(w.subprocess, "Popen", self.amd_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            self.run_main(CMD)
        w.kwinrule.install.assert_called_once()
        self.assertTrue(self.last()["ok"])
        self.helpers = []
        with mock.patch.object(w.subprocess, "Popen", self.amd_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()), \
                mock.patch.object(w.kwinrule, "install", mock.Mock(side_effect=ValueError("old layout"))):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, 7)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertIn("old layout", " ".join(d["problems"]))

    def test_shm_removal_attempted(self):
        with mock.patch.object(w.subprocess, "Popen", self.amd_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()), \
                mock.patch.object(w.os.path, "lexists", lambda p: True), \
                mock.patch.object(w.os, "unlink") as ul:
            self.run_main(CMD)
        ul.assert_called_with(self.shm)

    def test_bridge_fails_game_starts_plainly(self):
        with mock.patch.object(w.subprocess, "Popen", self.amd_popen(bridge_raises=True)), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            rc, _ = self.run_main(CMD)
        self.assertEqual(rc, "exec")
        self.ex.assert_called_once_with(CMD[0], CMD)
        d = self.last()
        self.assertFalse(d["ok"])
        self.assertIn("no bridge", d["problems"][0])
        self.assertEqual(self.helpers, [])
        ks = [c[0][1] for c in self.calls if c[0][0] == "kscreen-doctor" and c[0][1] != "-j"]
        self.assertEqual(ks[-1], "output.DP-1.vrrpolicy.automatic")

    def test_builtin_still_uses_viewer(self):
        self.settings["generator"] = "builtin"
        with mock.patch.object(w.subprocess, "Popen", self.fake_popen()), \
                mock.patch.object(w.subprocess, "run", self.fake_run()):
            self.run_main(CMD)
        self.assertEqual(self.last()["generator"], "builtin")
        self.assertIn(core.VIEWER, [c[0][0] for c in self.calls])


def core_viewer():
    return core.VIEWER


if __name__ == "__main__":
    unittest.main()
