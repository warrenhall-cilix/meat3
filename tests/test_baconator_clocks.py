"""Hold GPU clocks while the Baconator is on (ruling 52, meat3/core/clockhold.py): the pure decisions, the hold against
fake sysfs trees, the daemon's socket commands, crash recovery from the state file, and the CLI."""
import contextlib
import errno
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from meat3.core import baconator as bcn  # noqa: E402
from meat3.core import clockhold as ch  # noqa: E402
from meat3.core import config  # noqa: E402

A, B, NV, NV2, IGPU = "0000:03:00.0", "0000:07:00.0", "0000:0a:00.0", "0000:0b:00.0", "0000:00:02.0"
SCLK = "0: 500Mhz\n1: 2540Mhz *\n2: 3050Mhz\n"


def card(sys_root, pci, vendor="0x1002", device="0x7550", driver="amdgpu", boot="0", level="auto", cls="0x030000"):
    d = os.path.join(sys_root, "bus", "pci", "devices", pci)
    os.makedirs(d)
    for name, val in (("class", cls), ("vendor", vendor), ("device", device), ("boot_vga", boot)):
        with open(os.path.join(d, name), "w") as f:
            f.write(val + "\n")
    os.symlink(f"../../../bus/pci/drivers/{driver}", os.path.join(d, "driver"))
    if level is not None:
        with open(os.path.join(d, ch.LEVEL_FILE), "w") as f:
            f.write(level + "\n")
        with open(os.path.join(d, "pp_dpm_sclk"), "w") as f:
            f.write(SCLK)
        with open(os.path.join(d, "gpu_busy_percent"), "w") as f:
            f.write("69\n")
    return d


def gpus_of(sys_root):
    return bcn.sysfs_gpus(sys_root)


def on(**kw):
    return {**bcn.normalise({}), bcn.SWITCH_KEY: True, "hold_clocks": True, **kw}


class Decisions(unittest.TestCase):
    def test_plan_hold(self):
        self.assertEqual(ch.plan_hold("auto"), ("write", "high"))
        self.assertEqual(ch.plan_hold("low"), ("write", "high"))
        self.assertEqual(ch.plan_hold("profile_standard"), ("write", "high"))
        self.assertEqual(ch.plan_hold("high")[0], "skip")              # someone's own high: not ours to restore
        self.assertIn("manual", ch.plan_hold("manual")[1])               # hand-set masks a level write would wipe
        self.assertEqual(ch.plan_hold(None)[0], "skip")
        self.assertEqual(ch.plan_hold("turbo")[0], "skip")

    def test_plan_restore(self):
        self.assertEqual(ch.plan_restore("auto", "high", "high"), ("write", "auto"))
        self.assertEqual(ch.plan_restore("low", "high", "high"), ("write", "low"))       # not "auto" blindly
        what, why = ch.plan_restore("auto", "high", "manual")                            # changed meanwhile
        self.assertEqual(what, "leave")
        self.assertIn("changed to manual", why)
        self.assertEqual(ch.plan_restore("auto", "high", "auto")[0], "none")
        self.assertEqual(ch.plan_restore("auto", "high", None)[0], "leave")

    def test_wanted_follows_switch_option_and_pair(self):
        gpus = [{"pci": A, "vendor": "0x1002", "device": "0x7550", "driver": "amdgpu", "boot_vga": True},
                {"pci": B, "vendor": "0x1002", "device": "0x7550", "driver": "amdgpu"}]
        self.assertEqual(ch.wanted(on(), gpus)[0], [A, B])
        self.assertEqual(ch.wanted(on(hold_clocks=False), gpus)[0], [])
        self.assertEqual(ch.wanted({**on(), bcn.SWITCH_KEY: False}, gpus)[0], [])
        self.assertEqual(ch.wanted(bcn.normalise({"hold_clocks": True}), gpus)[0], [])   # no switch key: Off
        self.assertEqual(ch.wanted(on(), gpus[:1])[0], [])                                 # pair not usable
        self.assertEqual(ch.wanted(on(same_device=True), gpus[:1])[0], [A])                # one-card test pair
        nv = [dict(g, vendor="0x10de", driver="nvidia") for g in gpus]
        cards, notes = ch.wanted(on(), nv)
        self.assertEqual(cards, [])
        self.assertIn("not an AMD card", notes[A])

    def test_setting_is_validated_and_not_a_layer_knob(self):
        self.assertEqual(bcn.validate({"hold_clocks": 1}), {"hold_clocks": True})
        with self.assertRaises(ValueError):
            bcn.validate({"hold_clocks": "maybe"})
        self.assertNotIn("hold", bcn.render_conf(on()).lower())

    def test_status_rows(self):
        rows = ch.status_rows_text({"cards": [{"pci": A, "level": "high", "held": True, "sclk_mhz": 3050.0, "busy": 69},
                                              {"pci": B, "level": "auto", "held": False, "sclk_mhz": None,
                                               "busy": None, "note": "no control"}]})
        self.assertEqual(rows[0], f"{A}  level high, held by meat3, 3050 MHz, 69% busy")
        self.assertEqual(rows[1], f"{B}  level auto, not held, — MHz; no control")
        self.assertEqual(ch.current_mhz(SCLK), 2540.0)
        self.assertIsNone(ch.current_mhz("0: 500Mhz\n"))


