import os
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "packaging"))
import next_version as N  # noqa: E402


class NextVersion(unittest.TestCase):
    def test_patch_by_default(self):
        self.assertEqual(N.next_tag(["v0.3.0", "v0.3.1"], [""], (0, 2, 0)), "v0.3.2")

    def test_minor_and_major_labels(self):
        self.assertEqual(N.next_tag(["v0.3.4"], ["docs", "Minor"], (0, 2, 0)), "v0.4.0")
        self.assertEqual(N.next_tag(["v0.3.4"], ["minor", "major"], (0, 2, 0)), "v1.0.0")

    def test_newest_by_number_not_by_text(self):
        self.assertEqual(N.next_tag(["v0.9.0", "v0.10.0", "v0.2.9"], [], (0, 0, 0)), "v0.10.1")

    def test_other_tags_are_ignored(self):
        self.assertEqual(N.next_tag(["fg-kit-1", "v1.2", "before-merge", "v0.3.0-rc1"], ["minor"], (0, 2, 0)), "v0.3.0")

    def test_master_pointer_is_no_version(self):
        self.assertEqual(N.next_tag(["v0.3.1", "v69.420"], [], (0, 2, 0)), "v0.3.2")

    def test_pkgbuild_is_the_start(self):
        self.assertEqual(N.pkgbuild_version(), (0, 2, 0))

    def test_command_line(self):
        out = subprocess.run([sys.executable, os.path.join(N.ROOT, "packaging", "next_version.py"), "--tags", "v1.2.3",
                              "--labels", "minor"], capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out, "v1.3.0")


if __name__ == "__main__":
    unittest.main()
