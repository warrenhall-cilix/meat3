"""Self-update, driven by the daemon: check GitHub for new commits, then pull + reinstall.

The daemon (root) keeps its own clone in /var/lib/meat3/src, so nothing depends on the folder meat3 was
installed from. The installer records in /opt/meat3: UPDATE_URL and UPDATE_BRANCH (what to clone), COMMIT
(what is installed) and OWNER (who installed it).

* check: makes the clone when it is missing, else fetches, then counts and lists the commits between what is
  installed and the newest release (the highest vX.Y.Z tag; unreleased commits on the branch are not offered). Runs in a thread; status() is instant.
* start: launches /opt/meat3/update.sh (the root-owned copy the installer made) in its own transient
  systemd unit, because the installer restarts meat3d and would otherwise kill its own parent.

A checkout meat3 cannot clone by itself (its remote is a local path, its branch has no upstream) is recorded in
SOURCE instead and used in place: git then runs as the checkout's owner so .git never gets root-owned files.

Only the user who installed meat3 (or the checkout's owner, or root) may start an update: it runs an installer
as root, which they could already do with sudo; other members of the meat3 group can't.
"""
from __future__ import annotations

import os
import pwd
import re
import shutil
import subprocess
import threading
import time
from typing import Callable, Optional

PREFIX = "/opt/meat3"
COPY = "/var/lib/meat3/src"          # packaging/update.sh and install.sh --uninstall name it too
LOG = "/run/meat3/update.log"
UNIT = "meat3-update"


def _run(cmd: list[str], timeout: float = 60) -> tuple[int, str]:
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, (p.stdout + p.stderr).strip()
    except (OSError, subprocess.SubprocessError) as e:
        return 1, str(e)


