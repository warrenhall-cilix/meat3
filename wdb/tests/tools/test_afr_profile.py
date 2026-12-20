"""Unit tests for tools/afr_profile.py: the profile parser (a mirror of src/layer/mirror/afr_dep_profile.h), the make
command on synthetic layer logs, and, when the C++ checker is available, byte-for-byte agreement of the two parsers.

Run: python3 -m unittest discover -s tests/tools -p test_afr_profile.py
The agreement tests need tools/wdb_profile_check: WDB_PROFILE_CHECK=<path> (ctest sets it), else build-mac/ is tried;
without it they are skipped.
"""
from __future__ import annotations

import contextlib
import io
import os
import random
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import afr_profile as P  # noqa: E402

FIX = os.path.join(ROOT, "tests", "unit", "fixtures", "profiles")


def fixture(name):
    with open(os.path.join(FIX, name), "rb") as f:
        return f.read()


def checker():
    p = os.environ.get("WDB_PROFILE_CHECK")
    if p and os.path.exists(p):
        return p
    for d in ("build-mac", "build", "build-lavapipe", "build-arm64"):
        c = os.path.join(ROOT, d, "wdb_profile_check")
        if os.path.exists(c):
            return c
    return None


def has_error(p, line, reason):
    want = "line %d: %s: " % (line, reason)
    return any(e.startswith(want) for e in p.errors)


