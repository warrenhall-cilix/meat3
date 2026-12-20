"""Unit tests for tools/smooth_report.py with small synthetic run_smooth_pair.sh directories.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import smooth_report as S  # noqa: E402


def gpuload(avg_us, la=100, lb=300, pm="immediate"):
    return (f"AFR_GPULOAD frames=300 present_mode={pm} gpu_load={la} in_flight=2 extent=1280x720 app_ft_us_avg={avg_us} app_ft_us_p50={avg_us} "
            f"app_ft_us_p99=9000 app_ft_us_max=9999 even_us_p50=1 odd_us_p50=1 app_alt_pm=12 load_a={la} load_b={lb} svc_a_ms=12.00 "
            f"svc_b_ms=12.10 calibrated=0 cal_frames=0 pattern=ab\n")


def screen(alt, p99, age_a=20000, age_b=21000, rep=290, src="present_wait", pm="immediate"):
    return (f"[I] t=1 AFR_SCREEN why=destroy dev=D0 sc=0x1 src={src} present_mode={pm} released=300 reported={rep} missed=1 dropped=2 "
            f"reorder=0 late_report=0 int_n=289 int_us_p50=8300 int_us_p95=9000 int_us_p99={p99} int_us_max=20000 alt_pm={alt} "
            f"rel2scr_us_p50=100 rel2scr_us_p99=300 age_a_n=145 age_a_us_p50={age_a} age_a_us_p95=1 age_a_us_p99={age_a + 5000} "
            f"age_b_n=145 age_b_us_p50={age_b} age_b_us_p95=1 age_b_us_p99={age_b + 5000}\n")


PACE = ("[I] t=1 AFR_PACE why=destroy dev=D0 mode=auto I_us=8300 svc_a_us=12000 svc_b_us=12100 samples_a=1 samples_b=1 c_app_us=1 gpu_bound=1 "
        "releases=300 releases_a=150 releases_b=150 held=10 late=3 runts=0 ft_us_p50=8300 ft_us_p95=9000 ft_us_p99=9500 ft_us_max=1 "
        "alt_pm=40 img_n=300 img_ft_us_p50=8300 img_ft_us_p99=9100 img_alt_pm=30 hr_I_us=8300 hr_svc_a_us=12000 hr_svc_b_us=12100\n")
STATS = "[I] t=1 AFR_STATS why=destroy state=on off_reason=none pattern=ab exec=owner present_queue=app\n"


VALID_INIT = "[I] t=0 AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner\n"
VALID_TOPO = "[I] t=0 MIRROR_TOPOLOGY a=0000:03:00.0 b=0000:74:00.0 b_exec=full\n"


def make(root, name, r, stdout, log, rc="0", bare=False):
    """One run directory. An AFR run (afr_*) gets the lines run_smooth_pair.sh's afr_on needs (AFR_INIT state=on, the last
    MIRROR_TOPOLOGY b_exec=full) where its log has none of its own, unless bare."""
    if name.startswith("afr_") and not bare:
        if "AFR_INIT " not in log:
            log = VALID_INIT + log
        if "MIRROR_TOPOLOGY " not in log:
            log = VALID_TOPO + log
    d = os.path.join(root, "runs", name, f"r{r}")
    os.makedirs(d)
    for fn, txt in (("stdout.txt", stdout), ("wdb.log", log), ("rc.txt", rc + "\n")):
        with open(os.path.join(d, fn), "w") as f:
            f.write(txt)


class SmoothReportTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def setup_txt(self, kind):
        with open(os.path.join(self.root, "setup.txt"), "w") as f:
            f.write(f"pair_kind={kind}\nwidth=1280 height=720 present_mode=immediate frames=300 reps=2 target_ms=12\nload_a=100 load_b=300\n")

    def test_parse_run_reads_every_line(self):
        make(self.root, "afr_pace-auto_d2", 1, gpuload(8000), screen(50, 12000) + PACE + STATS)
        r = S.parse_run(os.path.join(self.root, "runs", "afr_pace-auto_d2", "r1"))
        self.assertTrue(r["ok"])
        self.assertAlmostEqual(r["fps"], 125.0)
        self.assertEqual(r["scr_alt_pm"], 50)
        self.assertEqual(r["scr_src"], "present_wait")
        self.assertEqual(r["pace_img_alt_pm"], 30)
        self.assertEqual(r["pace_hr_svc_b_us"], 12100)
        self.assertEqual(r["present_queue"], "app")
        self.assertEqual(r["load_b"], 300)

    def test_mode_used_on_screen_is_printed_beside_the_applications(self):
        # WDB_VSYNC=off (ruling 55): the program asks fifo, the layer's swapchain is immediate; the report names both.
        self.setup_txt("mismatched")
        make(self.root, "afr_default", 1, gpuload(8000, pm="fifo"), screen(100, 15000, pm="immediate") + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("Present mode obtained (application swapchain): fifo; used on screen (the layer's swapchain", text)
        self.assertIn("WDB_VSYNC changes it): immediate;", text)

    def test_screen_line_with_most_reports_wins(self):
        make(self.root, "c", 1, gpuload(8000), screen(10, 1, rep=5) + screen(70, 1, rep=280) + screen(90, 1, rep=3))
        r = S.parse_run(os.path.join(self.root, "runs", "c", "r1"))
        self.assertEqual(r["scr_alt_pm"], 70)

    def test_failed_run_is_not_counted(self):
        make(self.root, "afr_pace-auto_d2", 1, gpuload(8000), screen(50, 12000) + PACE + STATS)
        make(self.root, "afr_pace-auto_d2", 2, "", "", rc="124")
        rows = S.summarise(self.root)
        self.assertEqual((rows[0]["good"], rows[0]["runs"]), (1, 2))
        self.assertIn("failed runs", S.render(self.root))

    def test_configuration_with_fewer_runs_than_reps_is_named(self):
        # rehearsal F8: --frames 1200 with the default --budget-s 360 skipped the last repetition of some configurations
        self.setup_txt("mismatched")  # reps=2
        for r in (1, 2):
            make(self.root, "afr_default", r, gpuload(8000), screen(100, 15000) + PACE + STATS)
        make(self.root, "afr_phase-half", 1, gpuload(8000), screen(100, 15000) + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("Configurations with fewer runs than asked (2 per configuration", text)
        self.assertIn("afr_phase-half (1/2)", text)
        self.assertNotIn("afr_default (", text.split("fewer runs than asked")[1])

    def test_median_and_verdict_against_default(self):
        self.setup_txt("mismatched")
        for r, alt in ((1, 100), (2, 120)):
            make(self.root, "afr_default", r, gpuload(8000), screen(alt, 15000) + PACE + STATS)
        for r, alt in ((1, 20), (2, 30)):
            make(self.root, "afr_pace-auto_pol-image_d3", r, gpuload(10000), screen(alt, 10000, age_a=30000, age_b=33000) + PACE + STATS)
        make(self.root, "base_nolayer", 1, gpuload(7000), "")
        text = S.render(self.root)
        self.assertIn("MISMATCHED PAIR", text)
        self.assertIn("afr default (default)", text)
        self.assertIn("Smoothest on screen: **afr pace-auto pol-image d3**", text)
        self.assertIn("-20.0% in frame rate", text)  # 100 vs 125 fps
        self.assertIn("+57.1% in on-screen frame age", text)  # 33 vs 21 ms
        self.assertIn("| 25 |", text)  # median alternation of the image rows
        self.assertIn("A alone, no layer", text)

    def test_phase_sweep_columns_ruling_51(self):
        """run_smooth_pair.sh --phase: afr_default is the comparison point and the table carries the phase columns."""
        self.setup_txt("mismatched")
        init = ("[I] t=1 AFR_PACE_INIT dev=D0 mode=auto alternating=1 force=0 alpha_pm=125 warmup=8 max_interval_us=50000 policy=release "
                "phase=%s phase_site=acquire phase_mover=early phase_mode=%s\n")
        ph = " phase=half phase_target_pm=500 phase_pm_p50=%d phase_samples=290 phase_holds=%d phase_holds_a=60 phase_holds_b=60 phase_held_us=%d\n"
        for r in (1, 2):
            make(self.root, "afr_default", r, gpuload(8000), init % ("off", "shift") + screen(160, 12000) + PACE.rstrip("\n") + " phase=off\n" + STATS)
            make(self.root, "afr_phase-half_space", r, gpuload(8000),
                 init % ("half", "space") + screen(250, 12000) + PACE.rstrip("\n") + ph % (300, 120, 90000) + STATS)
        text = S.render(self.root)
        self.assertIn("afr default (default)", text)
        self.assertIn("| phase | phase_pm_p50 | phase_holds | phase_held_us |", text)
        self.assertIn("| half space | 300 | 120 | 90000 |", text)
        self.assertIn("| off | - | - | - |", text)
        self.assertIn("No configuration is smoother than the default on this pair: **afr default**", text)
        # a sweep without phase statistics (knob off everywhere): the table is as before
        for name in ("afr_phase-half_space",):
            import shutil
            shutil.rmtree(os.path.join(self.root, "runs", name))
        self.assertNotIn("phase_pm_p50", S.render(self.root))

    def test_judder_columns_and_rule_c_ruling_59(self):
        """AFR_SCREEN's judder fields (ruling 59): the columns, and the judder verdict by rule (c): the lowest anim p95 among the
        configurations within 2 per cent of the default's frame rate and 15 per cent of its on-screen p99."""
        self.setup_txt("mismatched")
        jd = (" anim_n=298 anim_err_us_p50={a50} anim_err_us_p95={a95} anim_err_us_p99=9000 anim_pm_p50=80 anim_pm_p95={pm95} lat_a_n=149 "
              "lat_a_us_p50=17250 lat_a_us_p95=17500 lat_b_n=150 lat_b_us_p50=17750 lat_b_us_p95=18250 lat_ab_diff_us=832 start_alt_pm=179 "
              "anim_acq_n=298 anim_acq_us_p50=5000 anim_acq_us_p95=5300 anim_acq_pm_p95=950 acq_alt_pm=1858\n")
        def scr(p99, a95, a50=500, pm95=800):
            return screen(160, p99).rstrip("\n") + jd.format(a50=a50, a95=a95, pm95=pm95)
        for r in (1, 2):
            make(self.root, "afr_default", r, gpuload(8000), scr(12000, 4750) + PACE + STATS)
            make(self.root, "afr_phase-half_space", r, gpuload(8100), scr(13000, 3000, pm95=500) + PACE + STATS)   # qualifies, lower
            make(self.root, "afr_phase-half", r, gpuload(9000), scr(12000, 1000) + PACE + STATS)                    # 11 % fewer fps
            make(self.root, "afr_pace-off", r, gpuload(8000), scr(14000, 900) + PACE + STATS)                       # p99 +16.7 %
            make(self.root, "base_alone", r, gpuload(6000), scr(9000, 300) + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("| start alt | anim p50/p95 us | anim p50/p95 pm | lat A p50/p95 | lat B p50/p95 | lat A-B | acq alt | "
                      "anim(acq) p50/p95 us |", text)
        self.assertIn("| 179 | 500/4750 | 80/800 | 17.25/17.50 | 17.75/18.25 | 0.83 | 1858 | 5000/5300 |", text)
        self.assertIn("A alone, layer (afr pattern a)", text)
        self.assertIn("Judder verdict: Ruling 59 (c) on this sweep: **afr phase-half space** has the lowest animation error p95 (3000 us", text)
        self.assertIn("afr phase-half (anim p95 1000 us; frame rate 111.1 vs 125.0 fps)", text)
        self.assertIn("afr pace-off (anim p95 900 us; on-screen p99 14.00 vs 12.00 ms)", text)
        # an older layer without the fields: no columns, no judder verdict
        import shutil
        shutil.rmtree(os.path.join(self.root, "runs"))
        make(self.root, "afr_default", 1, gpuload(8000), screen(160, 12000) + PACE + STATS)
        old = S.render(self.root)
        self.assertNotIn("anim p50/p95", old)
        self.assertNotIn("anim(acq)", old)
        self.assertNotIn("Judder verdict", old)

    def test_true_done_columns(self):
        """WDB_AFR_TRUE_DONE=1 (docs/AFR.md 19.4): the true-completion columns next to the on-screen ones; '-' for a run with td=0."""
        self.setup_txt("mismatched")
        td = (" td=1 td_n_a=150 td_n_b=150 td_miss_a=0 td_miss_b=0 td_n=299 td_reorder=%d td_gaps=0 td_alt_pm=%d td_ft_us_p50=5750 "
              "td_img_n=300 td_img_reorder=140 td_img_alt_pm=1979 td_c2d_a_us_p50=7000 td_c2d_a_us_p99=11250 td_svc_a_us_avg=7347 "
              "td_svc_b_us_avg=11304\n")
        for r in (1, 2):
            make(self.root, "afr_default", r, gpuload(8000), screen(160, 12000) + PACE.rstrip("\n") + " phase=off td=0\n" + STATS)
            make(self.root, "afr_td", r, gpuload(8000), screen(150, 12000) + PACE.rstrip("\n") + " phase=off" + td % (139, 1986) + STATS)
        text = S.render(self.root)
        self.assertIn("| true alt | true img alt | true reorder | A call->done p50/p99 | true svc A/B |", text)
        self.assertIn("| 1986 | 1979 | 139/299 | 7.00/11.25 | 7.35/11.30 |", text)
        self.assertIn("| - | - | - | - | - |", text)
        self.assertIn("True-completion columns", text)
        # no run with the knob on: the table is as before
        import shutil
        shutil.rmtree(os.path.join(self.root, "runs", "afr_td"))
        self.assertNotIn("true alt", S.render(self.root))

    def table_rows(self):
        """The per-configuration table of the real one-card run (fixtures/smooth_join_SMOOTH.md) as the rows verdict() takes."""
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "smooth_join_SMOOTH.md")
        rows = []
        for ln in open(path).read().splitlines():
            if not ln.startswith("| ") or ln.startswith("| config"):
                continue
            c = [x.strip() for x in ln.strip("|").split("|")]
            name = c[0].replace(" (default)", "")
            if not name.startswith("afr "):
                continue
            name = name.replace("afr ", "afr_", 1).replace(" ", "_")
            if name == "afr_pace-auto_pol-release_d2_q-app":
                name = "afr_default"  # the real run's comparison point stands in for the layer-defaults row (that run had none)
            rows.append({"name": name, "good": 1, "fps": float(c[2]), "scr_int_us_p95": float(c[4]) * 1000, "scr_int_us_p99": float(c[5]) * 1000,
                         "scr_alt_pm": float(c[6])})
        return rows

    def test_real_run_never_names_a_configuration_with_a_worse_p99_than_the_default(self):
        rows = [r for r in self.table_rows() if r["name"].startswith("afr_")]
        self.assertEqual(len(rows), 12)
        dflt = [r for r in rows if S.is_default(r["name"])]
        self.assertEqual(len(dflt), 1)
        v = S.verdict(rows)
        # the run's old verdict: pol-image d3 q-own, alternation 897 but p99 34.25 ms against 22.97 ms
        self.assertNotIn("pol-image d3 q-own", v)
        self.assertIn("Smoothest on screen: **afr pace-off d2 q-app**", v)      # alt 1263, p95 23.75, p99 23.75: within 10 per cent
        self.assertIn("p99 22.97 ms", v)

    def test_no_configuration_smoother_than_the_default_is_said_with_the_nearest_candidates(self):
        rows = [r for r in self.table_rows() if r["name"].startswith("afr_")]
        for r in rows:
            if not S.is_default(r["name"]) and r["scr_alt_pm"] < 1855:
                r["scr_int_us_p99"] = 34000.0            # every lower-alternation configuration has the worse tail
        v = S.verdict(rows)
        self.assertIn("No configuration is smoother than the default on this pair", v)
        self.assertIn("Nearest candidates", v)
        self.assertIn("pol-image d3 q-own (alt 897", v)
        self.assertNotIn("Smoothest on screen", v)

    def test_margin_is_ten_per_cent(self):
        d = {"name": "afr_default", "good": 1, "scr_alt_pm": 100.0, "scr_int_us_p95": 20000.0, "scr_int_us_p99": 20000.0}
        edge = {"name": "afr_pace-off_d2", "good": 1, "scr_alt_pm": 50.0, "scr_int_us_p95": 22000.0, "scr_int_us_p99": 22000.0}
        over = {"name": "afr_pace-off_d3", "good": 1, "scr_alt_pm": 10.0, "scr_int_us_p95": 22100.0, "scr_int_us_p99": 22100.0}
        self.assertIn("**afr pace-off d2**", S.verdict([d, edge, over]))
        self.assertIn("No configuration is smoother", S.verdict([d, over]))

    def test_same_device_says_it_is_a_rehearsal(self):
        self.setup_txt("same_device")
        make(self.root, "afr_pace-off_d2", 1, gpuload(8000), screen(50, 12000) + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("do NOT represent two cards", text)
        self.assertIn("did not run", text)

    def test_age_without_samples_is_missing(self):
        make(self.root, "base_mirror", 1, gpuload(8000), screen(50, 12000).replace("age_a_n=145", "age_a_n=0").replace("age_b_n=145", "age_b_n=0"))
        r = S.parse_run(os.path.join(self.root, "runs", "base_mirror", "r1"))
        self.assertIsNone(r["scr_age_a_us_p50"])
        self.assertIsNone(r["scr_age_b_us_p99"])

    def test_old_application_queue_is_not_the_default(self):
        """q-app, pace auto, depth 2 is one override among others: only afr_default is labelled (default) and compared against."""
        for n in ("afr_pace-auto_d2_q-app", "afr_pace-auto_pol-release_d2_q-app", "afr_pace-auto_d2", "afr_pace-auto_d2_q-own"):
            self.assertFalse(S.is_default(n), n)
        self.assertTrue(S.is_default("afr_default"))
        make(self.root, "afr_pace-auto_d2_q-app", 1, gpuload(8000), screen(658, 12000) + PACE + STATS)
        text = S.render(self.root)
        self.assertNotIn("(default)", text)
        self.assertIn("the old application queue", text)
        self.assertIn("not in this sweep", text)

    def test_default_row_prints_what_the_layer_chose(self):
        init = ("[I] t=1 AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0 xfer=on depth=2 transport=hostptr "
                "latency=off latency_site=auto present_queue=own present_queue_knob=auto present_family=1 present_index=1 present_how=extra_index "
                "present_queue_why=auto_radv_nonblocking\n"
                "[I] t=1 AFR_PACE_INIT dev=D0 mode=auto alternating=1 force=0 alpha_pm=125 warmup=8 max_interval_us=50000 policy=release phase=off\n")
        make(self.root, "afr_default", 1, gpuload(8000), init + screen(162, 12000) + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("depth=2 present_queue=own present_queue_why=auto_radv_nonblocking transport=hostptr latency=off pace mode=auto policy=release", text)

    def test_afr_off_and_invalid_runs_are_shown_but_never_ranked(self):
        """The real failure: AFR_INIT state=on, then AFR_OFF reason=b_degraded; the old report named the best of the off rows."""
        self.setup_txt("mismatched")
        init = "[I] t=1 AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner depth=2 present_queue=own\n"
        off = "[W] t=2 AFR_OFF dev=D0 reason=b_degraded frame=0\n"
        offstats = STATS.replace("state=on off_reason=none", "state=off off_reason=b_degraded")
        make(self.root, "afr_pace-off_d2", 1, gpuload(8000), init + off + screen(8, 9000) + PACE + offstats)
        make(self.root, "afr_pace-auto_d2", 1, gpuload(8000), init + screen(150, 9000) + PACE + STATS)
        make(self.root, "afr_pace-auto_d3", 1, gpuload(8000), init + screen(5, 9000) + PACE + STATS)
        with open(os.path.join(self.root, "runs", "afr_pace-auto_d3", "r1", "invalid.txt"), "w") as f:
            f.write("state=on reason=none; b_exec=record_only\n")
        text = S.render(self.root)
        rows = {ln.split("|")[1].strip(): ln for ln in text.splitlines() if ln.startswith("| afr")}
        self.assertIn("OFF (not valid)", rows["afr pace-off d2"])
        self.assertIn("INVALID", rows["afr pace-auto d3"])
        verdict = text.split("Verdict:", 1)[1]
        self.assertNotIn("Smoothest on screen: **afr pace-off d2**", verdict)
        self.assertNotIn("**afr pace-auto d3**", verdict.split("Not ranked", 1)[0])
        self.assertIn("**afr pace-auto d2**", verdict)
        self.assertIn("Not ranked", verdict)
        self.assertIn("NOT VALID", text)

    def test_a_run_without_afr_init_or_with_b_record_only_is_not_valid(self):
        """Review F15: --report-only on runs the script did not check: no AFR_INIT (the layer did not load), or B record-only
        (the last MIRROR_TOPOLOGY b_exec is not full) is not an alternate-frame run, as in run_smooth_pair.sh afr_on."""
        make(self.root, "afr_pace-auto_d2", 1, gpuload(8000), VALID_TOPO + screen(5, 9000) + PACE + STATS, bare=True)
        topo_rec = VALID_TOPO.replace("b_exec=full", "b_exec=record")
        make(self.root, "afr_pace-auto_d3", 1, gpuload(8000), VALID_INIT + VALID_TOPO + topo_rec + screen(6, 9000) + PACE + STATS, bare=True)
        make(self.root, "afr_pace-off_d2", 1, gpuload(8000), screen(150, 9000) + PACE + STATS)
        self.assertEqual(S.parse_run(os.path.join(self.root, "runs", "afr_pace-auto_d2", "r1"))["bad"], "no AFR_INIT")
        self.assertEqual(S.parse_run(os.path.join(self.root, "runs", "afr_pace-auto_d3", "r1"))["bad"], "MIRROR_TOPOLOGY b_exec=record")
        self.assertIsNone(S.parse_run(os.path.join(self.root, "runs", "afr_pace-off_d2", "r1"))["bad"])
        verdict = S.render(self.root).split("Verdict:", 1)[1]
        self.assertIn("**afr pace-off d2**", verdict)
        self.assertNotIn("**afr pace-auto d2**", verdict.split("Not ranked", 1)[0])
        self.assertNotIn("**afr pace-auto d3**", verdict.split("Not ranked", 1)[0])

    def test_every_afr_row_off_means_no_verdict(self):
        off = "[W] t=2 AFR_OFF dev=D0 reason=b_degraded frame=0\n"
        for n in ("afr_pace-off_d2", "afr_pace-auto_d2"):
            make(self.root, n, 1, gpuload(8000), "[I] t=1 AFR_INIT dev=D0 state=on reason=none\n" + off + screen(8, 9000) + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("Verdict: No verdict: alternate frames were off", text)
        self.assertNotIn("Smoothest", text)

    def test_valid_rows_without_screen_lines_and_an_invalid_one_do_not_say_every_row_was_off(self):
        """The lavapipe run of 2026-11-18: no AFR_SCREEN lines at all, and the depth-3 rows forced off."""
        make(self.root, "afr_default", 1, gpuload(8000), PACE + STATS)
        make(self.root, "afr_pace-off_d3", 1, gpuload(8000), "[W] t=2 AFR_OFF dev=D1 reason=handover frame=2\n" + PACE + STATS)
        text = S.render(self.root)
        self.assertIn("Verdict: No AFR configuration produced an AFR_SCREEN line with intervals: no verdict.", text)
        self.assertIn("Not ranked", text)
        self.assertNotIn("in every AFR configuration", text)

    def test_no_screen_lines_no_verdict(self):
        make(self.root, "afr_pace-off_d2", 1, gpuload(8000), PACE)
        self.assertIn("no verdict", S.render(self.root))

    def test_empty_directory(self):
        self.assertIn("no verdict", S.render(self.root))
        self.assertEqual(S.main(["x", self.root]), 0)
        self.assertTrue(os.path.exists(os.path.join(self.root, "SMOOTH.md")))


if __name__ == "__main__":
    unittest.main()
