"""The layer must not link libm (scripts/check-abi.sh refuses a layer with libm NEEDED: a new library in every game process). That check
runs only in the kit build (scripts/build-sniper.sh); this test catches the usual cause earlier, on every run of the tool tests: a call
of a libm function (std::sqrt, pow, exp, log ...) in the layer's sources. Such a call stays a call to libm even when the compiler has an
instruction for it (std::sqrt keeps a call for errno). Use own maths instead (afr_learn_logic.h sqrt_pos, hud/color.cpp ln_pos).
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "..", "src"))

LIBM = ("sqrt", "cbrt", "pow", "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "sin", "cos", "tan", "asin", "acos", "atan",
        "atan2", "sinh", "cosh", "tanh", "erf", "erfc", "hypot", "fmod", "remainder", "lgamma", "tgamma")
NAMES = "|".join(n + s for n in LIBM for s in ("", "f", "l"))
# std::sqrt( / ::sqrt( / sqrt( as a free call (not a member .x( or ->x(, not part of a longer name, not a declaration of our own).
# A bare log( is the layer's own logging function (topology.cpp and others), so log/logf/logl count only when qualified (std::log().
BARE = "|".join(n + s for n in LIBM if n != "log" for s in ("", "f", "l"))
CALL = re.compile(r"(?<![\w.>:])(?:(?:std\s*::\s*|::\s*)(?:" + NAMES + r")|(?:" + BARE + r"))\s*\(")


def strip(text):
    """Source text without comments and string or character literals (kept as empty quotes, line count unchanged)."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            seg = text[i:n if j < 0 else j + 2]
            out.append("\n" * seg.count("\n"))
            i = n if j < 0 else j + 2
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(c + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def offenders(root=SRC):
    found = []
    for d, _, files in os.walk(root):
        for f in files:
            if not f.endswith((".cpp", ".h", ".hpp", ".c", ".cc")):
                continue
            p = os.path.join(d, f)
            with open(p, encoding="utf-8", errors="replace") as fh:
                text = strip(fh.read())
            for m in CALL.finditer(text):
                line = text.count("\n", 0, m.start()) + 1
                found.append(f"{os.path.relpath(p, root)}:{line}: {m.group(0).strip()}")
    return found


class LayerNoLibm(unittest.TestCase):
    def test_no_libm_calls_in_layer_sources(self):
        self.assertEqual(offenders(), [], "the layer must not call libm (check-abi refuses libm NEEDED); use own maths")

    def test_detector_sees_a_call(self):
        self.assertTrue(CALL.search(strip("double z = u / std::sqrt(var);")))
        self.assertTrue(CALL.search(strip("x = pow(a, b);")))
        self.assertFalse(CALL.search(strip("// std::sqrt(var) in a comment\nconst char* s = \"log(x)\";")))
        self.assertTrue(CALL.search(strip("y = std::log(x);")))
        self.assertFalse(CALL.search(strip("w.log(1); p->exp(2); my_sqrt(3); log::write(4); log(buf); a::sqrt(5);")))


if __name__ == "__main__":
    unittest.main()