class ParserTests(unittest.TestCase):
    def test_example(self):
        p = P.parse_profile(fixture("example.prof"))
        self.assertFalse(p.fatal)
        self.assertEqual(p.errors, [])
        self.assertEqual(len(p.rules), 3)
        self.assertEqual(p.rules[0].sel.name_glob, "wdb_smoke.afr_accum.history")
        self.assertEqual(p.rules[1].sel.ord, 0)
        self.assertEqual(p.default.policy, "tolerate")
        self.assertTrue(p.has_name_rules and p.has_transfer)

    def test_full(self):
        p = P.parse_profile(fixture("full.prof"))
        self.assertFalse(p.fatal)
        self.assertEqual(p.errors, [])
        self.assertEqual(len(p.rules), 11)
        self.assertEqual(p.rules[1].sel.name_glob, 'quote"d \\ back')
        self.assertEqual(p.rules[3].sel.h, 960)
        self.assertEqual(p.rules[3].sel.d, 1)
        self.assertEqual(p.rules[4].sel.usage_has, 0xBF)
        self.assertEqual([e.cls for e in p.recon], ["persistent", "unknown", "transient"])
        self.assertEqual(p.recon[0].name, "TAA_History")

    def test_errors(self):
        p = P.parse_profile(fixture("errors.prof"))
        self.assertFalse(p.fatal)
        self.assertEqual(len(p.errors), 31)
        for line, reason in [(3, "unknown_directive"), (5, "unknown_policy"), (9, "bad_number"), (10, "bad_value"), (17, "no_selector"),
                             (19, "duplicate_key"), (21, "unterminated_quote"), (23, "selector_in_default"),
                             (26, "duplicate_default"), (27, "unsupported_in_2b"), (28, "duplicate_version"),
                             (29, "missing_key"), (34, "unknown_directive")]:
            self.assertTrue(has_error(p, line, reason), (line, reason))
        # ruling 66: an unknown policy word keeps its line, read as transfer (line 5: policy=teleport)
        self.assertEqual([r.sel.name_glob for r in p.rules], ["ok", "x", "last"])
        self.assertEqual(p.rules[1].policy, "transfer")

    def test_new_keys(self):
        """Rulings 64-66: evidence=, need_mips=, need_layers=, policy=own; what an older reader does with them."""
        p = P.parse_profile("version 1\nimage ord=1 policy=transfer evidence=uncertain need_mips=0,2-4 need_layers=*\n"
                            "image ord=2 policy=own\nimage ord=3 policy=transfer need_mips=5-1\nimage ord=4 policy=transfer need_layers=a\n"
                            "image ord=5 policy=transfer evidence=maybe\nimage ord=6 policy=\n")
        self.assertEqual([(r.sel.ord, r.policy) for r in p.rules], [(1, "transfer"), (2, "own")])
        self.assertTrue(p.rules[0].uncertain)
        self.assertEqual(p.rules[0].mips, [(0, 0), (2, 4)])
        self.assertEqual(P.subset_text(p.rules[0].mips), "0,2-4")
        self.assertTrue(p.has_transfer)
        for line, reason in [(4, "bad_value"), (5, "bad_number"), (6, "bad_value"), (7, "bad_value")]:
            self.assertTrue(has_error(p, line, reason), (line, reason))
        many = ",".join(str(i) for i in range(P.SUBSET_MAX_RANGES + 1))
        self.assertTrue(has_error(P.parse_profile("version 1\nimage ord=1 policy=transfer need_mips=%s\n" % many), 2, "bad_value"))

    def test_own_pair(self):
        """Ruling 68.10: policy=own_pair is a transfer image to this reader's table; an older reader (no own_pair) reads it as
        transfer (unknown_policy, the line kept), so the image stays synchronised there."""
        p = P.parse_profile("version 1\nimage ord=2 policy=own_pair\nimage ord=3 policy=own_pair\n")
        self.assertEqual([(r.sel.ord, r.policy) for r in p.rules], [(2, "own_pair"), (3, "own_pair")])
        self.assertTrue(p.has_transfer)
        self.assertEqual(p.errors, [])
        saved = P.POLICIES
        try:
            P.POLICIES = tuple(x for x in saved if x != "own_pair")  # the reader before ruling 68.10
            old = P.parse_profile("version 1\nimage ord=2 policy=own_pair\n")
            self.assertEqual([(r.sel.ord, r.policy) for r in old.rules], [(2, "transfer")])
            self.assertTrue(has_error(old, 2, "unknown_policy"))
            self.assertTrue(old.has_transfer)
        finally:
            P.POLICIES = saved

    def test_fatal(self):
        for name, reason in [("fatal_noversion.prof", "missing_version"), ("fatal_version2.prof", "unsupported_version"),
                             ("fatal_versionjunk.prof", "unsupported_version"), ("fatal_empty.prof", "missing_version"),
                             ("fatal_comments_only.prof", "missing_version")]:
            p = P.parse_profile(fixture(name))
            self.assertTrue(p.fatal, name)
            self.assertIn(reason, p.fatal_reason)
        big = b"version 1\n" + b"#" * (P.MAX_BYTES - 10)
        self.assertFalse(P.parse_profile(big).fatal)
        self.assertEqual(P.parse_profile(big + b"#").fatal_reason, "too_big")
        many = "version 1\n" + "".join("image ord=%d policy=transfer\n" % i for i in range(P.MAX_RULES + 1))
        self.assertIn("too_many_rules", P.parse_profile(many).fatal_reason)

    def test_glob(self):
        g = P.glob_match
        self.assertTrue(g("TAA*", "TAA_History"))
        self.assertFalse(g("TAA*", "taa"))
        self.assertTrue(g("[!abc]x", "dx"))
        self.assertTrue(g("[]]", "]"))
        self.assertTrue(g("[^a]", "^"))
        self.assertTrue(g("x[", "x["))
        self.assertTrue(g("a\\b", "a\\b"))
        for n in ("a*b?c[d]", "[!x]", "*", "x[", "]"):
            self.assertTrue(g(P.glob_escape(n), n))
        self.assertFalse(g(P.glob_escape("a*"), "abc"))

    def test_dump(self):
        p = P.parse_profile('version 1\nimage name="a \\"b" ord=3 policy=transfer\ndefault policy=discard\nrecon sig=s ord=* class=unknown\nbogus\n')
        self.assertEqual(P.dump_profile(p),
                         'version 1\n'
                         'fatal 0 ""\n'
                         'flags name_rules=1 transfer=1 recon_rules=0\n'
                         'rule line=2 name="a \\"b" sig="" format="" ord=3 w=0 h=0 d=0 mips=0 layers=0 samples=0 usage_has=0x0 recon=off policy=transfer when=written evidence=needed need_mips=* need_layers=*\n'
                         'default line=3 name="" sig="" format="" ord=-1 w=0 h=0 d=0 mips=0 layers=0 samples=0 usage_has=0x0 recon=off policy=discard when=written evidence=needed need_mips=* need_layers=*\n'
                         'recon line=4 sig="s" name="" ord=-1 bytes=0 class=unknown\n'
                         'error line 5: unknown_directive: bogus\n')


