"""packaging/update.sh: a checkout whose branch has no upstream (fetched from a bundle) is told what to do, and nothing changes."""
from __future__ import annotations

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "packaging" / "update.sh"
GIT_ENV = {"GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@x", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@x"}


def git(cwd, *args):
    return subprocess.run(["git", "-C", str(cwd), *args], check=True, capture_output=True, text=True, env={**os.environ, **GIT_ENV}).stdout.strip()


@unittest.skipUnless(shutil.which("bash") and shutil.which("git"), "needs bash and git")
class UpdateWithoutUpstreamTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="meat3-upd-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.origin = self.tmp / "origin"
        self.origin.mkdir()
        git(self.origin, "init", "-q", "-b", "master")
        (self.origin / "f").write_text("1\n")
        git(self.origin, "add", "f")
        git(self.origin, "commit", "-q", "-m", "one")
        self.src = self.tmp / "src"
        subprocess.run(["git", "clone", "-q", str(self.origin), str(self.src)], check=True)
        pk = self.src / "packaging"
        pk.mkdir()
        inst = pk / "install.sh"
        inst.write_text(f'#!/bin/bash\necho "$@" > "{self.tmp}/installed"\n')
        inst.chmod(inst.stat().st_mode | stat.S_IXUSR)
        shim = self.tmp / "bin"                              # update.sh uses GNU stat -c %U
        shim.mkdir()
        (shim / "stat").write_text('#!/bin/sh\nid -un\n')
        (shim / "stat").chmod(0o755)
        self.path = f"{shim}:{os.environ['PATH']}"

    def update(self):
        return subprocess.run(["bash", str(SCRIPT), str(self.src)], capture_output=True, text=True,
                              env={**os.environ, **GIT_ENV, "PATH": self.path})

    def test_branch_from_a_bundle_has_no_upstream(self):
        git(self.src, "checkout", "-q", "-b", "baconator-switch")
        head = git(self.src, "rev-parse", "HEAD")
        r = self.update()
        out = r.stdout + r.stderr
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("has no upstream", out)
        self.assertIn("fetch a new bundle", out)
        self.assertIn("install.sh", out)
        self.assertNotIn("There is no tracking information", out)
        self.assertEqual(git(self.src, "rev-parse", "HEAD"), head)
        self.assertFalse((self.tmp / "installed").exists())

    def test_detached_head_is_told_the_same(self):
        git(self.src, "checkout", "-q", "--detach")
        r = self.update()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("detached HEAD", r.stdout)
        self.assertFalse((self.tmp / "installed").exists())

    def test_a_branch_with_an_upstream_still_pulls_and_installs(self):
        (self.origin / "f").write_text("2\n")
        git(self.origin, "commit", "-q", "-am", "two")
        r = self.update()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue((self.tmp / "installed").exists())
        self.assertEqual(git(self.src, "rev-parse", "HEAD"), git(self.origin, "rev-parse", "HEAD"))


if __name__ == "__main__":
    unittest.main()