class Updater:
    def __init__(self, prefix: str = PREFIX, run: Callable = _run, log_path: str = LOG, copy: str = COPY):
        self.prefix, self.run, self.log_path, self.copy = prefix, run, log_path, copy
        self.lock = threading.Lock()
        self.checking = False
        self.state: dict = {"checked": 0.0, "behind": None, "commits": [], "error": "", "releases": [],
                            "current_release": ""}

    # ------------------------------------------------------------------ source checkout
    def _read(self, name: str) -> str:
        try:
            with open(os.path.join(self.prefix, name)) as f:
                return f.read().strip()
        except OSError:
            return ""

    def source(self) -> tuple[Optional[str], Optional[str], str]:
        """(path of the clone or checkout, name of the user who may update, error)."""
        if self._read("UPDATE_URL"):
            return self.copy, self._read("OWNER") or "root", ""
        src = self._read("SOURCE")
        if not src:
            return None, None, "this install does not record where its updates come from (a package is updated by the package manager)"
        if not os.path.isdir(os.path.join(src, ".git")):
            return None, None, (f"the folder meat3 was installed from is gone ({src}); run packaging/install.sh "
                                "once from a new clone")
        try:
            owner = pwd.getpwuid(os.stat(src).st_uid).pw_name
        except (OSError, KeyError) as e:
            return None, None, str(e)
        return src, owner, ""

    def _git(self, src: str, owner: str, *args: str, timeout: float = 60) -> tuple[int, str]:
        cmd = ["git", "-C", src, *args]
        if src == self.copy:
            cmd = ["env", "GIT_TERMINAL_PROMPT=0"] + cmd
        elif os.geteuid() == 0 and owner != "root":
            cmd = ["runuser", "-u", owner, "--"] + cmd
        return self.run(cmd, timeout=timeout)

    def may_start(self, uid: int) -> bool:
        if uid == 0:
            return True
        src, owner, _ = self.source()
        try:
            return owner is not None and pwd.getpwuid(uid).pw_name == owner
        except KeyError:
            return False

    @staticmethod
    def newest_release(tags: str) -> str:
        """The highest vX.Y.Z of git tag output, compared as numbers; "" when there is none."""
        found = [(tuple(int(x) for x in m.groups()), t) for t in tags.split()
                 if (m := re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)", t))]
        return max(found)[1] if found else ""

    def _fetch(self, src: str, owner: str) -> tuple[str, str, str]:
        """Bring the clone or checkout up to date: (installed commit or "", what to update to, error). For meat3's own
        clone that is the newest release; "" when none is published yet."""
        if src != self.copy:
            rc, out = self._git(src, owner, "fetch", "--quiet")
            return "HEAD", "@{u}", self._git_error("fetch", out) if rc else ""
        url, branch = self._read("UPDATE_URL"), self._read("UPDATE_BRANCH") or "master"
        if os.path.isdir(os.path.join(src, ".git")):
            self._git(src, owner, "remote", "set-url", "origin", url)
            rc, out = self._git(src, owner, "fetch", "--quiet", "--tags", "--force", "origin",
                                f"+refs/heads/{branch}:refs/remotes/origin/{branch}")
            what = "fetch"
        else:
            shutil.rmtree(src, ignore_errors=True)
            os.makedirs(os.path.dirname(src), exist_ok=True)
            rc, out = self.run(["env", "GIT_TERMINAL_PROMPT=0", "git", "clone", "--quiet", "--branch", branch, url, src],
                               timeout=600)
            what = "clone"
            if rc:
                shutil.rmtree(src, ignore_errors=True)        # a half-made clone must not look like a good one
        if rc:
            return "", "", self._git_error(what, out)
        rc, tags = self._git(src, owner, "tag", "-l", "v*")
        up = self.newest_release(tags if rc == 0 else "")
        commit = self._read("COMMIT")
        if commit and self._git(src, owner, "cat-file", "-e", commit + "^{commit}")[0]:
            commit = ""
        return commit, up, ""

    @staticmethod
    def _git_error(what: str, out: str) -> str:
        return f"git {what} failed" + (": " + out.splitlines()[-1] if out else "")

    # ------------------------------------------------------------------ check
    def check(self, wait: bool = False) -> None:
        with self.lock:
            if self.checking:
                return
            self.checking = True
        t = threading.Thread(target=self._check, daemon=True)
        t.start()
        if wait:
            t.join()

    def _check(self) -> None:
        st = {"checked": time.time(), "behind": None, "commits": [], "error": "", "releases": [], "current_release": ""}
        try:
            src, owner, err = self.source()
            if err:
                st["error"] = err
                return
            base, up, st["error"] = self._fetch(src, owner)
            if st["error"]:
                return
            if not up:                # no release published yet: nothing to offer
                st["behind"] = 0
                return
            if not base:              # a build that was never published: there is nothing to count from
                rc, out = self._git(src, owner, "log", "-1", "--format=%h %s", up)
                st["behind"] = 1
                st["commits"] = [out, "(the installed build is not on GitHub; updating replaces it with this version)"]
                return
            rc, out = self._git(src, owner, "log", "--format=%h %s", f"{base}..{up}")
            if rc:
                st["error"] = "no upstream branch: " + out
                return
            commits = [ln for ln in out.splitlines() if ln.strip()]
            st["behind"], st["commits"] = len(commits), commits[:30]
            # release tags on the upstream side of HEAD: the dialog leads with "release vX.Y.Z available"
            rc, tags = self._git(src, owner, "tag", "--merged", up, "--no-merged", base, "--list", "v*.*.*",
                                 "--sort=-v:refname")
            st["releases"] = [t.strip() for t in tags.splitlines() if t.strip()] if rc == 0 else []
            rc, cur = self._git(src, owner, "describe", "--tags", "--abbrev=0", "--match", "v*.*.*", base)
            st["current_release"] = cur.strip() if rc == 0 else ""
        finally:
            with self.lock:
                self.state, self.checking = st, False

    # ------------------------------------------------------------------ update
    def running(self) -> bool:
        rc, out = self.run(["systemctl", "is-active", UNIT], timeout=5)
        return out.strip() in ("active", "activating")

    def start(self) -> tuple[bool, str]:
        src, owner, err = self.source()
        if err:
            return False, err
        script = os.path.join(self.prefix, "update.sh")
        if not os.path.isfile(script):
            return False, f"{script} missing (re-run packaging/install.sh once by hand)"
        if self.running():
            return False, "an update is already running"
        self.run(["systemctl", "reset-failed", UNIT], timeout=5)
        try:
            os.makedirs(os.path.dirname(self.log_path), exist_ok=True)
            # not world-readable: the installer's output is nobody else's business (/run/meat3 is 0755)
            fd = os.open(self.log_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o640)
            os.fchmod(fd, 0o640)
            try:
                import grp
                os.fchown(fd, -1, grp.getgrnam("meat3").gr_gid)
            except (KeyError, PermissionError):
                pass
            os.close(fd)
        except OSError:
            pass
        rc, out = self.run(["systemd-run", f"--unit={UNIT}", "--collect", "--service-type=exec",
                            f"--setenv=SUDO_USER={owner}", f"--property=StandardOutput=append:{self.log_path}",
                            f"--property=StandardError=append:{self.log_path}",
                            "/bin/bash", script, src], timeout=15)
        if rc:
            return False, "systemd-run failed: " + out
        return True, "update started; meat3d restarts when it finishes"

    def log_tail(self, n: int = 40) -> list[str]:
        try:
            with open(self.log_path, errors="replace") as f:
                return f.read().splitlines()[-n:]
        except OSError:
            return []

    def status(self) -> dict:
        with self.lock:
            st = dict(self.state, checking=self.checking)
        st["installed"] = self._read("VERSION") or "unknown"
        st["running"] = self.running()
        st["log"] = self.log_tail()
        return st
