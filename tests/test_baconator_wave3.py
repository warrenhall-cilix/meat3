"""Wave 3 of Wendy's Double Baconator in meat3: the dependency profile text (grammar of wdb/docs/stage2b/
P6-depsync-audit.md section 4.1), the profile files render_conf names, the pending-knob list, and the statistics the
scanner takes from the new lines (AFR_PACE_INIT policy, AFR_PACE img_*, AFR_GATE, AFR_DEP_SYNC_TOTAL,
MIRROR_GPU_SELECT, HUD_SOURCE src=nvml)."""
import contextlib
import io
import os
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
from test_baconator_afr2b import L, line  # noqa: E402

RULES = """version 1            # first
image name=history policy=transfer when=always
image sig=2d:B8G8R8A8_UNORM:* ord=0 usage_has=color_attachment,sampled policy=replicate
image format=R16G16B16A16_SFLOAT extent=1280x720 mips=1 layers=1 samples=1 recon=persistent policy=transfer
image name="my rt" policy=discard
buffer anything at all
default policy=tolerate
recon sig=2d:B8G8R8A8_UNORM:1280x720 ord=* name="history" bytes=3686400 class=persistent
"""


class DepProfileGrammar(unittest.TestCase):
    def test_the_documented_example_and_every_selector_pass(self):
        self.assertEqual(bcn.parse_dep_profile(RULES), RULES.rstrip() + "\n")
        ex = ("version 1\n# wdb_smoke afr_accum\nimage name=wdb_smoke.afr_accum.history policy=transfer\n"
              "image sig=2d:B8G8R8A8_UNORM:*:m1:l1:s1:u0x13:f0x0:t0 ord=0 policy=transfer\n"
              "image name=wdb_smoke.afr_accum.transient policy=discard\ndefault policy=tolerate\n")
        self.assertEqual(bcn.parse_dep_profile(ex), ex)

    def test_text_is_normalised(self):
        self.assertEqual(bcn.parse_dep_profile("version 1\r\nimage name=a policy=transfer   \r\n\r\n\r\n"),
                         "version 1\nimage name=a policy=transfer\n")
        for empty in (None, "", "  \n\t\n"):
            self.assertEqual(bcn.parse_dep_profile(empty), "")

    def test_refusals_name_the_line(self):
        for text, want in (("image name=a policy=transfer", "line 1: the first line must be: version 1"),
                           ("version 2", "line 1"),
                           ("version 1\nversion 1", "line 2: version comes once"),
                           ("version 1\nfoo bar", "line 2: unknown directive 'foo'"),
                           ("version 1\nimage policy=transfer", "line 2: an image rule needs a selector"),
                           ("version 1\nimage name=a", "line 2: an image rule needs policy="),
                           ("version 1\nimage name=a policy=copy", "line 2: bad value for policy"),
                           ("version 1\nimage name=a policy=transfer when=never", "line 2: bad value for when"),
                           ("version 1\nimage color=red policy=transfer", "line 2: unknown key 'color'"),
                           ("version 1\nimage extent=10x policy=transfer", "bad value for extent"),
                           ("version 1\nimage usage_has=sampled,wet policy=transfer", "bad value for usage_has"),
                           ("version 1\nimage recon=maybe policy=transfer", "bad value for recon"),
                           ("version 1\nimage name=a policy=transfer junk", "is not key=value"),
                           ('version 1\nimage name="open policy=transfer', "a quote is not closed"),
                           ('version 1\nimage name="a\\nb" policy=transfer', "backslash"),
                           ("version 1\ndefault policy=tolerate\ndefault policy=discard", "line 3: only one default"),
                           ("version 1\ndefault when=always", "default needs policy="),
                           ("version 1\nrecon sig=2d:X ord=*", "recon needs sig=, ord= and class="),
                           ("version 1\nrecon sig=2d:X ord=* class=mostly", "bad value for class")):
            with self.assertRaises(ValueError, msg=text) as cm:
                bcn.parse_dep_profile(text)
            self.assertIn(want, str(cm.exception), text)

    def test_limits_and_characters(self):
        with self.assertRaisesRegex(ValueError, "at most 262144 bytes"):
            bcn.parse_dep_profile("version 1\n" + "# " + "x" * 270000 + "\n")
        with self.assertRaisesRegex(ValueError, "at most 4096 lines"):
            bcn.parse_dep_profile("version 1\n" + "# c\n" * 4096)
        # rehearsal F5: a learned profile of a real engine (about 20 KB, 96 lines: Superposition) is accepted
        learned = "version 1\n" + "".join("# evidence line %d %s\n" % (i, "x" * 120) for i in range(46)) + "".join(
            "image sig=2d:R16G16B16A16_SFLOAT:1920x1080x1:m1:l1:s1:u0x80097:f0x0:t0 ord=%d policy=discard when=written\n" % i for i in range(48))
        self.assertGreater(len(learned), 8192)
        self.assertTrue(bcn.parse_dep_profile(learned).startswith("version 1"))
        for bad in ("version 1\nimage name=a\x00 policy=transfer", "version 1\nimage name=a\x1b[2J policy=transfer",
                    "version 1\n# ‮ bidi", "version 1\nimage name=a\x9b policy=transfer"):
            with self.assertRaisesRegex(ValueError, "printable"):
                bcn.parse_dep_profile(bad)
        with self.assertRaisesRegex(ValueError, "expected text"):
            bcn.parse_dep_profile(["version 1"])
        self.assertEqual(bcn.parse_dep_profile("version 1\nimage name=a\tpolicy=transfer\n"),
                         "version 1\nimage name=a\tpolicy=transfer\n")


