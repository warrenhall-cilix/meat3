"""Stage 2b: the settings, the log lines (AFR_STATS' appended fields, AFR_PACE, AFR_LAT, AFR_RESULTS, AFR_DEP_TOTAL)
and what they add up to in a game's state. The first fixture is a real layer log (the afr bench on lavapipe, step 7.1);
the second (afr2b_real_wave2.log) holds real AFR_LAT, AFR_RESULTS and AFR_DEP_TOTAL lines of the integrated layer; the
other lines are built from the layer's own formatters' field lists (wdb/docs/stage2b)."""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from meat3.core import baconator as bcn  # noqa: E402


def L(msg, ns=1_000_000_000, level="INFO"):
    return f"{ns} T1/wdb_smoke {level} {msg}"


def line(tag, **kv):
    return tag + "".join(f" {k}={v}" for k, v in kv.items())


class Settings(unittest.TestCase):
    def test_defaults_write_nothing_new(self):
        text = bcn.render_conf({})
        for knob in ("DEPTH", "PACE", "LATENCY", "PRESENT_QUEUE", "REPORT"):
            self.assertNotIn("WDB_AFR_" + knob, text)

    def test_every_knob_is_rendered_and_validated(self):
        s = bcn.validate({"depth": 2, "pace": "off", "latency": "low", "latency_site": "present",
                          "present_queue": "own", "report": 1})
        self.assertEqual(s["depth"], "2")
        self.assertEqual(s["report"], "1")
        text = bcn.render_conf(s)
        for want in ("WDB_AFR_DEPTH=2", "WDB_AFR_PACE=off", "WDB_AFR_LATENCY=low", "WDB_AFR_LATENCY_SITE=present",
                     "WDB_AFR_PRESENT_QUEUE=own", "WDB_AFR_REPORT=1"):
            self.assertIn(want, text.splitlines())
        # depsync: auto is the default since ruling 54 (no line); off is what is written
        s = bcn.validate({"latency_site": "token", "pace_policy": "image", "depsync": "off", "audit": 25})
        self.assertEqual((s["latency_site"], s["pace_policy"], s["depsync"], s["audit"]), ("token", "image", "off", "25"))
        text = bcn.render_conf(s)
        for want in ("WDB_AFR_LATENCY_SITE=token", "WDB_AFR_PACE_POLICY=image", "WDB_AFR_DEPSYNC=off", "WDB_AFR_AUDIT=25"):
            self.assertIn(want, text.splitlines())
        self.assertNotIn("WDB_AFR_DEPSYNC", bcn.render_conf(bcn.validate({"depsync": "auto"})))
        self.assertEqual(bcn.validate({"audit": "0"})["audit"], "0")
        self.assertEqual(bcn.validate({"audit": " 007 "})["audit"], "7")
        for knob in ("PACE_POLICY", "DEPSYNC", "AUDIT"):                     # at the layer's default: no line
            self.assertNotIn("WDB_AFR_" + knob, bcn.render_conf({}))
        self.assertEqual(bcn.validate({"depth": "auto"})["depth"], "auto")
        self.assertEqual(bcn.validate({"depth": 0})["depth"], "0")
        self.assertIn("WDB_AFR_LATENCY_SITE=token", bcn.render_conf(bcn.validate({"latency_site": "token"})).splitlines())

    def test_bad_values_are_refused(self):
        for k, v in (("depth", 4), ("depth", -1), ("depth", True), ("depth", "deep"), ("pace", "fast"), ("latency", "high"),
                     ("latency_site", "gate"), ("latency_site", "frame"), ("present_queue", "both"), ("pace_policy", "fast"),
                     ("depsync", "on"), ("audit", -1), ("audit", "x"), ("audit", 1000001), ("audit", True), ("audit", "1.5"), ("report", 3), ("report", "x"), ("depth", None)):
            with self.assertRaises(ValueError, msg=f"{k}={v!r}"):
                bcn.validate({k: v})

    def test_a_hand_edited_value_falls_back(self):
        problems = []
        s = bcn.normalise({"depth": "9", "pace": "off"}, problems)
        self.assertEqual((s["depth"], s["pace"]), ("auto", "off"))
        self.assertEqual(len(problems), 1)

    def test_transport_and_xfer_stay_in_extra(self):
        self.assertEqual(bcn.validate({"extra": ["WDB_AFR_TRANSPORT=hostptr", "WDB_AFR_XFER=off"]})["extra"],
                         ["WDB_AFR_TRANSPORT=hostptr", "WDB_AFR_XFER=off"])
        for bad in ("WDB_AFR_TRANSPORT=pigeon", "WDB_AFR_XFER=maybe", "WDB_AFR_DEPTH=2", "WDB_AFR_PROFILE=x"):
            with self.assertRaises(ValueError, msg=bad):
                bcn.validate({"extra": [bad]})