class Hold(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="meat3-clk-")
        self.sys = os.path.join(self.tmp, "sys")
        self.state = os.path.join(self.tmp, "var", "clock_hold.json")
        self.logs = []
        self.h = ch.ClockHold(self.sys, self.state, log=self.logs.append)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def lvl(self, pci):
        with open(os.path.join(self.sys, "bus", "pci", "devices", pci, ch.LEVEL_FILE)) as f:
            return f.read().strip()

    def set_lvl(self, pci, v):
        with open(os.path.join(self.sys, "bus", "pci", "devices", pci, ch.LEVEL_FILE), "w") as f:
            f.write(v + "\n")

    def saved(self):
        with open(self.state) as f:
            return json.load(f)

    def test_two_identical_cards_held_and_restored_exactly(self):
        card(self.sys, A, boot="1", level="auto")
        card(self.sys, B, level="low")                      # the user's own level on B
        card(self.sys, IGPU, vendor="0x8086", device="0xa780", driver="i915", level=None)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("high", "high"))
        self.assertEqual(self.saved(), {A: {"saved": "auto", "wrote": "high"}, B: {"saved": "low", "wrote": "high"}})
        st = self.h.status()
        self.assertTrue(st["active"])
        self.assertEqual([(r["pci"], r["level"], r["held"], r["sclk_mhz"], r["busy"]) for r in st["cards"]],
                         [(A, "high", True, 2540.0, 69), (B, "high", True, 2540.0, 69)])
        self.assertEqual(st["line"], "Holding 2 cards at the highest clocks")
        writes = []
        real = self.h._write_level
        with mock.patch.object(self.h, "_write_level", side_effect=lambda *x: writes.append(x) or real(*x)), \
                mock.patch.object(self.h, "_save", side_effect=lambda: writes.append("save")):
            self.h.reconcile(on(), g)                       # steady state: nothing written again
        self.assertEqual(writes, [])
        self.h.reconcile({**on(), bcn.SWITCH_KEY: False}, g)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "low"))
        self.assertFalse(os.path.exists(self.state))
        self.assertFalse(self.h.status()["active"])

    def test_option_cleared_and_pair_change_release(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        self.h.reconcile(on(hold_clocks=False), g)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "auto"))
        self.h.reconcile(on(), g)
        self.h.reconcile(on(same_device=True, gpu_a=A, gpu_b=A), g)      # the pair is now A alone: B goes back
        self.assertEqual((self.lvl(A), self.lvl(B)), ("high", "auto"))
        self.assertEqual(self.saved(), {A: {"saved": "auto", "wrote": "high"}})

    def test_changed_meanwhile_is_left_and_not_fought(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        self.set_lvl(B, "profile_peak")                     # someone else (CoreCtrl, the Overclock tab) took B
        self.h.reconcile(on(), g)
        self.h.reconcile(on(), g)
        self.assertEqual(self.lvl(B), "profile_peak")       # not taken back
        self.assertTrue(any("changed to profile_peak" in x and B in x for x in self.logs))
        self.h.reconcile({**on(), bcn.SWITCH_KEY: False}, g)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "profile_peak"))
        self.h.reconcile(on(), g)                           # a new hold (switch On again) takes it, and saves theirs
        self.assertEqual(self.lvl(B), "high")
        self.assertEqual(self.saved()[B], {"saved": "profile_peak", "wrote": "high"})

    def test_changed_meanwhile_at_release(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        self.set_lvl(A, "manual")
        self.h.release_all()                                 # the daemon stops
        self.assertEqual((self.lvl(A), self.lvl(B)), ("manual", "auto"))
        self.assertTrue(any("changed to manual" in x for x in self.logs))

    def test_one_card_test_pair(self):
        card(self.sys, A, boot="1")
        g = gpus_of(self.sys)
        self.h.reconcile(on(same_device=True), g)
        self.assertEqual(self.lvl(A), "high")
        self.assertEqual([r["pci"] for r in self.h.status()["cards"]], [A])
        self.h.release_all()
        self.assertEqual(self.lvl(A), "auto")

    def test_non_amd_pair_is_never_touched(self):
        card(self.sys, NV, vendor="0x10de", device="0x2c02", driver="nvidia", boot="1")
        card(self.sys, NV2, vendor="0x10de", device="0x2c02", driver="nvidia")
        self.h.reconcile(on(), gpus_of(self.sys))
        self.assertEqual((self.lvl(NV), self.lvl(NV2)), ("auto", "auto"))
        self.assertFalse(os.path.exists(self.state))
        st = self.h.status()
        self.assertEqual([r["held"] for r in st["cards"]], [False, False])
        self.assertIn("not an AMD card", st["cards"][0]["note"])
        self.assertEqual(st["line"], "Holding 0 of 2 cards (see each card's note)")

    def test_cards_outside_the_pair_are_never_touched(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        card(self.sys, "0000:0c:00.0", device="0x744c")    # a third AMD card of another model
        self.h.reconcile(on(), gpus_of(self.sys))
        self.assertEqual(self.lvl("0000:0c:00.0"), "auto")

    def test_missing_or_read_only_control_refused_cleanly(self):
        card(self.sys, A, boot="1", level=None)
        card(self.sys, B)
        os.chmod(os.path.join(self.sys, "bus", "pci", "devices", B, ch.LEVEL_FILE), 0o444)
        self.h.reconcile(on(), gpus_of(self.sys))
        st = {r["pci"]: r for r in self.h.status()["cards"]}
        self.assertFalse(st[A]["held"])
        self.assertIn("no power_dpm_force_performance_level", st[A]["note"])
        self.assertIsNone(st[A]["level"])
        if os.geteuid() != 0:                               # root writes a 0444 file anyway
            self.assertIn("not writable", st[B]["note"])
            self.assertEqual(self.lvl(B), "auto")
        else:
            self.assertEqual(self.lvl(B), "high")
            self.h.release_all()

    def test_manual_and_pinned_cards_left_alone(self):
        card(self.sys, A, boot="1", level="manual")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g, pinned=frozenset({B}))
        self.assertEqual((self.lvl(A), self.lvl(B)), ("manual", "auto"))
        notes = {r["pci"]: r["note"] for r in self.h.status()["cards"]}
        self.assertIn("manual", notes[A])
        self.assertIn("clock pin", notes[B])

    def test_symlinked_control_outside_the_tree_is_refused(self):
        card(self.sys, A, boot="1", level=None)
        card(self.sys, B)
        outside = os.path.join(self.tmp, "victim")
        with open(outside, "w") as f:
            f.write("auto\n")
        os.symlink(outside, os.path.join(self.sys, "bus", "pci", "devices", A, ch.LEVEL_FILE))
        self.h.reconcile(on(), gpus_of(self.sys))
        with open(outside) as f:
            self.assertEqual(f.read(), "auto\n")
        self.assertIn("refusing write", {r["pci"]: r["note"] for r in self.h.status()["cards"]}[A])
        self.assertNotIn(A, self.saved())

    def test_crash_restore_from_the_state_file(self):
        card(self.sys, A, boot="1", level="high")
        card(self.sys, B, level="manual")                    # changed by someone since the crash
        os.makedirs(os.path.dirname(self.state))
        with open(self.state, "w") as f:
            json.dump({A: {"saved": "low", "wrote": "high"}, B: {"saved": "auto", "wrote": "high"},
                       "../../etc": {"saved": "auto", "wrote": "high"}, "0000:0d:00.0": {"saved": "x", "wrote": "high"}}, f)
        self.assertEqual(self.h.recover(), 2)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("low", "manual"))
        self.assertFalse(os.path.exists(self.state))
        self.assertEqual(sum("bad entry" in x for x in self.logs), 2)
        self.assertEqual(self.h.recover(), 0)               # nothing left to do

    def test_crash_mid_hold_then_restart(self):
        card(self.sys, A, boot="1")
        card(self.sys, B, level="low")
        self.h.reconcile(on(), gpus_of(self.sys))
        h2 = ch.ClockHold(self.sys, self.state, log=self.logs.append)        # SIGKILL: no release; a new daemon
        h2.recover()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "low"))
        h2.reconcile(on(), gpus_of(self.sys))                                 # and the switch is still On
        self.assertEqual(self.saved(), {A: {"saved": "auto", "wrote": "high"}, B: {"saved": "low", "wrote": "high"}})
        h2.release_all()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "low"))

    def test_unreadable_level_is_unknown_not_changed(self):
        # review: a card in reset or runtime-suspended answers EBUSY/EPERM; the record must survive and be restored
        card(self.sys, A, boot="1")
        card(self.sys, B, level="low")
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        busy = {B}
        real = self.h._level_now
        with mock.patch.object(self.h, "_level_now", side_effect=lambda pci: (None, True) if pci in busy else real(pci)):
            self.h.reconcile(on(), g)                                         # B unreadable while held
            self.assertIn(B, self.h.held)
            self.assertNotIn(B, self.h.overridden)
            self.h.reconcile({**on(), bcn.SWITCH_KEY: False}, g)              # switch-off while B is unreadable
            self.assertEqual(self.lvl(A), "auto")
            self.assertEqual(self.saved(), {B: {"saved": "low", "wrote": "high"}})
        self.h.reconcile({**on(), bcn.SWITCH_KEY: False}, g)                  # readable again: restored
        self.assertEqual(self.lvl(B), "low")
        self.assertFalse(os.path.exists(self.state))

    def test_unreadable_at_stop_is_kept_for_the_next_start(self):
        card(self.sys, A, boot="1")
        card(self.sys, B, level="low")
        self.h.reconcile(on(), gpus_of(self.sys))
        with mock.patch.object(self.h, "_level_now", return_value=(None, True)):
            self.h.release_all()
        self.assertEqual(self.saved(), {A: {"saved": "auto", "wrote": "high"}, B: {"saved": "low", "wrote": "high"}})
        self.h._owner_fd and os.close(self.h._owner_fd)
        h2 = ch.ClockHold(self.sys, self.state, log=self.logs.append)
        self.assertEqual(h2.recover(), 2)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "low"))

    def test_level_read_errors_are_classified(self):
        card(self.sys, A, boot="1")
        with mock.patch("builtins.open", side_effect=OSError(errno.EBUSY, "busy")):
            self.assertEqual(self.h._level_now(A), (None, True))
        with mock.patch("builtins.open", side_effect=OSError(errno.ENODEV, "gone")):
            self.assertEqual(self.h._level_now(A), (None, False))
        self.assertEqual(self.h._level_now(B), (None, False))                 # no such card
        self.assertEqual(self.h._level_now(A), ("auto", False))

    def test_no_hold_after_release_all(self):
        # review: a request during shutdown must not re-take the hold after the release
        card(self.sys, A, boot="1")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.h.reconcile(on(), g)
        self.h.release_all()
        self.h.reconcile(on(), g)
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "auto"))
        self.assertFalse(os.path.exists(self.state))

    def test_second_instance_never_restores_the_first(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        g = gpus_of(self.sys)
        self.assertEqual(self.h.recover(), 0)
        self.h.reconcile(on(), g)
        h2 = ch.ClockHold(self.sys, self.state, log=self.logs.append)
        self.assertEqual(h2.recover(), 0)
        h2.reconcile(on(), g)
        h2.release_all()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("high", "high"))
        self.assertIn(A, self.saved())
        self.assertTrue(any("another meat3d owns" in x for x in self.logs))
        self.h.release_all()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "auto"))

    def test_pin_change_waits_for_and_sees_the_hold(self):
        card(self.sys, A, boot="1")
        card(self.sys, B)
        with self.h.pin_change(A) as held:
            self.assertFalse(held)
        self.h.reconcile(on(), gpus_of(self.sys))
        with self.h.pin_change(A) as held:
            self.assertTrue(held)

    def test_state_file_is_on_tmpfs(self):
        self.assertTrue(ch.STATE_FILE.startswith("/run/"))

    def test_bad_pci_never_becomes_a_path(self):
        with self.assertRaises(ValueError):
            self.h._write_level("../../../etc", "high")
        with self.assertRaises(ValueError):
            self.h._write_level(A, "auto; reboot")


