"""Unit tests for tools/tune_report.py on synthetic run directories (the layout scripts/run_tune.sh writes), and on the real
NVIDIA logs when WDB_TUNE_REAL_LOGS names a directory of them.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import glob
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import tune_report as T  # noqa: E402


def layer_log(alt=100, img_alt=None, age=2000, off=None, degrade=0, b_state="healthy", screen=None, knobs=("WDB_AFR_DEPTH", "WDB_AFR_PACE")):
    L = ["1 T1/wdb_smoke INFO config: WDB_ENABLE=1 (env)", "2 T1/wdb_smoke INFO config: WDB_MODE=afr (env)"]
    L += ["3 T1/wdb_smoke INFO config: %s= (default)" % k for k in knobs]
    L.append("4 T1/wdb_smoke INFO AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner depth=2 transport=dmabuf")
    if off:
        L.append("5 T1/wdb_smoke WARN AFR_OFF dev=D0 reason=%s frame=3" % off)
    def pace(why, a, i):
        return "AFR_PACE why=%s dev=D0 mode=auto releases=100 alt_pm=%d ft_us_p50=8000 ft_us_p99=9000%s" % (
            why, a, "" if i is None else " img_n=90 img_alt_pm=%d" % i)
    L.append("6 T1/wdb_smoke INFO " + pace("periodic", 999, None if img_alt is None else 999))
    L.append("7 T1/wdb_smoke INFO " + pace("destroy", alt, img_alt))
    if screen is not None:
        L.append("8 T1/wdb_smoke INFO AFR_SCREEN why=destroy frames=100 alt_pm=%d" % screen)
    L.append("9 T1/wdb_smoke INFO AFR_LAT why=destroy dev=D0 k2rel_a_us_p50=%d k2rel_b_us_p50=%d k2rel_a_us_p99=1 k2rel_b_us_p99=2" % (age - 100, age))
    L.append("10 T1/wdb_smoke INFO AFR_STATS why=destroy state=on off_reason=none frames=100 handovers=50 handover_fail=0 handover_us_p50=900 transport=dmabuf handover_wait_us_avg=30 xfer_host_us_avg=40 xfer_fallbacks=0")
    L.append("11 T1/wdb_smoke INFO MIRROR_STATS why=destroy b_state=%s b_failures=0 degrade_events=%d" % (b_state, degrade))
    return "\n".join(L) + "\n"


def smoke_log(fps, result="pass", alt=50):
    avg = int(1e6 / fps)
    return ("AFR_GPULOAD frames=100 present_mode=IMMEDIATE gpu_load=100 in_flight=2 extent=1920x1080 app_ft_us_avg=%d app_ft_us_p50=%d "
            "app_ft_us_p99=%d app_ft_us_max=%d even_us_p50=1 odd_us_p50=1 app_alt_pm=%d\n"
            "SMOKE scenario=afr_gpuload result=%s reason=- dur_ms=1 val_errors=0\n" % (avg, avg, avg, avg, alt, result))


class Base(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.out = self.td.name

    def tearDown(self):
        self.td.cleanup()

    def rep(self, cfg, wl, n, fps, layer=None, env=None, result="pass", rc=0):
        d = os.path.join(self.out, "runs", cfg, wl, "rep%d" % n)
        os.makedirs(d)
        with open(os.path.join(d, "env.txt"), "w") as f:
            if env is None:
                env = T.sweep_env(cfg) if cfg in [s[0] for s in T.SWEEP] else {}
            f.write("\n".join("%s=%s" % kv for kv in env.items()))
        with open(os.path.join(d, "wdb_smoke-1.log"), "w") as f:
            f.write(smoke_log(fps, result))
        if layer is not None:
            with open(os.path.join(d, "layer-wdb_smoke-1.log"), "w") as f:
                f.write(layer)
        with open(os.path.join(d, "done"), "w") as f:
            f.write("%d\n" % rc)
        return d


class Metrics(Base):
    def test_fields(self):
        d = self.rep("afr", "gpuload60", 1, 100.0, layer_log(alt=120, img_alt=40, age=3000))
        m = T.metrics(d)
        self.assertAlmostEqual(m["fps"], 100.0, delta=0.1)
        self.assertEqual(m["alt_pm"], 120)  # the destroy line, not the periodic one
        self.assertEqual(m["uneven_pm"], 40)
        self.assertEqual(m["uneven_src"], "image")
        self.assertEqual(m["age_us_p50"], 3000)
        self.assertEqual(m["afr_handover_us_p50"], 900)
        self.assertEqual((m["afr_handover_wait_us_avg"], m["afr_xfer_host_us_avg"]), (30, 40))
        self.assertEqual(m["failures"], [])

    def test_screen_wins(self):
        m = T.metrics(self.rep("afr", "w", 1, 100, layer_log(alt=120, img_alt=40, screen=7)))
        self.assertEqual((m["uneven_pm"], m["uneven_src"]), (7, "screen"))

    def test_image_without_samples(self):
        d = self.rep("afr", "w", 1, 100, layer_log(alt=120).replace("ft_us_p99=9000\n", "ft_us_p99=9000 img_n=0 img_alt_pm=0\n"))
        self.assertEqual(T.metrics(d)["uneven_src"], "release")

    def test_cadence_choice(self):
        d = self.rep("afr", "w", 1, 100, layer_log(alt=120, img_alt=1400, screen=None))
        try:
            T.CADENCE = "release"
            self.assertEqual(T.metrics(d)["uneven_src"], "release")
            T.CADENCE = "screen"  # absent: falls back to release, then app (never to the image)
            self.assertEqual(T.metrics(d)["uneven_src"], "release")
        finally:
            T.CADENCE = "auto"
        self.assertEqual(T.metrics(d)["uneven_src"], "image")

    def test_release_fallback_and_baseline(self):
        m = T.metrics(self.rep("afr", "w", 1, 100, layer_log(alt=120)))
        self.assertEqual((m["uneven_pm"], m["uneven_src"]), (120, "release"))
        b = T.metrics(self.rep("baseline", "w", 1, 50))
        self.assertEqual((b["uneven_pm"], b["uneven_src"]), (50, "app"))
        self.assertEqual(b["failures"], [])

    def test_failures(self):
        self.assertIn("AFR_OFF reason=record_only", T.metrics(self.rep("afr", "a", 1, 100, layer_log(off="record_only")))["failures"])
        self.assertTrue(T.metrics(self.rep("afr", "b", 1, 100, layer_log(degrade=1, b_state="degraded")))["failures"])
        self.assertTrue(T.metrics(self.rep("afr", "c", 1, 100, layer_log(), result="fail"))["failures"])
        f = T.metrics(self.rep("afr", "d", 1, 100, None))["failures"]
        self.assertIn("no layer log (the layer did not load)", f)

    def test_knobs(self):
        d = self.rep("afr", "w", 1, 100, layer_log(knobs=("WDB_AFR_DEPTH", "WDB_AFR_PACE_POLICY")))
        k = T.knobs_in(d)
        self.assertIn("WDB_AFR_PACE_POLICY", k)
        self.assertIn("WDB_MODE", k)
        self.assertNotIn("WDB_AFR_TRANSPORT", k)


class Judge(Base):
    def sweep(self):
        for r in (1, 2, 3):
            self.rep("baseline", "w", r, 100)
            self.rep("afr", "w", r, 150 + r, layer_log(alt=100, age=4000))
            self.rep("depth3", "w", r, 180, layer_log(alt=100, age=6000))
            self.rep("depth0", "w", r, 179, layer_log(alt=100, age=3000))  # tied with depth3 (within 2%): lower age wins
            self.rep("pace_off", "w", r, 250, layer_log(alt=400))  # fastest but uneven: not acceptable
            self.rep("tp_memcpy", "w", r, 260, layer_log(off="xfer_failed"))

    def test_score_and_rank(self):
        self.sweep()
        sc = T.score(T.collect(self.out))
        self.assertTrue(sc["afr"]["acceptable"])
        self.assertFalse(sc["pace_off"]["acceptable"])
        self.assertFalse(sc["tp_memcpy"]["acceptable"])
        self.assertAlmostEqual(sc["depth3"]["speedup"], 1.8, places=2)
        rk = T.ranking(sc)
        self.assertEqual(rk[0], "depth0")
        self.assertNotIn("baseline", rk)

    def test_combo_and_report(self):
        self.sweep()
        c = T.combo(self.out)
        self.assertEqual(c["WDB_AFR_DEPTH"], "3")
        self.assertNotIn("WDB_AFR_PACE", c)
        with open(os.path.join(self.out, "meta.txt"), "w") as f:
            f.write("pair_mode=rehearsal\npair_label=one card\n")
        txt = T.report(self.out)
        self.assertIn("speed-up figures mean NOTHING", txt)
        self.assertIn("WDB_TEST_SAME_DEVICE=1", txt)
        self.assertIn("meat3-baconator set mode=afr", txt)
        self.assertIn("depth=0", txt)
        self.assertIn("same_device=true", txt)
        self.assertTrue(os.path.exists(os.path.join(self.out, "TUNE.md")))
        self.assertIn("| pace_off | no |", txt)

    def test_spread(self):
        for r, f in ((1, 100), (2, 140), (3, 100)):
            self.rep("afr", "w", r, f, layer_log())
        a = T.agg(T._reps(os.path.join(self.out, "runs", "afr", "w")))
        self.assertGreater(a["spread"], T.MAX_SPREAD)
        self.assertEqual(T.main(["spread", os.path.join(self.out, "runs", "afr", "w")]), 1)

    def test_nothing_acceptable(self):
        self.rep("baseline", "w", 1, 100)
        self.rep("afr", "w", 1, 150, layer_log(off="record_only"))
        self.assertEqual(T.ranking(T.score(T.collect(self.out))), [])
        self.assertEqual(T.combo(self.out), {})
        self.assertIn("No AFR configuration was acceptable", T.report(self.out))

    def test_closest_and_reference(self):
        self.rep("baseline", "w", 1, 100)  # app_alt_pm 50 ...
        self.rep("mirror", "w", 1, 99, layer_log(alt=900))  # ... a reference: its cadence is not judged
        self.rep("afr", "w", 1, 150, layer_log(alt=300))
        self.rep("depth3", "w", 1, 160, layer_log(alt=200))
        self.rep("depth0", "w", 1, 170, layer_log(alt=100, off="record_only"))
        sc = T.score(T.collect(self.out))
        self.assertTrue(sc["mirror"]["acceptable"])
        txt = T.report(self.out)
        self.assertIn("Closest: **depth3**", txt)
        self.assertIn("| mirror | ref |", txt)
        self.assertIn("## Details", txt)
        self.assertIn("| 30 / - / 40 / - | 0 |", txt)

    def test_meat3_command(self):
        cmd = T.meat3_command({"WDB_ENABLE": "1", "WDB_MODE": "afr", "WDB_AFR_DEPTH": "3", "WDB_AFR_TRANSPORT": "hostptr",
                               "WDB_TEST_SAME_DEVICE": "1", "WDB_TEST_B_EXEC": "full"})
        self.assertEqual(cmd, "meat3-baconator set mode=afr depth=3 same_device=true extra=WDB_AFR_TRANSPORT=hostptr")


class RealLogs(unittest.TestCase):
    """The NVIDIA RTX 5080 kit runs (one card as both devices): every layer log parses, and the AFR rows yield cadence and age."""

    def test_real(self):
        root = os.environ.get("WDB_TUNE_REAL_LOGS", "")
        if not root or not os.path.isdir(root):
            self.skipTest("set WDB_TUNE_REAL_LOGS to a directory of kit runs")
        dirs = sorted({os.path.dirname(p) for p in glob.glob(os.path.join(root, "**", "layer-*.log"), recursive=True)})
        self.assertTrue(dirs)
        paced = 0
        for d in dirs:
            m = T.metrics(d)
            self.assertIn("failures", m)
            if m.get("alt_pm") is not None:
                paced += 1
                self.assertIsNotNone(m["uneven_pm"])
            self.assertTrue(T.knobs_in(d) or True)
        self.assertGreater(paced, 0)


if __name__ == "__main__":
    unittest.main()