# A layer log of one audited run (8.1 of the bench: afr_accum without a profile) plus the recon's table in both the
# P5 form (AFR_DEP_TOP, periodic and destroy blocks) and the P6 form (AFR_DEP kind=image).
SIG_H = "2d:B8G8R8A8_UNORM:1280x720x1:m1:l1:s1:u0x13:f0x0:t0"
LOG = "\n".join([
    "100 T1/main INFO AFR_PROFILE state=unset path=- version=0",
    "200 T1/main INFO AFR_DEP dev=D0 frame=4 dt_us=16000 work=3",  # per-frame line: no kind=, ignored
    '300 T1/main INFO AFR_DEP_TOP dev=D0 why=periodic rank=1 kind=img id=5 name="old" fmt=R8_UNORM extent=4x4x1 mips=1 layers=1 samples=1 usage=0x10 bytes=16 live=1 class=persistent',
    '400 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=1 kind=img id=812 name="TAA_History" fmt=R16G16B16A16_SFLOAT extent=2560x1440x1 mips=1 layers=1 samples=1 usage=0x8f bytes=29491200 live=1 class=persistent frames_w=3600',
    '401 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=2 kind=buf id=3 name=- fmt=- extent=- mips=0 layers=0 samples=0 usage=0x0 bytes=65536 live=1 class=persistent',
    '402 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=3 kind=img id=813 name=- fmt=D32_SFLOAT extent=2560x1440x1 mips=1 layers=1 samples=1 usage=0x24 bytes=14745600 live=1 class=static',
    '403 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=4 kind=img id=814 name="uav \\"x\\"" fmt=R32_UINT extent=64x64x1 mips=1 layers=1 samples=1 usage=0x8 bytes=16384 live=1 class=uav',
    '404 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=5 kind=img id=815 name="t" fmt=R8_UNORM extent=8x8x1 mips=1 layers=1 samples=1 usage=0x10 bytes=64 live=0 class=transient',
    '405 T1/main INFO AFR_DEP_TOP dev=D0 why=destroy rank=6 kind=img id=816 name="odd" fmt=- extent=- mips=1 layers=1 samples=1 usage=0x10 bytes=64 live=0 class=persistent',
    '500 T1/main INFO AFR_DEP kind=image sig=%s ord=0 name="wdb_smoke.afr_accum.history" bytes=3686400 class=persistent' % SIG_H,
    '501 T1/main INFO AFR_DEP kind=image sig=%s ord=0 name="wdb_smoke.afr_accum.history" bytes=3686400 class=persistent' % SIG_H,
    "600 T1/main INFO AFR_PROFILE_SUGGEST image sig=%s name=\"wdb_smoke.afr_accum.history\" policy=transfer   # from 3 audits: ok=0 stale_harmless=0 stale_propagated=3 diverged=0 claim_broken=0 tolerated=0 skipped=0 skipped_cap=0" % SIG_H,
    "601 T1/main INFO AFR_PROFILE_SUGGEST image sig=%s ord=1 policy=discard   # from 4 audits: ok=1 stale_harmless=3" % SIG_H,
    "700 T1/main INFO AFR_PROFILE_SUGGEST image sig=%s name=\"wdb_smoke.afr_accum.history\" policy=transfer   # from 4 audits: ok=0 stale_harmless=0 stale_propagated=4 diverged=0 claim_broken=0 tolerated=0 skipped=0 skipped_cap=0" % SIG_H,
    "AFR_PROFILE_SUGGEST image sig=x:# ord=2 policy=transfer",  # a bare (grepped) line; '#' inside a value is a comment
    "",
])