class Daemon(unittest.TestCase):
    """The socket commands against a fake sysfs tree: baconator_set hold_clocks, the switch, the status."""

    def setUp(self):
        from meat3.daemon import meat3d
        self.d = meat3d
        self.tmp = tempfile.mkdtemp(prefix="meat3-clk-d-")
        os.chmod(self.tmp, 0o755)
        self.saved = (config.PATH, meat3d.BACONATOR_CONF, meat3d.SYS_ROOT, meat3d.CLOCK_STATE)
        config.PATH = os.path.join(self.tmp, "etc", "config.json")
        config._cfg, config._user = None, {}
        config.load()
        meat3d.BACONATOR_CONF = os.path.join(self.tmp, "meat3", "wdb.conf")
        meat3d.SYS_ROOT = os.path.join(self.tmp, "sys")
        meat3d.CLOCK_STATE = os.path.join(self.tmp, "var", "clock_hold.json")
        meat3d._gpu_cache["t"] = -1e9
        card(meat3d.SYS_ROOT, A, boot="1")
        card(meat3d.SYS_ROOT, B, level="profile_standard")
        from meat3.backends.baconator import BaconatorBackend

        class Scanner:
            def poll(self): return []
            def close(self): pass
        self.st = meat3d.State([BaconatorBackend(scanner=Scanner(), layer={"installed": False})])
        self.h = meat3d.Handler.__new__(meat3d.Handler)
        self.h.state = self.st
        self.out = io.StringIO()
        self.redir = contextlib.redirect_stdout(self.out)
        self.redir.__enter__()

    def tearDown(self):
        self.redir.__exit__(None, None, None)
        config.PATH, self.d.BACONATOR_CONF, self.d.SYS_ROOT, self.d.CLOCK_STATE = self.saved
        config._cfg, config._user = None, {}
        self.d._gpu_cache["t"] = -1e9
        shutil.rmtree(self.tmp, ignore_errors=True)

    def lvl(self, pci):
        with open(os.path.join(self.d.SYS_ROOT, "bus", "pci", "devices", pci, ch.LEVEL_FILE)) as f:
            return f.read().strip()

    def call(self, req):
        return json.loads(json.dumps(self.h.dispatch(req, True), default=float))

    def test_option_switch_and_status(self):
        config.update_user({"experimental": {"accepted": True}})
        r = self.call({"cmd": "baconator_set", "settings": {"hold_clocks": True}})
        self.assertTrue(r["ok"], r)
        self.assertIs(r["settings"]["hold_clocks"], True)
        self.assertIs(config.get()["baconator"]["hold_clocks"], True)          # persisted with the other settings
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "profile_standard"))   # the switch is Off
        self.assertFalse(r["clocks"]["active"])
        self.assertEqual([c["pci"] for c in r["clocks"]["cards"]], [A, B])
        r = self.call({"cmd": "baconator_switch", "on": True})
        self.assertEqual((self.lvl(A), self.lvl(B)), ("high", "high"))
        self.assertEqual([(c["held"], c["sclk_mhz"], c["busy"]) for c in r["clocks"]["cards"]],
                         [(True, 2540.0, 69), (True, 2540.0, 69)])
        with open(self.d.CLOCK_STATE) as f:
            self.assertEqual(json.load(f)[B], {"saved": "profile_standard", "wrote": "high"})
        r = self.call({"cmd": "baconator_get"})
        self.assertTrue(r["clocks"]["active"])
        r = self.call({"cmd": "baconator_switch", "on": False})
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "profile_standard"))
        self.assertFalse(os.path.exists(self.d.CLOCK_STATE))
        self.assertIn(f"{B} performance level high -> profile_standard (restored)", self.out.getvalue())
        self.call({"cmd": "baconator_switch", "on": True})
        self.call({"cmd": "baconator_set", "settings": {"hold_clocks": False}})
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "profile_standard"))

    def test_daemon_stop_restores(self):
        config.update_user({"experimental": {"accepted": True}, "baconator": {"enabled": True, "hold_clocks": True}})
        self.st.reconcile_clocks()
        self.assertEqual(self.lvl(A), "high")
        self.st.clocks.release_all()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("auto", "profile_standard"))

    def test_clock_pin_wiring(self):
        # review: reconcile_clocks builds `pinned` from the backends, and a pin change on a held card is refused
        from meat3.backends.amdgpu import AmdGpuBackend

        class FakeAmd:
            kind, slot, clock_pin = "gpu", B, 2500
            _apply_clock_pin = AmdGpuBackend._apply_clock_pin

            def _set_clock_pin(self, meta, mhz):
                self.clock_pin = mhz
                return True, "set"

            def poll(self): return []
            def close(self): pass
        pinned_b, fake = FakeAmd(), FakeAmd()
        fake.slot, fake.clock_pin = A, 0
        st = self.d.State(self.st.backends + [pinned_b, fake])
        config.update_user({"experimental": {"accepted": True}, "baconator": {"enabled": True, "hold_clocks": True}})
        st.reconcile_clocks()
        self.assertEqual((self.lvl(A), self.lvl(B)), ("high", "profile_standard"))   # B has the pin: left alone
        ok, msg = fake._apply_clock_pin({}, 2500)                                   # A is held: refused
        self.assertFalse(ok)
        self.assertIn("clock hold", msg)
        self.assertEqual(fake.clock_pin, 0)
        st.clocks.release_all()

    def test_startup_order(self):
        # review: apply_on_start (a boot perf_level or clock pin) runs before the first reconcile, or the hold would
        # report meat3's own boot values as someone else's override
        import inspect
        src = inspect.getsource(self.d.main)
        self.assertLess(src.index("state.clocks.recover()"), src.index("apply_on_start(state)"))
        self.assertLess(src.index("apply_on_start(state)"), src.index("state.reconcile_clocks()"))

    def test_no_new_write_path_from_the_socket(self):
        config.update_user({"experimental": {"accepted": True}})
        r = self.call({"cmd": "baconator_set", "settings": {"hold_clocks": True, "hold_path": "/etc/passwd"}})
        self.assertFalse(r["ok"])
        self.assertNotIn("hold_clocks", config.user_settings().get("baconator") or {})


