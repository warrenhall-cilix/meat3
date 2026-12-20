import os
import tempfile
import unittest
from unittest import mock

from meat3.core import kwinrule as k

# The test machine's file before and after the rule was added by hand on 2026-12-14 (read back 2026-12-19).
BEFORE = """[$Version]
update_info=kwinrules.upd:replace-placement-string-to-enum,kwinrules.upd:use-virtual-desktop-ids

[1]
Description=test
position=4479,1410
positionrule=3
size=2560,30
sizerule=3
types=289
wmclassmatch=1

[General]
Order=1
"""
AFTER = BEFORE.replace("Order=1\n", "Order=1,wdbfgh\n") + """
[wdbfgh]
Description=meat3 frame generation window above fullscreen games
layer=overlay
layerrule=2
wmclass=^(fghelper|twviewer)
wmclassmatch=3
"""


class TextTest(unittest.TestCase):
    def test_matches_the_hand_made_file(self):
        self.assertEqual(k.with_rule(BEFORE), AFTER)

    def test_round_trip_is_byte_exact(self):
        self.assertEqual(k.without_rule(k.with_rule(BEFORE)), BEFORE)

    def test_idempotent(self):
        self.assertEqual(k.with_rule(AFTER), AFTER)
        self.assertEqual(k.without_rule(BEFORE), BEFORE)

    def test_installed(self):
        self.assertTrue(k.installed(AFTER))
        self.assertFalse(k.installed(BEFORE))
        self.assertFalse(k.installed(AFTER.replace("Order=1,wdbfgh", "Order=1")))   # group there but not active

    def test_empty_and_missing_general(self):
        t = k.with_rule("")
        self.assertTrue(k.installed(t))
        self.assertIn("[General]\nOrder=wdbfgh\n", t)
        t = k.with_rule("[7]\nDescription=x\n")
        self.assertTrue(k.installed(t))
        self.assertTrue(t.startswith("[7]\nDescription=x\n"))

    def test_other_rule_kept_and_order_kept(self):
        src = "[General]\nOrder=b,a\n\n[a]\nDescription=A\n\n[b]\nDescription=B\n"
        t = k.with_rule(src)
        self.assertIn("Order=b,a,wdbfgh\n", t)
        self.assertIn("[a]\nDescription=A\n", t)
        self.assertIn("[b]\nDescription=B\n", t)
        self.assertEqual(k.without_rule(t), src)

    def test_stale_group_is_rewritten(self):
        t = k.with_rule(AFTER.replace("layerrule=2", "layerrule=3"))
        self.assertEqual(t.count("[wdbfgh]"), 1)
        self.assertIn("layerrule=2", t)
        self.assertNotIn("layerrule=3", t)

    def test_old_layout_refused(self):
        for fn in (k.with_rule, k.without_rule):
            with self.assertRaises(ValueError):
                fn("[General]\ncount=1\nrules=1\n\n[1]\nDescription=test\n")

    def test_no_final_newline(self):
        t = k.with_rule(BEFORE.rstrip("\n"))
        self.assertTrue(k.installed(t))
        self.assertIn("Order=1,wdbfgh\n", t)


class FileTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.p = os.path.join(self.tmp.name, "kwinrulesrc")
        for pt in (mock.patch.dict(os.environ, {"MEAT3_FG_KWINRULES": self.p}),
                   mock.patch.object(k, "reconfigure", mock.Mock(return_value=True))):
            pt.start()
            self.addCleanup(pt.stop)

    def read(self, p=None):
        with open(p or self.p, newline="") as f:
            return f.read()

    def test_install_backup_remove(self):
        with open(self.p, "w", newline="") as f:
            f.write(BEFORE)
        os.chmod(self.p, 0o600)
        self.assertEqual(k.status(), "absent")
        self.assertEqual(k.install(), "changed")
        self.assertEqual(self.read(), AFTER)
        self.assertEqual(self.read(self.p + k.BACKUP_SUFFIX), BEFORE)
        self.assertEqual(os.stat(self.p).st_mode & 0o777, 0o600)
        self.assertEqual(k.status(), "installed")
        self.assertEqual(k.install(), "")                 # nothing to do: no rewrite, no reconfigure
        self.assertEqual(k.reconfigure.call_count, 1)
        self.assertEqual(k.remove(), "changed")
        self.assertEqual(self.read(), BEFORE)
        self.assertEqual(k.remove(), "")

    def test_backup_never_overwritten(self):
        with open(self.p, "w") as f:
            f.write(BEFORE)
        with open(self.p + k.BACKUP_SUFFIX, "w") as f:
            f.write("the user's first file")
        k.install()
        self.assertEqual(self.read(self.p + k.BACKUP_SUFFIX), "the user's first file")

    def test_missing_file(self):
        self.assertEqual(k.install(), "changed")
        self.assertTrue(k.installed(self.read()))
        self.assertFalse(os.path.exists(self.p + k.BACKUP_SUFFIX))

    def test_old_layout_leaves_file_alone(self):
        old = "[General]\ncount=1\nrules=1\n\n[1]\nDescription=test\n"
        with open(self.p, "w") as f:
            f.write(old)
        with self.assertRaises(ValueError):
            k.install()
        self.assertEqual(self.read(), old)
        self.assertEqual(os.listdir(self.tmp.name), ["kwinrulesrc"])


if __name__ == "__main__":
    unittest.main()
