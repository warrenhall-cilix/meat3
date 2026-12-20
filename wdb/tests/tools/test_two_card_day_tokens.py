"""docs/TWO_CARD_DAY.md quotes lines the kit and the layer print; the owner greps for them on the day. This test takes every
backticked span of the checklist's table that looks like a log line or a field (a tag such as AFR_XFER or MIRROR_ICD_DIAG, or name=value
words) and checks it against the layer's format strings (src/), the scripts' output templates (scripts/) and the tools (tools/): a tag
or field that is renamed or dropped there breaks this test, not the day.

Rules, per span (placeholders `<...>`, `...` and a quoted value `="..."` cut it into segments):
  * every ALL_CAPS tag with an underscore (AFR_SCREEN, WDB_AFR_PACE ...) exists in the corpus;
  * a segment with name=value words matches, word for word and in that order, a format string or output template of the corpus (the
    values are wildcards; words the doc writes next to each other must be next to each other there too: a missing `vk=0` fails);
  * a value that is a lower-case identifier (hostptr_probe, auto_radv_nonblocking ...) exists in the corpus as a word.
PHRASES lists the quoted kit lines that are prose (not name=value): the doc must still quote them and the corpus must still print them.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WDB = os.path.normpath(os.path.join(HERE, "..", ".."))
DOC = os.path.join(WDB, "docs", "TWO_CARD_DAY.md")

# What the checklist quotes that is not written by the layer or the kit but by the machine or another tool, or is a placeholder.
NOT_OURS = {"PHYSICAL_DEVICE_TYPE_DISCRETE_GPU", "VK_SUCCESS", "VK_ERROR_OUT_OF_DEVICE_MEMORY", "PCIe", "KWIN_DRM_DEVICES"}
# Prose lines the kit prints that the checklist quotes: (text as the doc writes it, regex the corpus must hold). <..> and numbers in the
# doc text are wildcards already.
PHRASES = [
    ("lanes: cpu", r"lanes: \$chain_lanes[^\n]*\n|chain_lanes=cpu"),
    ("BAR0 16384 MiB (ReBAR: on)", r"BAR0 \$\{rb:-\?\} MiB \(ReBAR: \$\([^\n]*echo on "),
    ("SLOT link (port <bdf>, the card's own endpoint link is internal to its switch): 32.0 GT/s x8 (max 32.0 GT/s x8)",
     r"SLOT link \(port \$chain_slot, the card's own endpoint link is internal to its switch\): \$scs GT/s x\$scw \(max \$sms GT/s x\$smw\)"),
    ("A: <bdf of the monitor card> (drives the display (<n> connected connector(s)))",
     r'echo "A: \$\{gpu_a:--\} \(\$\{sel_why_a:-none\}\)"[^\n]*\n[^\n]*|sel_why_a="drives the display \(\$pcn connected connector\(s\)\)"'),
    ("B: <the other> (the other discrete card)", r'echo "B: \$\{gpu_b:--\} \(\$\{sel_why_b:-none\}\)"|sel_why_b="the other discrete card"'),
    ("THE COMPOSITOR IS PROBABLY NOT ON CARD A", r"THE COMPOSITOR IS PROBABLY NOT ON CARD A"),
    ("AFR ON TWO CARDS (first check): ALIVE", r"AFR ON TWO CARDS \(first check\): \$w[^\n]*|w=ALIVE"),
    ("util/util-summary.txt", r'mon_start "\$d/util"|util_summary "\$d/util"'),
]

# SMOOTH.md column headers that rows 14 and 17 name (tools/smooth_report.py).
SMOOTH_COLUMNS = ["start alt", "anim p50/p95 us", "anim p50/p95 pm", "lat A p50/p95", "lat B p50/p95", "lat A-B", "acq alt",
                  "anim(acq) p50/p95 us", "phase", "phase_pm_p50", "phase_holds", "phase_held_us"]


def corpus():
    """[(path, text)] of the layer's sources, the scripts and the tools, with adjacent C string literals joined."""
    out = []
    for sub, exts in (("src", (".cpp", ".h", ".c", ".hpp")), ("scripts", (".sh",)), ("tools", (".cpp", ".h", ".c", ".py", ".sh"))):
        for d, _, files in os.walk(os.path.join(WDB, sub)):
            if "tests" in d.split(os.sep) or "third_party" in d:
                continue
            for f in files:
                if f.endswith(exts):
                    p = os.path.join(d, f)
                    try:
                        with open(p, encoding="utf-8", errors="replace") as fh:
                            t = fh.read()
                    except OSError:
                        continue
                    t = re.sub(r'"\s*\n\s*"', "", t)          # "a" "b" -> "ab" (C format strings over several lines)
                    t = t.replace('\\"', '"')                 # \" in a format string is a quote in the printed line
                    out.append((p, t))
    return out


def read_doc():
    with open(DOC, encoding="utf-8") as fh:
        return fh.read()


def doc_spans():
    """[(row number, span)] of the backticked spans in the table rows of the checklist."""
    spans = []
    for ln in read_doc().splitlines():
        m = re.match(r"\|\s*(\d+)\s*\|", ln)
        if not m:
            continue
        for sp in re.findall(r"`([^`]+)`", ln):
            spans.append((int(m.group(1)), sp))
    return spans


TAG = re.compile(r"(?<![\w.-])[A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+(?![\w-])")
FIELD_WORD = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$")