class Cli(unittest.TestCase):
    def test_hold_clocks_on_and_off(self):
        from meat3 import baconator as cli
        body = {"ok": True, "settings": {"hold_clocks": True},
                "clocks": {"active": True, "line": "Holding 2 cards at the highest clocks",
                           "cards": [{"pci": A, "level": "high", "held": True, "sclk_mhz": 3050.0, "busy": 69}]}}
        sent = []
        with mock.patch.object(cli, "call", side_effect=lambda s, req: sent.append(req) or body), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(cli.main(["--socket", "/x", "hold-clocks", "on"]), 0)
        self.assertEqual(sent, [{"cmd": "baconator_set", "settings": {"hold_clocks": True}}])
        self.assertIn("Hold GPU clocks while active: on", out.getvalue())
        self.assertIn(f"{A}  level high, held by meat3, 3050 MHz, 69% busy", out.getvalue())
        with mock.patch.object(cli, "call", return_value={"ok": False, "msg": "accept the notice"}), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(cli.main(["--socket", "/x", "hold-clocks", "off"]), 1)
        self.assertIn("refused: accept the notice", err.getvalue())
        lines = [t for _s, t in cli.status_lines(body)]
        self.assertTrue(any(t.startswith("  Clocks     Holding 2 cards") for t in lines))
        self.assertIn("hold-clocks off", next(t for t in lines if "Clocks" in t))
        self.assertTrue(any(A in t and "held by meat3" in t for t in lines))
        self.assertEqual(cli.parse_settings(["hold_clocks=yes"]), {"hold_clocks": True})


if __name__ == "__main__":
    unittest.main()