EXPECTED = """version 1
# written by afr_profile.py make from run1.log

# Audit suggestions (AFR_PROFILE_SUGGEST). They come first: the first matching rule wins.
# from 4 audits: ok=1 stale_harmless=3
image sig=SIGH ord=1 policy=discard
# from 4 audits: ok=0 stale_harmless=0 stale_propagated=4 diverged=0 claim_broken=0 tolerated=0 skipped=0 skipped_cap=0
image sig=SIGH name="wdb_smoke.afr_accum.history" policy=transfer
# ord=2 policy=transfer
image sig=x:

# The recon's persistent images are transferred; edit or remove to taste.
image recon=persistent policy=transfer

# Recon table (images a run reported; data for the recon= selector).
recon sig=SIGH ord=0 name="wdb_smoke.afr_accum.history" bytes=3686400 class=persistent
recon sig=*:R16G16B16A16_SFLOAT:2560x1440x1:m1:l1:s1:u0x8f:f*:t* ord=* name="TAA_History" bytes=29491200 class=persistent
recon sig=*:D32_SFLOAT:2560x1440x1:m1:l1:s1:u0x24:f*:t* ord=* bytes=14745600 class=persistent
recon sig=*:R32_UINT:64x64x1:m1:l1:s1:u0x8:f*:t* ord=* name="uav \\"x\\"" bytes=16384 class=unknown
recon sig=*:R8_UNORM:8x8x1:m1:l1:s1:u0x10:f*:t* ord=* name="t" bytes=64 class=transient
""".replace("SIGH", SIG_H)


class MakeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.log = os.path.join(self.tmp.name, "run1.log")
        with open(self.log, "w") as f:
            f.write(LOG)

    def tearDown(self):
        self.tmp.cleanup()

    def test_make_from_log(self):
        text, notes = P.make_profile([self.log])
        self.assertEqual(text, EXPECTED)
        self.assertTrue(any("1 recon row(s) skipped" in n for n in notes), notes)
        self.assertTrue(any("1 buffer row(s)" in n for n in notes), notes)
        # "image sig=x:" (cut at the '#') is a legal rule without a policy: the tool reports it rather than hiding it.
        self.assertTrue(any("no_policy" in n for n in notes), notes)
        p = P.parse_profile(text)
        self.assertFalse(p.fatal)
        self.assertEqual(len(p.recon), 5)
        # The signature glob written for a P5 row matches the layer's real signature of that image.
        self.assertTrue(P.glob_match(p.recon[1].sig, "2d:R16G16B16A16_SFLOAT:2560x1440x1:m1:l1:s1:u0x8f:f0x0:t0"))
        self.assertFalse(P.glob_match(p.recon[1].sig, "2d:R16G16B16A16_SFLOAT:2560x1440x1:m1:l1:s1:u0x97:f0x0:t0"))

    def test_make_keeps_old_rules_and_is_stable(self):
        old = ("version 1\n# my notes\nimage name=keep policy=tolerate\n"
               "image sig=%s ord=1 policy=discard\ndefault policy=tolerate\nrecon sig=zzz ord=* class=unknown\n" % SIG_H)
        text, _ = P.make_profile([self.log], old)
        lines = text.split("\n")
        # The suggestion identical to an old rule is not repeated; the others come before the old rules.
        self.assertEqual(sum(1 for ln in lines if ln.startswith("image sig=%s ord=1" % SIG_H)), 1)
        i_sug = lines.index('image sig=%s name="wdb_smoke.afr_accum.history" policy=transfer' % SIG_H)
        i_old = lines.index("image name=keep policy=tolerate")
        self.assertLess(i_sug, i_old)
        self.assertIn("# my notes", lines)
        self.assertIn("default policy=tolerate", lines)
        self.assertNotIn("recon sig=zzz ord=* class=unknown", lines)  # replaced by this run's table
        # Run it again on its own output: nothing accumulates.
        text2, _ = P.make_profile([self.log], text)
        self.assertEqual(text2.count(P.HDR_OLD), 1)
        self.assertEqual(text2.count("image recon=persistent policy=transfer"), 1)
        text3, _ = P.make_profile([self.log], text2)
        self.assertEqual(text2, text3)

    def test_make_without_table_keeps_old_recon(self):
        log2 = os.path.join(self.tmp.name, "run2.log")
        with open(log2, "w") as f:
            f.write("1 T1/m INFO AFR_AUDIT frame=8 result=ok\n")
        text, notes = P.make_profile([log2], "version 1\nrecon sig=zzz ord=* class=unknown\n")
        self.assertIn("recon sig=zzz ord=* class=unknown", text)
        self.assertTrue(any("kept" in n for n in notes))
        self.assertTrue(any("no AFR_PROFILE_SUGGEST" in n for n in notes))
        with self.assertRaises(ValueError):
            P.make_profile([log2], "version 7\n")

    def test_cli(self):
        sink = io.StringIO()
        with contextlib.redirect_stdout(sink), contextlib.redirect_stderr(sink):
            self._cli()
        self.assertIn("AFR_PROFILE_ERROR line 3: unknown_directive", sink.getvalue())

    def _cli(self):
        out = os.path.join(self.tmp.name, "new.prof")
        self.assertEqual(P.main(["make", "--log", self.log, "--out", out]), 0)
        with open(out) as f:
            self.assertEqual(f.read(), EXPECTED)
        self.assertEqual(P.main(["check", "--profile", os.path.join(FIX, "example.prof")]), 0)
        self.assertEqual(P.main(["check", "--profile", os.path.join(FIX, "errors.prof")]), 1)
        self.assertEqual(P.main(["check", "--profile", os.path.join(FIX, "fatal_version2.prof")]), 2)
        self.assertEqual(P.main(["check", "--profile", os.path.join(self.tmp.name, "missing.prof")]), 3)
        line = P.summary(P.parse_profile(fixture("example.prof")), "p")
        self.assertEqual(line, "AFR_PROFILE state=ok path=p version=1 rules=3 recon=0 default=tolerate errors=0 name_rules=1")


