"""Unit tests for tools/judder_frames.py (ruling 59's DEBUG comparison of start times). Run: python3 -m unittest discover -s tests/tools"""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import judder_frames as J  # noqa: E402


def line(i, owner, start, acq, kick, scr):
    return ("1 T2/wdb-scr DEBUG AFR_SCREEN_FRAME dev=D1 id=%d frame=%d owner=%s t_start_us=%d t_acq_us=%d t_kick_us=%d t_release_us=%d "
            "t_screen_us=%d lat_us=%d" % (i, i - 1, owner, start, acq, kick, scr - 100, scr, scr - start))


class JudderFramesTest(unittest.TestCase):
    def test_even_return_paired_kicks(self):
        """Present returns every 6 ms, B's acquire held 5 ms so its kick pairs with A's next: zero error by the return, half a
        period by the kick."""
        lines = []
        for i in range(1, 41):
            start = 1000 + i * 6000
            b = i % 2 == 1
            acq = start + (5000 if b else 10)
            lines.append(line(i, "b" if b else "a", start, acq, acq + 20, start + 17000))
        out = J.render("\n".join(lines), 5, 6)
        self.assertIn("| start | 39 | 0/0/0 | 17000 / 17000 | 0 |", out)
        self.assertIn("| kick | 39 | 4990/4990/4990 | 16970 / 11980 | 1663 |", out)
        self.assertIn("6 b 6000 11000 11020 22900 23000 17000", out)

    def test_missing_id_breaks_the_chain(self):
        lines = [line(1, "a", 1000, 1100, 1200, 9000), line(3, "b", 7000, 7100, 7200, 21000)]
        self.assertIn("| start | 0 | -/-/- |", J.render("\n".join(lines)))


if __name__ == "__main__":
    unittest.main()