class Settings(unittest.TestCase):
    def test_new_settings_are_first_class(self):
        for k, d in (("pace_policy", "release"), ("depsync", "auto"), ("audit", "0")):  # depsync: ruling 54
            self.assertEqual(bcn.DEFAULTS[k], d)
        s = bcn.validate({"latency_site": "token", "pace_policy": "IMAGE", "depsync": "Auto", "audit": 3.0})
        self.assertEqual(s, {"latency_site": "token", "pace_policy": "image", "depsync": "auto", "audit": "3"})
        for bad in ({"pace_policy": "both"}, {"depsync": "yes"}, {"audit": "-1"}, {"audit": "1e3"}, {"audit": None}):
            with self.assertRaises(ValueError, msg=str(bad)):
                bcn.validate(bad)

    def test_every_knob_meat3_writes_is_owned_by_meat3(self):
        # a knob render_conf writes cannot also come in through extra, and the pending ones are knobs it writes
        self.assertTrue(bcn.PENDING_LAYER_KNOBS <= bcn.OWN_KNOBS)
        self.assertFalse(bcn.PENDING_LAYER_KNOBS & set(bcn.EXTRA_KNOBS))
        for knob in ("WDB_AFR_PACE_POLICY", "WDB_AFR_DEPSYNC", "WDB_AFR_AUDIT", "WDB_AFR_PROFILE"):  # the wave 3 knobs
            self.assertIn(knob, bcn.OWN_KNOBS)
            with self.assertRaises(ValueError, msg=knob):
                bcn.validate({"extra": [knob + "=1"]})

    def test_profile_knobs_and_the_profile_text(self):
        prof = bcn.validate_profile({"processes": ["G.exe"], "pace_policy": "image", "depsync": "auto", "audit": "50",
                                     "dep_profile": RULES, "latency_site": "token"})
        self.assertEqual((prof["pace_policy"], prof["depsync"], prof["audit"]), ("image", "auto", "50"))
        self.assertEqual(prof["dep_profile"], RULES.rstrip() + "\n")
        lines = bcn.profile_block("g", prof, "/run/x")
        path = bcn.dep_profile_path("g", prof["dep_profile"], "/run/x")
        self.assertRegex(path, r"^/run/x/wdb-dep-[0-9a-f]{16}\.txt$")
        # depsync auto is written empty: the layer's default (overrides a global off), not a given auto (ruling 54)
        self.assertNotIn("WDB_AFR_DEPSYNC=auto", lines)
        for want in ("WDB_AFR_PACE_POLICY=image", "WDB_AFR_DEPSYNC=", "WDB_AFR_AUDIT=50",
                     "WDB_AFR_LATENCY_SITE=token", "WDB_AFR_PROFILE=" + path):
            self.assertIn(want, lines)
        # a different text or game is a different file; the same is the same
        self.assertNotEqual(path, bcn.dep_profile_path("g", prof["dep_profile"] + "# x\n", "/run/x"))
        self.assertNotEqual(path, bcn.dep_profile_path("h", prof["dep_profile"], "/run/x"))
        # None / "" goes back to the global setting, a bad text is refused whole and names the line
        again = bcn.validate_profile({"dep_profile": None, "audit": "", "depsync": None}, prof)
        self.assertNotIn("dep_profile", again)
        self.assertNotIn("audit", again)
        with self.assertRaisesRegex(ValueError, "dep_profile line 2"):
            bcn.validate_profile({"dep_profile": "version 1\nbogus"}, prof)

    def test_files_only_for_games_the_conf_names_one_for(self):
        sec = {"profiles": {"a": {"processes": ["A.exe"], "dep_profile": "version 1\nimage name=a policy=transfer\n"},
                            "b": {"processes": ["B.exe"], "enabled": False, "dep_profile": "version 1\nimage name=b policy=transfer\n"},
                            "c": {"processes": ["C.exe"], "mode": "off", "dep_profile": "version 1\nimage name=c policy=transfer\n"},
                            "d": {"processes": ["D.exe"]}}}
        files = bcn.dep_profile_files(sec, "/t")
        self.assertEqual(len(files), 1)
        text = bcn.render_conf(sec, "/t")
        self.assertEqual(text.count("WDB_AFR_PROFILE="), 1)
        self.assertIn("WDB_AFR_PROFILE=" + next(iter(files)), text)

    def test_a_hand_edited_profile_text_cannot_inject_conf_lines(self):
        sec = {"profiles": {"a": {"processes": ["A.exe"], "dep_profile": "version 1\nWDB_MODE=recon\n"}}}
        self.assertNotIn("[process", bcn.render_conf(sec))          # refused whole: left out
        self.assertEqual(bcn.dep_profile_files(sec), {})