def fuzz_profiles(n, seed=1234):
    """Random profiles: most lines valid (built from the grammar), the rest broken in the ways the grammar names."""
    rnd = random.Random(seed)
    valid_sel = [lambda: "name=" + rnd.choice(["TAA*", '"my rt"', "[!a]*", "h", '"q\\"x"']),
                 lambda: "sig=" + rnd.choice(["2d:*", "*:R8_UNORM:*", "3d:R16G16B16A16_SFLOAT:*"]),
                 lambda: "format=" + rnd.choice(["*", "R8_UNORM", "D32_SFLOAT"]),
                 lambda: "ord=" + rnd.choice(["*", "0", "12", "9223372036854775807"]),
                 lambda: "extent=" + rnd.choice(["1707x960", "*x960x1", "*x*", "4096x4096x1"]),
                 lambda: rnd.choice(["mips", "layers", "samples"]) + "=" + rnd.choice(["1", "6", "4294967295"]),
                 lambda: "usage_has=" + rnd.choice(["storage", "color_attachment,sampled", "input_attachment,transfer_src"]),
                 lambda: "recon=" + rnd.choice(["persistent", "unknown", "any"])]
    pol = lambda: "policy=" + rnd.choice(["transfer", "replicate", "tolerate", "discard"])
    when = lambda: "when=" + rnd.choice(["written", "always"])

    def valid_line():
        k = rnd.random()
        if k < 0.6:
            parts = ["image"] + [rnd.choice(valid_sel)() for _ in range(rnd.randint(1, 3))] + [pol()]
            if rnd.random() < 0.3:
                parts.append(when())
            return parts
        if k < 0.7:
            return ["default", pol()] + ([when()] if rnd.random() < 0.5 else [])
        parts = ["recon", "sig=" + rnd.choice(["2d:*", "*:R8_UNORM:4x4x1:m1:l1:s1:u0x10:f*:t*"]), "ord=" + rnd.choice(["*", "3"]),
                 "class=" + rnd.choice(["persistent", "unknown", "transient"])]
        if rnd.random() < 0.5:
            parts.append('name="%s"' % rnd.choice(["TAA_History", "a b", "x"]))
        if rnd.random() < 0.5:
            parts.append("bytes=%d" % rnd.randint(0, 1 << 40))
        return parts

    keys = ["name", "sig", "format", "ord", "extent", "mips", "layers", "samples", "usage_has", "recon", "policy", "when",
            "class", "bytes", "bogus", ""]
    vals = ["*", "1", "0", "-1", "12x", "1707x960", "*x960x1", "1x2x3x4", "0x5", "17", "transfer", "always", "written",
            "persistent", "unknown", "any", "transient", "color_attachment,sampled", "storage,bad", '"q t"', '"un', 'a\\"b',
            '"e\\\\x"', "TAA*", "[!a]*", "2d:*", "R8_UNORM", "", "99999999999999999999999", "#c", "x#y"]
    dirs = ["image", "default", "recon", "buffer", "version", "frob", "name=x", ""]
    out = []
    for _ in range(n):
        lines = []
        r = rnd.random()
        if r < 0.85:
            lines.append(rnd.choice(["version 1", "version 1 # v", "  version\t1"]))
        elif r < 0.95:
            lines.append(rnd.choice(["version 2", "version", '"version 1', "image name=x policy=transfer"]))
        for _ in range(rnd.randint(0, 12)):
            if rnd.random() < 0.7:
                parts = valid_line()
                if rnd.random() < 0.2:  # one mutation: a broken value, a duplicate key, a stray word
                    i = rnd.randrange(len(parts))
                    parts[i] = rnd.choice([parts[i] + rnd.choice(vals), rnd.choice(keys) + "=" + rnd.choice(vals),
                                           parts[min(i + 1, len(parts) - 1)], rnd.choice(vals)])
            else:
                parts = [rnd.choice(dirs)] + [rnd.choice(vals) if rnd.random() < 0.1 else "%s=%s" % (rnd.choice(keys), rnd.choice(vals))
                                              for _ in range(rnd.randint(0, 5))]
            ln = rnd.choice([" ", "\t", "  "]).join(parts)
            if rnd.random() < 0.1:
                ln += " # comment"
            if rnd.random() < 0.1:
                ln += "\r"
            lines.append(ln)
        out.append(("\n".join(lines) + rnd.choice(["", "\n"])).encode("latin-1"))
    return out


