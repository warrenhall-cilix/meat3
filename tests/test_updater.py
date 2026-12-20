import os
import shutil
import tempfile
import unittest
from unittest import mock

from meat3.core import updater as U


class FakeRun:
    def __init__(self, log="", fetch_rc=0, active="inactive", sysrun_rc=0):
        self.calls = []
        self.log, self.fetch_rc, self.active, self.sysrun_rc = log, fetch_rc, active, sysrun_rc

    def __call__(self, cmd, timeout=60):
        self.calls.append(cmd)
        if "fetch" in cmd:
            return self.fetch_rc, "fatal: unable to access github" if self.fetch_rc else ""
        if "log" in cmd:
            return 0, self.log
        if cmd[:2] == ["systemctl", "is-active"]:
            return (0 if self.active == "active" else 3), self.active
        if cmd[0] == "systemd-run":
            return self.sysrun_rc, "" if not self.sysrun_rc else "Failed to start transient service unit"
        return 0, ""


class TestUpdater(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="meat3-upd-")
        self.prefix = os.path.join(self.tmp, "opt")
        self.src = os.path.join(self.tmp, "meat3")
        os.makedirs(self.prefix)
        os.makedirs(os.path.join(self.src, ".git"))
        with open(os.path.join(self.prefix, "VERSION"), "w") as f:
            f.write("e9a4e03\n")
        with open(os.path.join(self.prefix, "SOURCE"), "w") as f:
            f.write(self.src + "\n")
        with open(os.path.join(self.prefix, "update.sh"), "w") as f:
            f.write("#!/bin/bash\n")
        self.log = os.path.join(self.tmp, "update.log")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def up(self, run):
        return U.Updater(prefix=self.prefix, run=run, log_path=self.log)

    def test_check_lists_new_commits(self):
        run = FakeRun(log="1c2d61d unwrap GFX current\n7fca1d8 VRM unreachable\n")
        owner = None
        if os.geteuid() == 0:
            # as root the temporary checkout would be root's own, and git rightly runs as root: give it to an
            # ordinary user so the runuser path is what is tested (found running the tests as root on Linux)
            import pwd
            try:
                nobody = pwd.getpwnam("nobody")
            except KeyError:
                self.skipTest("no user nobody to own the checkout")
            os.chown(self.src, nobody.pw_uid, nobody.pw_gid)
            owner = "nobody"
        u = self.up(run)
        u.check(wait=True)
        st = u.status()
        self.assertEqual((st["installed"], st["behind"], st["error"], st["checking"]), ("e9a4e03", 2, "", False))
        self.assertEqual(st["commits"][0], "1c2d61d unwrap GFX current")
        fetch = next(c for c in run.calls if "fetch" in c)
        self.assertIn(self.src, fetch)
        if owner is not None:                       # git runs as the checkout's owner, never as root
            self.assertEqual(fetch[:4], ["runuser", "-u", owner, "--"])

    def test_up_to_date_and_fetch_error(self):
        u = self.up(FakeRun(log=""))
        u.check(wait=True)
        self.assertEqual(u.status()["behind"], 0)
        u = self.up(FakeRun(fetch_rc=1))
        u.check(wait=True)
        st = u.status()
        self.assertIsNone(st["behind"])
        self.assertIn("git fetch failed", st["error"])

    def test_not_a_git_install(self):
        os.remove(os.path.join(self.prefix, "SOURCE"))
        u = self.up(FakeRun())
        u.check(wait=True)
        self.assertIn("does not record where", u.status()["error"])
        self.assertFalse(u.start()[0])

    def test_start_runs_in_own_unit(self):
        run = FakeRun()
        ok, msg = self.up(run).start()
        self.assertTrue(ok, msg)
        sr = next(c for c in run.calls if c[0] == "systemd-run")
        self.assertIn(f"--unit={U.UNIT}", sr)
        self.assertEqual(sr[-3:], ["/bin/bash", os.path.join(self.prefix, "update.sh"), self.src])
        self.assertTrue(any(a.startswith("--setenv=SUDO_USER=") for a in sr))

    def test_start_refused_while_running_or_on_failure(self):
        self.assertEqual(self.up(FakeRun(active="active")).start(), (False, "an update is already running"))
        ok, msg = self.up(FakeRun(sysrun_rc=1)).start()
        self.assertFalse(ok)
        self.assertIn("systemd-run failed", msg)

    def test_only_owner_may_start(self):
        u = self.up(FakeRun())
        me = os.stat(self.src).st_uid
        self.assertTrue(u.may_start(me))
        self.assertTrue(u.may_start(0))
        with mock.patch.object(U.pwd, "getpwuid", side_effect=lambda uid: mock.Mock(pw_name="owner" if uid == me else "other")):
            self.assertFalse(u.may_start(me + 1))

    def test_log_tail(self):
        with open(self.log, "w") as f:
            f.write("\n".join(f"line {i}" for i in range(100)))
        self.assertEqual(self.up(FakeRun()).log_tail(3), ["line 97", "line 98", "line 99"])

    # ---- meat3's own clone: nothing depends on the folder it was installed from
    def managed(self, commit="", run=U._run):
        """A published repository with two commits, and an install that records its URL; returns (updater, commits)."""
        import subprocess
        repo = os.path.join(self.tmp, "published")
        env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@x", GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@x")
        def git(*a):
            return subprocess.run(["git", "-C", repo, *a], check=True, capture_output=True, text=True, env=env).stdout.strip()
        os.makedirs(repo)
        git("init", "-q", "-b", "master")
        ids = []
        for n in ("one", "two"):
            git("commit", "-q", "--allow-empty", "-m", n)
            ids.append(git("rev-parse", "HEAD"))
        git("tag", "v0.3.0")                                      # "two" is the newest release
        os.remove(os.path.join(self.prefix, "SOURCE"))
        shutil.rmtree(self.src)                                   # the folder it was installed from is gone
        for name, text in (("UPDATE_URL", repo), ("UPDATE_BRANCH", "master"), ("OWNER", "alice"),
                           ("COMMIT", commit or ids[0])):
            with open(os.path.join(self.prefix, name), "w") as f:
                f.write(text + "\n")
        return U.Updater(prefix=self.prefix, run=run, log_path=self.log, copy=os.path.join(self.tmp, "var", "src")), ids, git

    def test_own_clone_is_made_and_followed(self):
        u, ids, git = self.managed()
        u.check(wait=True)
        st = u.status()
        self.assertEqual((st["error"], st["behind"], [c.split(" ", 1)[1] for c in st["commits"]]), ("", 1, ["two"]))
        git("commit", "-q", "--allow-empty", "-m", "three")       # not released: not offered
        u.check(wait=True)
        self.assertEqual(u.status()["behind"], 1)
        git("tag", "v0.10.0")                                     # released, and newer than v0.3.0 by number
        u.check(wait=True)
        self.assertEqual((u.status()["behind"], u.status()["releases"]), (2, ["v0.10.0", "v0.3.0"]))  # newest first
        with open(os.path.join(self.prefix, "COMMIT"), "w") as f:
            f.write(git("rev-parse", "HEAD"))
        u.check(wait=True)
        self.assertEqual((u.status()["behind"], u.status()["error"]), (0, ""))

    def test_own_clone_without_any_release(self):
        u, _, git = self.managed()
        git("tag", "-d", "v0.3.0")
        u.check(wait=True)
        self.assertEqual((u.status()["error"], u.status()["behind"]), ("", 0))

    def test_newest_release_by_number(self):
        self.assertEqual(U.Updater.newest_release("v0.9.0 v0.10.0 fg-kit-1 v1.0 v0.2.9 v0.11.0-rc1"), "v0.10.0")
        self.assertEqual(U.Updater.newest_release("fg-kit-1"), "")
        self.assertEqual(U.Updater.newest_release("v0.3.1 v69.420"), "v0.3.1")      # the master pointer is no version

    def test_own_clone_unpublished_build(self):
        u, _, _ = self.managed(commit="0" * 40)
        u.check(wait=True)
        st = u.status()
        self.assertEqual((st["error"], st["behind"]), ("", 1))
        self.assertIn("not on GitHub", st["commits"][1])

    def test_own_clone_failure_leaves_nothing_behind(self):
        u, _, _ = self.managed()
        with open(os.path.join(self.prefix, "UPDATE_URL"), "w") as f:
            f.write(os.path.join(self.tmp, "nowhere"))
        u.check(wait=True)
        self.assertIn("git clone failed", u.status()["error"])
        self.assertFalse(os.path.exists(u.copy))

    def test_own_clone_start_and_who_may(self):
        run = FakeRun()
        u, _, _ = self.managed(run=run)
        self.assertTrue(u.start()[0])
        sr = next(c for c in run.calls if c[0] == "systemd-run")
        self.assertEqual(sr[-1], u.copy)
        self.assertIn("--setenv=SUDO_USER=alice", sr)
        with mock.patch.object(U.pwd, "getpwuid", side_effect=lambda uid: mock.Mock(pw_name={7: "alice"}.get(uid, "bob"))):
            self.assertTrue(u.may_start(7))
            self.assertFalse(u.may_start(8))
            self.assertTrue(u.may_start(0))


if __name__ == "__main__":
    unittest.main()