def feed(*lines):
    g = bcn.GameState()
    for ln in lines:
        g.feed_line(ln)
    return g.to_dict()


class Scanner(unittest.TestCase):
    def test_pace_policy_and_image_cadence(self):
        d = feed(L("AFR_PACE_INIT dev=D0 mode=auto alternating=1 force=0 alpha_pm=950 warmup=8 max_interval_us=100000 policy=image"),
                 L(line("AFR_PACE why=periodic dev=D0 mode=auto releases=100 win_releases=0 img_n=90 img_ft_us_p50=8000 "
                        "img_ft_us_p99=9000 img_alt_pm=137 hr_I_us=0 future=1")))
        self.assertEqual((d["pace_policy"], d["img_uneven_pct"]), ("image", 13.7))
        # no image times yet (img_n=0): the alternation is not a measurement
        self.assertIsNone(feed(L("AFR_PACE dev=D0 releases=5 win_releases=5 img_n=0 img_alt_pm=0"))["img_uneven_pct"])
        self.assertIsNone(feed(L("AFR_PACE dev=D0 releases=5 win_releases=5 win_alt_pm=10"))["img_uneven_pct"])
        d = feed(L("AFR_PACE_INIT dev=D0 policy=../x"), L("AFR_PACE dev=D0 releases=5 img_n=4 img_alt_pm=junk"))
        self.assertIsNone(d["pace_policy"])
        self.assertIsNone(d["img_uneven_pct"])

    def test_gate_site_and_share_of_frames_delayed(self):
        g = ("AFR_GATE why=periodic dev=D0 mode=low site=token decisions=%d gated=%d w_none=0 token_waits=9 token_L=2 "
             "fend=found fend_cand=1 fend_waiter=same fend_waits=9")
        d = feed(L(g % (200, 50)))
        self.assertEqual((d["gate_site"], d["gate_delayed_pct"]), ("token", 25.0))
        d = feed(L(g % (200, 50)), L("AFR_GATE why=periodic dev=D1 mode=low site=present decisions=4 gated=4"))
        self.assertEqual((d["gate_site"], d["gate_delayed_pct"]), ("token", 25.0))        # the busiest device
        d = feed(L("AFR_GATE why=destroy dev=D0 mode=off site=none decisions=0 gated=0"))
        self.assertEqual((d["gate_site"], d["gate_delayed_pct"]), ("none", None))
        d = feed(L("AFR_GATE dev=D0 site=token decisions=5 gated=9"))                      # more gated than decided: not trusted
        self.assertIsNone(d["gate_delayed_pct"])

    def test_dependency_synchronisation_per_frame(self):
        d = feed(L("AFR_DEP_SYNC_TOTAL dev=D0 tracked=2 refused=0 syncs=60 images=120 bytes=221184000 bytes_per_sync=3686400 "
                   "us_avg=379 us_max=1289 fails=0 skip_same_owner=0"))
        self.assertEqual((d["sync_mb_frame"], d["sync_ms_frame"]), (3.686, 0.379))
        d = feed(L("AFR_DEP_SYNC_TOTAL dev=D0 syncs=0 images=0 bytes=0 us_avg=0 fails=0"))
        self.assertEqual((d["sync_mb_frame"], d["sync_ms_frame"]), (0.0, 0.0))
        d = feed(L("AFR_DEP_SYNC_TOTAL dev=D0 syncs=x bytes=5"), L("AFR_DEP_SYNC dev=D0 frame=3 bytes=99 us=5"))
        self.assertIsNone(d["sync_mb_frame"])

    def test_which_gpu_is_device_a(self):
        d = feed(L('MIRROR_GPU_SELECT how=only_discrete a=0 bdf=0000:01:00.0 name="NVIDIA GeForce RTX 5080" '
                   'type=discrete candidates=0000:01:00.0'))
        self.assertEqual((d["gpu_a_index"], d["gpu_a_bdf"], d["gpu_a_name"], d["gpu_a_how"]),
                         (0, "0000:01:00.0", "NVIDIA GeForce RTX 5080", "only_discrete"))
        d = feed(L('MIRROR_GPU_SELECT how=knob a=1 bdf=- name="\x1b[2Jevil" type=other candidates=-', level="WARN"))
        self.assertEqual((d["gpu_a_index"], d["gpu_a_bdf"], d["gpu_a_how"]), (1, "", "knob"))
        self.assertNotIn("\x1b", d["gpu_a_name"])
        d = feed(L("MIRROR_GPU_SELECT how=bad/how a=999 bdf=nope"))
        self.assertEqual((d["gpu_a_index"], d["gpu_a_bdf"], d["gpu_a_how"], d["gpu_a_name"]), (None, None, None, None))

    def test_hud_source_nvml_only(self):
        self.assertEqual(feed(L("HUD_SOURCE src=nvml state=ok"))["hud_nvml"], "ok")
        self.assertEqual(feed(L("HUD_SOURCE src=nvml state=unavailable reason=timeout"))["hud_nvml"], "unavailable:timeout")
        for other in ("HUD_SOURCE src=amdgpu state=ok", "HUD_SOURCE src=nvml_util state=ok query=util",
                      "HUD_SOURCE src=nvml state=unavailable reason=../x/y"):
            self.assertNotEqual(feed(L(other))["hud_nvml"], "ok", other)
        self.assertEqual(feed(L("HUD_SOURCE src=nvml state=unavailable reason=../x"))["hud_nvml"], "unavailable")

    def test_absent_lines_leave_everything_none(self):
        d = feed(L("AFR_STATS why=periodic state=on off_reason=none frame=5 frames_a=3 frames_b=2 handovers=2"))
        for k in ("pace_policy", "img_uneven_pct", "gate_site", "gate_delayed_pct", "sync_mb_frame", "sync_ms_frame",
                  "gpu_a_index", "gpu_a_bdf", "gpu_a_name", "gpu_a_how", "hud_nvml"):
            self.assertIsNone(d[k], k)

    def test_fields_are_appended_not_reordered(self):
        self.assertEqual(bcn.GAME_FIELDS[-12:-1], ("pace_policy", "img_uneven_pct", "gate_site", "gate_delayed_pct",
                                                 "sync_mb_frame", "sync_ms_frame", "gpu_a_index", "gpu_a_bdf",
                                                 "gpu_a_name", "gpu_a_how", "hud_nvml"))
        self.assertEqual(bcn.GAME_FIELDS[bcn.GAME_FIELDS.index("dep_mb_frame")], "dep_mb_frame")


