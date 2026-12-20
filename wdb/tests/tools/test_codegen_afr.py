"""Codegen self-tests for the Stage 2b P3 `afr` xfer decisions (codegen/mirror.py Mirror._check_xfer,
docs/stage2b/P3-xfer-variant.md 3.2 / 11.3): each broken overrides file must fail with its documented message.
Run: /usr/bin/python3 -m unittest discover -s tests/tools   (or python3 tests/tools/test_codegen_afr.py)
"""
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
CODEGEN = os.path.join(HERE, "..", "..", "codegen")
sys.path.insert(0, CODEGEN)
import gen  # noqa: E402
import mirror  # noqa: E402

_REG = None
_RULES = None


def build(overrides_text):
    """Constructs the mirror model from the real inputs with `overrides_text` as mirror_overrides.txt."""
    global _REG, _RULES
    if _REG is None:
        _REG = gen.Registry(gen.DEFAULT_XML)
        _RULES = gen.load_policy(gen.DEFAULT_POLICY)
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="utf-8") as f:
        f.write(overrides_text)
        path = f.name
    try:
        return mirror.Mirror(_REG, lambda n: gen.policy_for(n, _RULES), mirror.load_allow(gen.MIRROR_ALLOW), mirror.Overrides(path))
    finally:
        os.unlink(path)


def real():
    with open(gen.MIRROR_OVERRIDES, encoding="utf-8") as f:
        return f.read()


def without_line(text, startswith):
    lines = text.split("\n")
    out = [ln for ln in lines if not ln.startswith(startswith)]
    assert len(out) < len(lines), startswith
    return "\n".join(out)


class AfrXferChecks(unittest.TestCase):
    def fails(self, text, *needles):
        with self.assertRaises(SystemExit) as cm:
            build(text)
        msg = str(cm.exception.code)
        for n in needles:
            self.assertIn(n, msg)
        return msg

    def test_real_file_passes(self):
        m = build(real())
        self.assertEqual(m.afr["vkCmdCopyBuffer"] & {"xfer", "xfer_always", "none"}, {"xfer"})
        self.assertIn("xfer_always", m.afr["vkCmdBeginRenderPass"])
        self.assertIn("render", m.afr["vkCmdBeginRenderPass"])
        self.assertIn("none", m.afr["vkCmdDraw"])

    def test_unclassified_command(self):
        # a command that carries only `render` (the draws lose their `none` line)
        text = real().replace("afr none vkCmdDraw* vkCmdDrawMesh* ", "afr none ")
        self.fails(text, "needs exactly one of afr xfer / xfer_always / none", "vkCmdDraw ")

    def test_xfer_and_render(self):
        text = real() + "\nafr xfer vkCmdDraw\n"
        self.fails(text, "afr xfer on vkCmdDraw, which is render work")

    def test_two_decisions(self):
        text = real() + "\nafr none vkCmdCopyBuffer\n"
        self.fails(text, "none and xfer on vkCmdCopyBuffer", "exactly one of")

    def test_xfer_on_inside_only(self):
        text = real().replace("afr xfer_always vkCmdBeginRenderPass{,2,2KHR} vkCmdNextSubpass{,2,2KHR}", "afr xfer_always vkCmdBeginRenderPass{,2,2KHR} vkCmdNextSubpass{2,2KHR}")
        text += "\nafr xfer vkCmdNextSubpass\n"
        self.fails(text, "afr xfer on vkCmdNextSubpass, which is only valid inside a render pass")

    def test_xfer_on_execute_without_secondaries(self):
        text = without_line(real(), "afr secondaries ")
        self.fails(text, "afr xfer on vkCmdExecuteCommands needs afr secondaries")

    def test_xfer_always_with_render_only_on_render_pass_begin(self):
        text = real().replace("afr none vkCmdDraw* vkCmdDrawMesh* ", "afr none vkCmdDrawIndexed* vkCmdDrawIndirect* vkCmdDrawMesh* ")
        text += "\nafr xfer_always vkCmdDraw\n"
        self.fails(text, "afr xfer_always with render on vkCmdDraw")


if __name__ == "__main__":
    unittest.main()
