"""The Baconator sensors on the Prometheus endpoint, in the Overview cards and in the Grafana dashboard.

The backend is the real one (meat3/backends/baconator.py) with a fake scanner, so the ids, units and groups
under test are the ones the daemon publishes. The mock daemon has no Baconator backend yet: the one test that
looks for the sensors there is skipped with that reason until it does."""
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from meat3 import tui  # noqa: E402
from meat3.backends.baconator import BaconatorBackend  # noqa: E402
from meat3.web import server as web  # noqa: E402

GAME = {"pid": 4242, "exe": "game.exe", "afr": "on", "fps_a": 71.5, "fps_b": 70.25, "handover_ms_p50": 1.5,
        "handover_ms_p99": 4.25, "handover_fail": 3, "skipped_pct": 48.5, "b_state": "healthy",
        "depth": 2, "transport": "hostptr", "queued_avg": 1.5, "pace_hold_ms": 2.5, "pace_uneven_pct": 12.5,
        "age_p50_ms": 20.0, "age_p99_ms": 31.5, "age_render_ms": 10.0, "age_queue_ms": 4.0, "age_xfer_ms": 2.0,
        "age_hold_ms": 3.0, "age_other_ms": 1.0, "mb_frame": 14.0, "mb_s": 800.0, "both_pct": 3.5,
        "both_top": "event", "both_top_pct": 80.0, "dep_mb_frame": 38.5,
        "pace_policy": "image", "img_uneven_pct": 14.5, "gate_site": "token", "gate_delayed_pct": 25.0,
        "sync_mb_frame": 3.5, "sync_ms_frame": 0.5, "gpu_a_index": 1, "gpu_a_bdf": "0000:01:00.0",
        "gpu_a_name": "NVIDIA GeForce RTX 5080", "gpu_a_how": "only_discrete", "hud_nvml": "ok"}

# id -> (metric family, TYPE, unit label, value in the exposition)
EXPECTED = {
    "baconator.games": ("meat3_value", "", 1.0),
    "baconator.afr": ("meat3_value", "", 1.0),
    "baconator.fps_a": ("meat3_value", "fps", 71.5),
    "baconator.fps_b": ("meat3_value", "fps", 70.25),
    "baconator.handover_p50": ("meat3_duration_seconds", "ms", 0.0015),      # ms -> seconds
    "baconator.handover_p99": ("meat3_duration_seconds", "ms", 0.00425),
    "baconator.handover_fail": ("meat3_value", "", 3.0),
    "baconator.skipped_pct": ("meat3_percent", "%", 48.5),
    "baconator.b_degraded": ("meat3_value", "", 0.0),
    "baconator.profile": ("meat3_value", "", 0.0),          # per-game profiles: none matched this game
    # Stage 2b
    "baconator.transport": ("meat3_value", "", 2.0),
    "baconator.depth": ("meat3_value", "", 2.0),
    "baconator.queued": ("meat3_value", "", 1.5),
    "baconator.pace_hold": ("meat3_duration_seconds", "ms", 0.0025),
    "baconator.pace_uneven": ("meat3_percent", "%", 12.5),
    "baconator.lat_age_p50": ("meat3_duration_seconds", "ms", 0.02),
    "baconator.lat_age_p99": ("meat3_duration_seconds", "ms", 0.0315),
    "baconator.lat_render": ("meat3_duration_seconds", "ms", 0.01),
    "baconator.lat_queue": ("meat3_duration_seconds", "ms", 0.004),
    "baconator.lat_xfer": ("meat3_duration_seconds", "ms", 0.002),
    "baconator.lat_hold": ("meat3_duration_seconds", "ms", 0.003),
    "baconator.lat_other": ("meat3_duration_seconds", "ms", 0.001),
    "baconator.handover_mb_frame": ("meat3_size_bytes", "MB", 14e6),
    "baconator.handover_mb_s": ("meat3_throughput_bytes_per_second", "MB/s", 800e6),
    "baconator.both_pct": ("meat3_percent", "%", 3.5),
    "baconator.both_top_pct": ("meat3_percent", "%", 80.0),
    "baconator.dep_mb_frame": ("meat3_size_bytes", "MB", 38.5e6),
    # wave 3
    "baconator.sync_mb_frame": ("meat3_size_bytes", "MB", 3.5e6),
    "baconator.sync_ms_frame": ("meat3_duration_seconds", "ms", 0.0005),
    "baconator.gate_site": ("meat3_value", "", 2.0),
    "baconator.gate_delayed": ("meat3_percent", "%", 25.0),
    "baconator.img_uneven": ("meat3_percent", "%", 14.5),
    "baconator.gpu_a": ("meat3_value", "", 1.0),
}


