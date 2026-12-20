"""Every vulkaninfo the kit runs itself sets DISABLE_MANGOHUD=1, and so does the checklist's no-layer inventory command.

2026-11-23, two RX 9070 XT: MANGOHUD=1 was set in the test machine's login environment, and `vulkaninfo --summary` aborted inside
MangoHud after GPU1 ("double free or corruption"), with no layer of ours loaded. The kit's own inventory must not depend on that.
The game launch lines (G0-G7) are not checked here: whether MangoHud stays on them is the lead's decision.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WDB = os.path.normpath(os.path.join(HERE, "..", ".."))
# Scripts that ship in the kit or run on the test machine (package.sh installs them); developer-only test scripts are left out.
DEV_ONLY = re.compile(r"^(test-|build-|fuzz-|check-|make-|gen-|afr-dep-baseline)")
RUN_RE = re.compile(r"(^|[\s;(|&`$])vulkaninfo\s+--")


def vulkaninfo_runs(text):
    """Lines that run vulkaninfo (not comments, not `command -v`, not text printed for the reader)."""
    out = []
    for n, ln in enumerate(text.split("\n"), 1):
        s = ln.strip()
        if not s or s.startswith("#") or not RUN_RE.search(s):
            continue
        if re.match(r"^(emit|echo|printf|note|verdict)\b", s):
            continue
        m = RUN_RE.search(s)
        if s[:m.start()].count('"') % 2:  # inside a double-quoted string: text, not a command
            continue
        out.append((n, s))
    return out


class KitVulkaninfoMangohud(unittest.TestCase):
    def test_every_kit_vulkaninfo_disables_mangohud(self):
        d = os.path.join(WDB, "scripts")
        seen = 0
        for f in sorted(os.listdir(d)):
            if not f.endswith(".sh") or DEV_ONLY.match(f):
                continue
            with open(os.path.join(d, f), encoding="utf-8", errors="replace") as fh:
                for n, s in vulkaninfo_runs(fh.read()):
                    seen += 1
                    self.assertIn("DISABLE_MANGOHUD=1", s, "%s:%d runs vulkaninfo without DISABLE_MANGOHUD=1: %s" % (f, n, s))
        self.assertGreaterEqual(seen, 6)  # run_stage1 (2), run_stage3 (3), kit_gpus, run_chaos, collect_recon

    def test_checklist_section_1_disables_mangohud(self):
        with open(os.path.join(WDB, "docs", "TWO_CARD_DAY.md"), encoding="utf-8") as fh:
            doc = fh.read()
        sec = doc.split("## 1. ", 1)[1].split("\n## ", 1)[0]
        runs = [ln for ln in sec.split("\n") if "vulkaninfo --summary" in ln and ln.startswith("    ")]
        self.assertTrue(runs, "section 1 has no vulkaninfo command")
        for ln in runs:
            self.assertIn("DISABLE_MANGOHUD=1 vulkaninfo", ln)


if __name__ == "__main__":
    unittest.main()
