"""Unit tests for tools/td_timeline.py (docs/AFR.md 19.4) with a small synthetic debug log: the per-frame row's legs and the
pair medians. Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import subprocess
import sys
import tempfile
import unittest

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "td_timeline.py")


def tdone(f, owner, kick, call, done):
    return f"[D] t=1 AFR_TDONE frame={f} owner={owner} t_kick_us={kick} t_call_us={call} t_done_us={done} c2d_us={done - call} svc_us=1\n"


def lat(f, owner, render, c2rel, hold=0):
    return (f"[D] t=1 AFR_LAT_FRAME frame={f} owner={owner} ready=1 inline=0 s2rel_us=1 k2rel_us=1 c2rel_us={c2rel} render_us={render} "
            f"queue_us=0 xfer_us=0 hold_us={hold} other_us=0 present_us=100\n")


class TdTimeline(unittest.TestCase):
    def run_tool(self, text, *args):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "wdb.log")
            with open(p, "w") as f:
                f.write(text)
            return subprocess.run([sys.executable, "-I", "-B", TOOL, p, *args], capture_output=True, text=True, check=True).stdout

    def test_pair_legs(self):
        # pattern ab: 20 a, 21 b, 22 a, 23 b (us). A(22) is kicked 600 us after B(21) and truly completes 3700 us before it.
        log = (tdone(20, "a", 0, 30, 6000) + lat(20, "a", 10000, 15000) +
               tdone(21, "b", 1000, 1050, 12300) + "[D] t=1 AFR_TDONE_IMG frame=21 owner=b t_img_us=12900\n" + lat(21, "b", 11400, 11900) +
               tdone(22, "a", 1600, 1640, 8600) + lat(22, "a", 10900, 16300, hold=5000) +
               tdone(23, "b", 12400, 12450, 23700) + "[D] t=1 AFR_TDONE_IMG frame=23 owner=b t_img_us=24300\n" + lat(23, "b", 11300, 11800))
        out = self.run_tool(log, "20", "4")
        rows = {ln.split("|")[1].strip(): [c.strip() for c in ln.split("|")[1:-1]] for ln in out.splitlines() if ln.startswith("| 2")}
        self.assertEqual(sorted(rows), ["20", "21", "22", "23"])
        r22 = rows["22"]
        # frame, own, kick, call, true done, seen done, img on A, release, k2d, c2d, look lag, ...
        self.assertEqual(r22[1], "a")
        self.assertEqual(r22[2], "1,600")
        self.assertEqual(r22[4], "8,600")
        self.assertEqual(r22[5], "12,540")  # call + AFR_LAT render
        self.assertEqual(r22[8:11], ["7000", "6960", "3940"])
        self.assertIn("A(k+1) true done - B(k) true done: p10 -3700 p50 -3700 p90 -3700 (n=1)", out)
        self.assertIn("A(k+1) kick - B(k) kick: p10 600 p50 600 p90 600 (n=1)", out)
        self.assertIn("a: kick->true done: p10 6000 p50 6500 p90 7000 (n=2)", out)
        self.assertIn("b: true done(B)->img on A (B host step + A copy-in + wakes): p10 600 p50 600 p90 600 (n=2)", out)


if __name__ == "__main__":
    unittest.main()