class RealLog(unittest.TestCase):
    def test_a_real_layer_log(self):
        g = bcn.GameState()
        with open(os.path.join(ROOT, "tests", "fixtures", "afr2b_real_lavapipe.log"), encoding="utf-8") as f:
            for raw in f:
                g.feed_line(raw)
        d = g.to_dict()
        self.assertEqual((d["afr"], d["depth"], d["transport"], d["pt"]), ("on", 2, "hostptr", "on"))
        self.assertEqual(d["late_results"], 0)
        self.assertEqual(d["mb_frame"], round(13824000 / 15 / 1e6, 3))
        self.assertEqual(d["both_pct"], 0.0)
        self.assertEqual(d["queued_avg"], round((12 * 1 + 13 * 2) / 25, 2))
        self.assertEqual(d["pace_hold_ms"], 0.481)
        self.assertEqual(d["pace_uneven_pct"], 117.5)
        self.assertEqual((d["pace_ft_ms_p50"], d["pace_ft_ms_p99"]), (0.75, 1.771))
        for k in ("age_p50_ms", "both_top", "dep_mb_frame"):
            self.assertIsNone(d[k], k)                      # their lines are not in this log

    def test_real_wave2_lines(self):
        # Real AFR_LAT, AFR_RESULTS and AFR_DEP_TOTAL lines from the integrated layer (the afr bench --twin on lavapipe:
        # 17.3 afr_inflight, 15.6 afr_dep_occlusion, 14.4 dep_history under owner ab).
        g = bcn.GameState()
        with open(os.path.join(ROOT, "tests", "fixtures", "afr2b_real_wave2.log"), encoding="utf-8") as f:
            for raw in f:
                g.feed_line(raw)
        d = g.to_dict()
        self.assertEqual((d["age_p50_ms"], d["age_p99_ms"]), (47.104, 55.483))
        self.assertEqual((d["both_top"], d["both_top_pct"]), ("query_probation", 100.0))
        self.assertEqual(d["dep_mb_frame"], round(53248 / 1e6, 2))