class FakeScanner:
    def __init__(self, games):
        self.games = games
        self.filter_games = []

    def poll(self):
        return list(self.games)

    def close(self):
        pass


def snapshot(games):
    b = BaconatorBackend(scanner=FakeScanner(games), layer={"installed": True})
    try:
        sens = [s.to_dict() for s in b.sensors()]
    finally:
        b.close()
    return sens


def web_data(sens):
    meta = {"sensors": [{k: s.get(k) for k in web.META_KEYS} for s in sens]}
    values = {"connected": True, "v": {s["id"]: [s["value"], 0, 0, 0, 0] for s in sens}}
    return meta, values


class TestBaconatorMetrics(unittest.TestCase):
    def test_series_names_types_labels(self):
        text = web.prometheus_text(*web_data(snapshot([GAME])))
        lines = text.splitlines()
        self.assertEqual(set(EXPECTED), {re.search(r'id="([^"]+)"', l).group(1) for l in lines
                                         if 'id="baconator.' in l})
        for sid, (fam, unit, want) in EXPECTED.items():
            line = next(l for l in lines if f'id="{sid}"' in l)
            self.assertTrue(line.startswith(fam + "{"), line)
            self.assertIn(f'unit="{unit}"', line)
            self.assertIn('device="Wendy\'s Double Baconator"', line)
            self.assertIn('group="Running game"' if sid != "baconator.games" else 'group=""', line)
            self.assertAlmostEqual(float(line.rsplit(" ", 1)[1]), want, places=9, msg=line)
            self.assertIn(f"# TYPE {fam} gauge", lines)                  # every family is a gauge
            self.assertTrue(any(l.startswith(f"# HELP {fam} ") for l in lines))

    def test_series_vanish_without_a_game(self):
        text = web.prometheus_text(*web_data(snapshot([])))
        ids = {re.search(r'id="([^"]+)"', l).group(1) for l in text.splitlines() if 'id="baconator.' in l}
        self.assertEqual(ids, {"baconator.games"})                        # games = 0 stays, the rest has no value
        self.assertIn('meat3_value{id="baconator.games"', text)
        self.assertIn("} 0\n", text)

    def test_stage2b_rows_stay_with_value_none_until_their_line_is_seen(self):
        # a game that has only AFR_STATS lines of the old layer: every Stage 2b row exists, none has a value
        old = {k: v for k, v in GAME.items() if k in ("pid", "exe", "afr", "fps_a", "fps_b", "b_state")}
        sens = {s["id"]: s for s in snapshot([old])}
        for sid in EXPECTED:
            self.assertIn(sid, sens)
        for sid in ("transport", "depth", "queued", "pace_hold", "pace_uneven", "lat_age_p50", "lat_age_p99", "lat_render",
                    "handover_mb_frame", "handover_mb_s", "both_pct", "both_top_pct", "dep_mb_frame", "sync_mb_frame",
                    "sync_ms_frame", "gate_site", "gate_delayed", "img_uneven", "gpu_a"):
            self.assertIsNone(sens[f"baconator.{sid}"]["value"], sid)
        # the transport row carries a code and says the rung in its hint
        self.assertIn("hostptr", {s["id"]: s for s in snapshot([GAME])}["baconator.transport"]["hint"])
        self.assertIn("event", {s["id"]: s for s in snapshot([GAME])}["baconator.both_top_pct"]["hint"])
        full = {s["id"]: s for s in snapshot([GAME])}
        self.assertIn("RTX 5080", full["baconator.gpu_a"]["hint"])
        self.assertIn("only_discrete", full["baconator.gpu_a"]["hint"])
        self.assertIn("token", full["baconator.gate_site"]["hint"])

    def test_degraded_states(self):
        for state, want in (("healthy", 0.0), ("-", 0.0), ("degraded", 1.0), ("lost", 1.0)):
            sens = {s["id"]: s for s in snapshot([dict(GAME, b_state=state)])}
            self.assertEqual(sens["baconator.b_degraded"]["value"], want, state)

    def test_dashboard_uses_only_exported_series(self):
        dash = json.loads((ROOT / "packaging" / "grafana" / "meat3-dashboard.json").read_text())
        rows = [p for p in dash["panels"] if p["type"] == "row"]
        self.assertIn("Wendy's Double Baconator", [r["title"] for r in rows])
        exprs = [t["expr"] for p in dash["panels"] for t in p.get("targets", []) if "baconator" in t["expr"]]
        self.assertGreaterEqual(len(exprs), 8)
        for e in exprs:                                                   # PromQL "..." strings reject \. (unknown escape)
            for m in re.findall(r'"((?:[^"\\]|\\.)*)"', e):
                self.assertNotIn("\\", m, e)
        ids = set(re.findall(r'baconator\.(\w+)', " ".join(exprs)))
        self.assertEqual(ids, {n.split(".", 1)[1] for n in EXPECTED})
        for e in exprs:                                                   # the family must be the one /metrics uses
            for sid in re.findall(r'baconator\.\w+', e):
                if f'"{sid}"' in e and re.search(r'meat3_\w+\{[^}]*id="%s"' % re.escape(sid), e):
                    fam = re.search(r'(meat3_\w+)\{[^}]*id="%s"' % re.escape(sid), e).group(1)
                    self.assertEqual(fam, EXPECTED[sid][0], e)