@unittest.skipUnless(checker(), "tools/wdb_profile_check not built (set WDB_PROFILE_CHECK)")
class AgreementTests(unittest.TestCase):
    """The C++ parser (the layer's) and this mirror print the same canonical dump and exit status for every input."""

    def run_cpp(self, path):
        r = subprocess.run([checker(), path], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
        return r.returncode, r.stdout

    def expect_same(self, data, tmpdir, name):
        path = os.path.join(tmpdir, name)
        with open(path, "wb") as f:
            f.write(data)
        rc, out = self.run_cpp(path)
        p = P.parse_profile(data)
        self.assertEqual(out.decode("latin-1"), P.dump_profile(p), name)
        self.assertEqual(rc, 2 if p.fatal else 1 if p.errors else 0, name)

    def test_fixtures(self):
        with tempfile.TemporaryDirectory() as t:
            for name in sorted(os.listdir(FIX)):
                self.expect_same(fixture(name), t, name)

    def test_generated(self):
        with tempfile.TemporaryDirectory() as t:
            self.expect_same(b"version 1\n" + b"#" * (P.MAX_BYTES - 10), t, "max.prof")
            self.expect_same(b"version 1\n" + b"#" * (P.MAX_BYTES - 9), t, "toobig.prof")
            many = "version 1\n" + "".join("image ord=%d policy=transfer\n" % i for i in range(P.MAX_RULES + 1))
            self.expect_same(many.encode(), t, "many.prof")
            self.expect_same(b"version 1\nimage name=\xe9t\xe9 policy=transfer\n", t, "latin.prof")
            for i, data in enumerate(fuzz_profiles(400)):
                self.expect_same(data, t, "fuzz%03d.prof" % i)

    def test_glob(self):
        pats = ["*", "", "a*b*c", "?b", "[abc]x", "[!abc]x", "[a-z]1", "[]]", "[!]]", "[a-]", "[^a]", "x[", "a\\b", "**a**",
                "[z-a]", "[a-c-e]", "TAA_*[0-9]", "*:R8_UNORM:*"]
        strs = ["", "a", "ab", "aXXbYYc", "bx", "dx", "q1", "Q1", "]", "-", "^", "x[", "a\\b", "TAA_7", "2d:R8_UNORM:4x4", "b", "d"]
        for p in pats:
            for s in strs:
                r = subprocess.run([checker(), "--glob", p, s], stdout=subprocess.PIPE, check=True)
                self.assertEqual(r.stdout.strip() == b"1", P.glob_match(p, s), (p, s))


if __name__ == "__main__":
    unittest.main()