class Cli(unittest.TestCase):
    def test_details_show_the_new_figures(self):
        g = {"exe": "x", "pace_policy": "image", "img_uneven_pct": 13.7, "gate_site": "token", "gate_delayed_pct": 25.0,
             "sync_mb_frame": 3.686, "sync_ms_frame": 0.379, "gpu_a_name": "NVIDIA GeForce RTX 5080",
             "gpu_a_how": "only_discrete", "hud_nvml": "unavailable:timeout"}
        text = "\n".join(cli.detail_lines(g))
        for want in ("image-complete times", "on-screen unevenness 13.7%", "gate site token, 25.0% of frames delayed",
                     "3.7 MB in 0.4 ms synchronised per frame", "GPU A: NVIDIA GeForce RTX 5080 (only_discrete)",
                     "HUD NVML unavailable:timeout"):
            self.assertIn(want, text)
        self.assertEqual(cli.detail_lines({"exe": "x"}), [])
        self.assertNotIn("\x1b", "\n".join(cli.detail_lines(dict(g, gpu_a_name="\x1b[2J", gate_site="\x1b"))))

    def test_profile_words(self):
        self.assertEqual(cli.parse_profile(["audit=5", "depsync=auto", "pace_policy=global", "dep_profile=none"]),
                         {"audit": "5", "depsync": "auto", "pace_policy": None, "dep_profile": None})
        self.assertEqual(cli.parse_profile(["dep_profile=version 1\\nimage name=a policy=transfer"]),
                         {"dep_profile": "version 1\nimage name=a policy=transfer"})
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "rules.txt")
            Path(p).write_text(RULES)
            self.assertEqual(cli.parse_profile(["dep_profile=@" + p]), {"dep_profile": RULES})
            Path(p).write_text("x" * 270000)
            with self.assertRaisesRegex(ValueError, "over 262144 bytes"):
                cli.parse_profile(["dep_profile=@" + p])
        with self.assertRaisesRegex(ValueError, "cannot read"):
            cli.parse_profile(["dep_profile=@/nonexistent/rules.txt"])

    def test_profile_set_through_the_mock_daemon(self):
        d = MockDaemon(None)
        d.handle({"cmd": "experimental_set", "settings": {"experimental.accepted": True}})
        orig = cli.call
        cli.call = lambda _p, req: d.handle(req)
        self.addCleanup(setattr, cli, "call", orig)
        with tempfile.TemporaryDirectory() as t:
            p = os.path.join(t, "r.txt")
            Path(p).write_text(RULES)
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                rc = cli.main(["--socket", "/x", "profile", "set", "vkcube", "audit=20", "dep_profile=@" + p])
            self.assertEqual(rc, 0, out.getvalue())
            self.assertIn("dep_profile=8 lines", out.getvalue())
            self.assertEqual(d.handle({"cmd": "baconator_profile_list"})["profiles"]["vkcube"]["audit"], "20")
            Path(p).write_text("version 1\nnope\n")
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                rc = cli.main(["--socket", "/x", "profile", "set", "vkcube", "dep_profile=@" + p])
            self.assertNotEqual(rc, 0)
            self.assertIn("line 2", err.getvalue())


if __name__ == "__main__":
    unittest.main()