class Reducer(unittest.TestCase):
    def test_old_layer_leaves_everything_none(self):
        g = bcn.GameState()
        g.feed_line(L("AFR_STATS why=periodic state=on off_reason=none frame=5 frames_a=3 frames_b=2 handovers=2"))
        d = g.to_dict()
        for k in bcn.GAME_FIELDS[13:]:
            self.assertIsNone(d[k], k)

    def test_handover_rate_and_queue_window(self):
        g = bcn.GameState()
        g.feed_line(L(line("AFR_STATS why=periodic state=on", frames_a=10, frames_b=10, handovers=10, handover_bytes=10_000_000,
                           depth_hist="4/0/0/0", cbs_both=0, a_cbs_exec=20, a_cbs_skipped=0), ns=1_000_000_000))
        g.feed_line(L(line("AFR_STATS why=periodic state=on", frames_a=20, frames_b=20, handovers=20, handover_bytes=30_000_000,
                           depth_hist="4/10/0/0", cbs_both=2, a_cbs_exec=40, a_cbs_skipped=0), ns=3_000_000_000))
        d = g.to_dict()
        self.assertEqual(d["mb_s"], 10.0)                    # 20 MB in 2 s
        self.assertEqual(d["mb_frame"], 1.5)
        self.assertEqual(d["queued_avg"], 2.0)               # the last window: ten records at queue size 2
        self.assertEqual(d["both_pct"], 5.0)

    def test_malformed_values_are_ignored(self):
        g = bcn.GameState()
        g.feed_line(L("AFR_STATS why=periodic state=on depth=99999 transport=../etc pt=maybe depth_hist=1/2/3 handover_bytes=x"))
        g.feed_line(L("AFR_PACE dev=D0 win_releases=5 win_hold_us_p99=abc win_alt_pm=-3 win_ft_us_p50=1e99"))
        g.feed_line(L("AFR_LAT frames=1 rec_a=x win_frames=2 win_k2rel_us_p50=nan"))
        g.feed_line(L("AFR_RESULTS why=periodic both_a=x both_Bad=3 both_other=oops"))
        d = g.to_dict()
        for k in ("depth", "transport", "pt", "queued_avg", "mb_frame", "pace_hold_ms", "pace_uneven_pct", "pace_ft_ms_p50",
                  "age_p50_ms", "both_top"):
            self.assertIsNone(d[k], k)

    def test_pacer_follows_the_busiest_device_and_skips_empty_windows(self):
        g = bcn.GameState()
        g.feed_line(L(line("AFR_PACE dev=D0 releases=100 win_releases=100 win_hold_us_p99=2000 win_alt_pm=100 win_ft_us_p50=8000 win_ft_us_p99=9000")))
        g.feed_line(L(line("AFR_PACE dev=D1 releases=3 win_releases=3 win_hold_us_p99=50 win_alt_pm=900 win_ft_us_p50=1 win_ft_us_p99=2")))
        self.assertEqual(g.to_dict()["pace_hold_ms"], 2.0)
        g.feed_line(L(line("AFR_PACE dev=D0 releases=100 win_releases=0 win_hold_us_p99=0 win_alt_pm=0 win_ft_us_p50=0 win_ft_us_p99=0")))
        d = g.to_dict()
        self.assertEqual((d["pace_hold_ms"], d["pace_uneven_pct"]), (2.0, 10.0))

    def test_frame_age_and_its_split(self):
        g = bcn.GameState()
        g.feed_line(L(line("AFR_LAT why=periodic dev=D0", frames=300, rec_a=100, rec_b=300, win_frames=60,
                           win_k2rel_us_p50=21400, win_k2rel_us_p99=33800, win_added_us_p50=7900,
                           render_a_us_avg=10000, render_b_us_avg=12000, queue_a_us_avg=0, queue_b_us_avg=4000,
                           xfer_b_us_avg=2000, hold_a_us_avg=1000, hold_b_us_avg=3000, other_a_us_avg=0, other_b_us_avg=0,
                           future_field=7)))
        d = g.to_dict()
        self.assertEqual((d["age_p50_ms"], d["age_p99_ms"], d["age_added_ms"]), (21.4, 33.8, 7.9))
        self.assertEqual(d["age_render_ms"], 11.5)           # weighted by the frames each owner rendered
        self.assertEqual(d["age_queue_ms"], 3.0)
        self.assertEqual(d["age_xfer_ms"], 2.0)              # only B reports it: A's share is absent, not zero
        self.assertEqual(d["age_hold_ms"], 2.5)
        self.assertEqual(d["age_other_ms"], 0.0)
        # an empty window keeps the last age
        g.feed_line(L(line("AFR_LAT why=forced dev=D0 frames=300 rec_a=100 rec_b=300 win_frames=0 win_k2rel_us_p50=0 win_k2rel_us_p99=0")))
        self.assertEqual(g.to_dict()["age_p50_ms"], 21.4)

    def test_both_reasons_and_recon(self):
        g = bcn.GameState()
        g.feed_line(L(line("AFR_RESULTS why=periodic results=on pairs=2 both_timestamp=1 both_event=6 both_query_other=3 both_brand_new=0")))
        d = g.to_dict()
        self.assertEqual((d["both_top"], d["both_top_pct"]), ("event", 60.0))
        g.feed_line(L(line("AFR_RESULTS why=periodic results=on both_timestamp=0 both_event=0")))
        d = g.to_dict()
        self.assertEqual((d["both_top"], d["both_top_pct"]), ("", 0.0))
        g.feed_line(L(line("AFR_DEP_TOTAL dev=D0 why=periodic frames=3600 obs_p50=29556736 obs_p95=30081024")))
        self.assertEqual(g.to_dict()["dep_mb_frame"], 29.56)

    def test_afr_init_gives_depth_and_transport_before_the_first_stats(self):
        g = bcn.GameState()
        g.feed_line(L("AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner xfer=on depth=2 transport=dmabuf"))
        d = g.to_dict()
        self.assertEqual((d["depth"], d["transport"]), (2, "dmabuf"))


if __name__ == "__main__":
    unittest.main()