def segments(span):
    """The log-like segments of a span: cut at <...>, `...` and a quoted value; each a list of words."""
    s = re.sub(r"=\"[^\"]*(\"|$)", '="', span)
    s = s.split('="')[0] + ('="' if '="' in s else "")
    s = s.replace('="', "=")
    parts = re.split(r"<[^>]*>|\.\.\.|[;,]\s|\s\(", s)
    return [p.split() for p in parts if p.strip()]


VAL = r"(?:\$\([^)]*\)|\$\{[^}]*\}|\S)*"    # a value: a word, or a shell expansion that may hold spaces


def word_regex(w):
    m = FIELD_WORD.match(w)
    if m:
        if m.group(1).startswith("_"):      # hs_<size>_map_on_b: the front part is built in code
            return re.escape(m.group(1))
        return re.escape(m.group(1)) + "=" + VAL
    if TAG.fullmatch(w):
        return re.escape(w)
    return None


def template_regex(words):
    """A regex for consecutive words that are tags or name=value; None when the segment is prose."""
    rx = []
    for w in words:
        r = word_regex(w.strip("`'.,"))
        if r is None:
            if rx:                      # prose inside a log-like segment: any one word
                rx.append(r"\S+")
                continue
            return None
        rx.append(r)
    if not any("=" in r or TAG.fullmatch(w) for r, w in zip(rx, words)):
        return None
    return r"\s+".join(rx)


class TwoCardDayTokens(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.corpus = corpus()
        cls.all_text = "\n".join(t for _, t in cls.corpus)
        cls.words = set(re.findall(r"[A-Za-z0-9_]+", cls.all_text))

    def found(self, rx):
        pat = re.compile(rx)
        return any(pat.search(t) for _, t in self.corpus)

    def test_the_checklist_has_rows_and_spans(self):
        spans = doc_spans()
        self.assertGreaterEqual(len({r for r, _ in spans}), 15)
        self.assertGreater(len(spans), 100)
        self.assertGreater(len(self.corpus), 100)

    def test_every_tag_the_checklist_quotes_is_printed_somewhere(self):
        bad = []
        for row, sp in doc_spans():
            for tag in TAG.findall(sp):
                if tag in NOT_OURS or tag in self.words:
                    continue
                bad.append("row %d: %s (in `%s`)" % (row, tag, sp[:80]))
        self.assertEqual(bad, [], "the checklist quotes a tag that no source, script or tool contains any more")

    def test_every_quoted_line_matches_a_format_string_or_output_template(self):
        bad = []
        for row, sp in doc_spans():
            if sp.lstrip().startswith(("./", "-", "WDB_STAGE3_SKIP")) or sp.startswith("/"):
                continue
            for words in segments(sp):
                rx = template_regex(words)
                if rx is None:
                    continue
                if not self.found(rx):
                    bad.append("row %d: `%s` in `%s`" % (row, " ".join(words), sp[:100]))
        self.assertEqual(bad, [], "the checklist quotes a field or a field order the layer / kit no longer prints")

    def test_values_that_are_names_exist(self):
        bad = []
        for row, sp in doc_spans():
            for m in re.finditer(r"(?<![\w.])[a-z][a-z0-9_]*=([a-z][a-z0-9_]{4,})\b(?![/(<])", sp):
                v = m.group(1)
                if v not in self.words:
                    bad.append("row %d: %s (in `%s`)" % (row, v, sp[:80]))
        self.assertEqual(bad, [], "a value the checklist quotes is not in the sources or scripts any more")

    def test_quoted_kit_lines(self):
        doc = read_doc()
        bad = []
        for ph, rx in PHRASES:
            if ph not in doc:
                bad.append("the checklist no longer quotes: %s" % ph)
                continue
            if not self.found(rx):
                bad.append("no script or source prints: %s" % ph)
        self.assertEqual(bad, [])

    def test_smooth_report_columns_the_checklist_names(self):
        """Rows 14 and 17 tell the reader which SMOOTH.md columns to read (ruling 59). Each must be a column header that
        tools/smooth_report.py prints: `anim_acq_us_p50`, the figure row 14 calls "what to read", had no column until join-j."""
        doc = read_doc()
        with open(os.path.join(WDB, "tools", "smooth_report.py"), encoding="utf-8") as f:
            src = f.read()
        bad = []
        for col in SMOOTH_COLUMNS:
            if "`%s`" % col not in doc:
                bad.append("the checklist no longer names the column: %s" % col)
            if '"%s"' % col not in src:
                bad.append("smooth_report.py prints no column: %s" % col)
        self.assertEqual(bad, [])

    def test_a_missing_field_in_a_quoted_line_is_caught(self):
        """The row 5 mistake (2026-11-18): the doc left out `vk=0`; the layer prints `result=... vk=... note=`."""
        good = template_regex(segments('MIRROR_ICD_DIAG probe name=dmabuf result=yes/VK_SUCCESS vk=0 note="two devices: x"')[0])
        bad = template_regex(segments('MIRROR_ICD_DIAG probe name=dmabuf result=yes/VK_SUCCESS note="two devices: x"')[0])
        self.assertTrue(self.found(good))
        self.assertFalse(self.found(bad))
        renamed = template_regex(segments("AFR_XFER dev=D0 rung_now=hostptr")[0])
        self.assertFalse(self.found(renamed))


if __name__ == "__main__":
    unittest.main()