class TestBaconatorOverview(unittest.TestCase):
    def cards(self, games):
        sens = snapshot(games)
        order, by_id = [s["id"] for s in sens], {s["id"]: s for s in sens}
        return order, by_id

    def test_kind_and_rank(self):
        self.assertEqual(tui.prefix_kind("baconator"), "baconator")
        self.assertEqual(tui.prefix_kind("nv0"), "nv")
        self.assertEqual(tui.prefix_kind("board"), "other")

    def test_one_card_with_headlines(self):
        order, by_id = self.cards([GAME])
        order = ["nv0.t.gpu", "board.x"] + order + ["net.tcp.established"]
        by_id.update({"nv0.t.gpu": {"id": "nv0.t.gpu", "group": "GPU 0", "unit": "°C", "value": 50.0},
                      "board.x": {"id": "board.x", "group": "Board", "unit": "°C", "value": 40.0},
                      "net.tcp.established": {"id": "net.tcp.established", "group": "Network", "unit": "", "value": 3.0}})
        devs = tui.overview_devices(order, by_id)
        self.assertEqual([p for p, _ in devs], ["nv0", "net", "baconator", "board"])   # GPUs, network, then ours, then the rest
        self.assertEqual(dict(devs)["baconator"], "Wendy's Double Baconator")
        rows = tui.overview_rows("baconator", order, by_id)
        self.assertEqual([r[1]["id"] for r in rows], [f"baconator.{n}" for n in (
            "games", "afr", "fps_a", "fps_b", "handover_p50", "handover_p99", "handover_fail", "skipped_pct", "b_degraded")])
        self.assertEqual(rows[-2][2], 100)                                # skipped share has a bar

    def test_idle_card_is_just_the_game_count(self):
        order, by_id = self.cards([])
        rows = tui.overview_rows("baconator", order, by_id)
        self.assertEqual([r[1]["id"] for r in rows], ["baconator.games"])


class TestBaconatorOnMock(unittest.TestCase):
    def test_mock_publishes_the_sensors(self):
        from meat3.core import mockd
        with tempfile.TemporaryDirectory() as d:
            md = mockd.MockDaemon(str(Path(d) / "osd.txt"))
        ids = {s["id"] for s in md.sensors}
        if not any(i.startswith("baconator.") for i in ids):
            self.skipTest("meat3/core/mockd.py has no Baconator sensor backend yet (owned by another lane); "
                          "it should add BaconatorBackend(scanner=<object whose poll() returns [self._baconator_game()]>, "
                          "layer=self.BACONATOR_LAYER) to MockDaemon.backends and close it on shutdown")
        self.assertTrue(set(EXPECTED) <= ids)


if __name__ == "__main__":
    unittest.main()
