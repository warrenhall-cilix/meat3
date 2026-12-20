"""End-to-end test of meat3's Wendy's Double Baconator side on real Linux: the real meat3d as root, the real layer
under lavapipe, real games started by non-root users, all checked through the daemon's socket and meat3-baconator.

Runs as root inside the container that tests/e2e/baconator_docker.sh starts, never on a workstation: it adds users and
a group, installs meat3 under /opt/meat3 and the layer system-wide, and writes /etc/meat3 and /tmp/meat3. Stdlib only.

    python3 tests/e2e/baconator_e2e.py --src /src --build /src/wdb/build-e2e --out <log dir> [--skip-unit]

Every check prints one row (PASS / FAIL / SKIP) and the summary table at the end; the exit status is 1 when any check
failed. The logs (daemon output, games' stdout, the layers' logs, every status reply) land in --out.
"""
from __future__ import annotations

import argparse
import ctypes
import glob
import grp
import json
import os
import pwd
import re
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import threading
import time
from typing import Any, Callable, Optional

PREFIX = "/opt/meat3"
SOCK = "/run/meat3/meat3.sock"
CONF_DIR = "/tmp/meat3"
CONF = CONF_DIR + "/wdb.conf"
LIB = "/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so"
MANIFEST = "/etc/vulkan/implicit_layer.d/VkLayer_wdb_afr.json"
CONFIG_JSON = "/etc/meat3/config.json"
SECRET_DIR = "/var/lib/wdb-e2e"
DISPLAY = ":99"
PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
# lavapipe's only host-visible memory type is HOST_CACHED; B executing needs this test token (wdb/docs/AFR.md
# section 11.1). meat3 refuses WDB_TEST_* in `extra`, so it comes from the game's own environment, which the layer
# merges with WDB_CONFIG knob by knob (the environment wins).
LAVAPIPE_ENV = ["WDB_TEST_MEM=shadow_cached"]
GAME_FRAMES = 50_000_000              # far more than the test needs: the e2e ends the games itself
SENSOR_IDS = ("baconator.games", "baconator.afr", "baconator.fps_a", "baconator.fps_b", "baconator.handover_p50",
              "baconator.handover_p99", "baconator.handover_fail", "baconator.skipped_pct", "baconator.b_degraded")

# Stage 2b rows: every one exists while a game runs and has no value once none does. The first group comes from lines
# every afr run writes (AFR_STATS' appended fields, AFR_PACE under exec=owner); the second from lines that only a
# layer with the feature wired in writes, so check_stage2b asks the game's own log whether the line is in it (a
# formatter in the library says nothing: it may not be called yet).
STAGE2B_SENSORS = ("baconator.transport", "baconator.depth", "baconator.queued", "baconator.pace_hold",
                   "baconator.pace_uneven", "baconator.handover_mb_frame", "baconator.handover_mb_s",
                   "baconator.both_pct")
STAGE2B_LINES = {                     # line text in the game's log -> (game fields, sensors) that line fills
    # wave 3: written by the layers that have the feature (the AFR_GATE site and the GPU choice at least by the one of
    # 2026-11-18); a layer without them leaves the fields None
    "AFR_GATE why=": (("gate_site",), ("baconator.gate_site",)),
    "AFR_DEP_SYNC_TOTAL ": (("sync_mb_frame", "sync_ms_frame"), ("baconator.sync_mb_frame", "baconator.sync_ms_frame")),
    "MIRROR_GPU_SELECT ": (("gpu_a_index", "gpu_a_name"), ("baconator.gpu_a",)),
    "AFR_LAT why=": (("age_p50_ms", "age_p99_ms"), ("baconator.lat_age_p50", "baconator.lat_age_p99")),
    "AFR_RESULTS why=": (("both_top", "both_top_pct"), ("baconator.both_top_pct",)),
    "AFR_DEP_TOTAL ": (("dep_mb_frame",), ("baconator.dep_mb_frame",)),
}
STAGE2B_ALL = STAGE2B_SENSORS + tuple(i for _f, ids in STAGE2B_LINES.values() for i in ids) + (
    "baconator.lat_render", "baconator.lat_queue", "baconator.lat_xfer", "baconator.lat_hold", "baconator.lat_other",
    "baconator.gate_delayed", "baconator.img_uneven")

rows: list = []                       # (id, result, title, detail)
procs: list = []                      # every Popen this script started, ended at exit
OUT = "/tmp/wdb-e2e"


def log(msg: str) -> None:
    print(msg, flush=True)


def record(cid: str, ok: Optional[bool], title: str, detail: str = "") -> bool:
    res = "SKIP" if ok is None else ("PASS" if ok else "FAIL")
    rows.append((cid, res, title, detail))
    log(f"{res}: {cid} {title}{(' - ' + detail) if detail else ''}")
    return bool(ok)


def sh(argv: list, check: bool = True, **kw) -> subprocess.CompletedProcess:
    r = subprocess.run(argv, capture_output=True, text=True, **kw)
    if check and r.returncode != 0:
        raise RuntimeError(f"{argv!r} exited {r.returncode}: {r.stderr.strip()[:400]}")
    return r


def wait_for(fn: Callable[[], Any], timeout: float, interval: float = 0.5) -> Any:
    """fn() until it returns something true or the time is up; returns the last value."""
    end = time.monotonic() + timeout
    while True:
        v = fn()
        if v or time.monotonic() >= end:
            return v
        time.sleep(interval)


# ----------------------------------------------------------------------------- users and processes
def user_cmd(user: str, argv: list, env: Optional[list] = None, groups: Optional[str] = None) -> list:
    """argv run as `user` with a clean environment (what a login shell would give, plus env)."""
    cred = ["setpriv", "--reuid", user, "--regid", user]
    cred += ["--groups", groups] if groups is not None else ["--init-groups"]
    home = pwd.getpwnam(user).pw_dir
    base = ["env", "-i", f"PATH={PATH}", f"HOME={home}", f"USER={user}", f"LOGNAME={user}", "LANG=C.UTF-8",
            "PYTHONDONTWRITEBYTECODE=1"]
    return cred + base + list(env or []) + argv


def run_as(user: str, argv: list, env: Optional[list] = None, groups: Optional[str] = None,
           timeout: float = 60) -> subprocess.CompletedProcess:
    return subprocess.run(user_cmd(user, argv, env, groups), capture_output=True, text=True, timeout=timeout)


def spawn(name: str, argv: list, filter_expect: bool = False) -> subprocess.Popen:
    """A long-running process; its output goes to <out>/<name>.out (AFR_EXPECT lines, one per frame, dropped)."""
    path = os.path.join(OUT, f"{name}.out")
    if not filter_expect:
        f = open(path, "wb")
        p = subprocess.Popen(argv, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        f.close()
    else:
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)

        def pump() -> None:
            with open(path, "wb") as f:
                for line in p.stdout:
                    if not line.startswith(b"AFR_EXPECT "):
                        f.write(line)
                        f.flush()
        threading.Thread(target=pump, daemon=True).start()
    procs.append(p)
    return p


def stop(p: subprocess.Popen, sig: int = signal.SIGTERM, timeout: float = 10) -> Optional[int]:
    if p.poll() is None:
        try:
            p.send_signal(sig)
            p.wait(timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(10)
        except ProcessLookupError:
            pass
    return p.returncode


# ----------------------------------------------------------------------------- the daemon
def call(req: dict, timeout: float = 10) -> dict:
    """One request on the socket, as root."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(SOCK)
        f = s.makefile("rw")
        f.write(json.dumps(req) + "\n")
        f.flush()
        return json.loads(f.readline())
    finally:
        s.close()


CLIENT = ("import json,socket,sys\n"
          "s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);s.settimeout(10)\n"
          "s.connect(sys.argv[1]);f=s.makefile('rw');f.write(sys.argv[2]+'\\n');f.flush();print(f.readline().strip())\n")


def call_as(user: str, req: dict, groups: Optional[str] = None) -> tuple:
    """(exit status, reply or None, stderr) of one request sent by `user`."""
    r = run_as(user, ["python3", "-c", CLIENT, SOCK, json.dumps(req)], groups=groups)
    try:
        reply = json.loads(r.stdout) if r.returncode == 0 else None
    except ValueError:
        reply = None
    return r.returncode, reply, r.stderr.strip()


status_n = 0


def status(user: str = "gamer") -> Optional[dict]:
    """`meat3-baconator status --json` as `user` (the reply is kept in <out>/status/)."""
    global status_n
    r = run_as(user, ["meat3-baconator", "status", "--json"])
    status_n += 1
    os.makedirs(os.path.join(OUT, "status"), exist_ok=True)
    with open(os.path.join(OUT, "status", f"{status_n:03d}-{user}.json"), "w") as f:
        f.write(r.stdout + (("\n# stderr: " + r.stderr) if r.stderr else ""))
    if r.returncode != 0:
        return None
    try:
        return json.loads(r.stdout)
    except ValueError:
        return None


def games(user: str = "gamer") -> list:
    st = status(user)
    return list(st.get("games") or []) if st else []


def game(pid: int, user: str = "gamer") -> Optional[dict]:
    return next((g for g in games(user) if g.get("pid") == pid), None)


def sensors() -> dict:
    snap = call({"cmd": "snapshot"})
    return {s["id"]: s for s in snap.get("sensors", []) if str(s.get("id", "")).startswith("baconator.")}


def daemon_fd_links(pid: int) -> list:
    out = []
    try:
        for n in os.listdir(f"/proc/{pid}/fd"):
            try:
                out.append(os.readlink(f"/proc/{pid}/fd/{n}"))
            except OSError:
                pass
    except OSError:
        pass
    return out


class OpenWatch:
    """inotify IN_OPEN and IN_ACCESS on a few files: who opens one for real (an O_PATH open raises no event) or reads
    it. Sees every process, which is why it watches only files nothing in the container but meat3d would touch."""
    IN_ACCESS, IN_OPEN, IN_DONT_FOLLOW = 0x1, 0x20, 0x02000000

    def __init__(self) -> None:
        self.libc = ctypes.CDLL(None, use_errno=True)
        self.fd = self.libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
        if self.fd < 0:
            raise OSError(ctypes.get_errno(), "inotify_init1")
        self.names: dict = {}

    def add(self, path: str, follow: bool = True) -> None:
        mask = self.IN_ACCESS | self.IN_OPEN | (0 if follow else self.IN_DONT_FOLLOW)
        wd = self.libc.inotify_add_watch(self.fd, os.fsencode(path), mask)
        if wd < 0:
            raise OSError(ctypes.get_errno(), f"inotify_add_watch {path}")
        self.names[wd] = path

    def events(self) -> list:
        out = []
        while True:
            try:
                buf = os.read(self.fd, 65536)
            except BlockingIOError:
                return out
            i = 0
            while i + 16 <= len(buf):
                wd, mask, _cookie, ln = struct.unpack_from("iIII", buf, i)
                out.append((self.names.get(wd, f"wd{wd}"), "access" if mask & self.IN_ACCESS else "open"))
                i += 16 + ln

    def close(self) -> None:
        os.close(self.fd)


def rchar(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/io") as f:
            for ln in f:
                if ln.startswith("rchar:"):
                    return int(ln.split()[1])
    except OSError:
        pass
    return -1


def conf_text() -> Optional[str]:
    try:
        with open(CONF) as f:
            return f.read()
    except OSError:
        return None


def conf_stat() -> Optional[os.stat_result]:
    try:
        return os.lstat(CONF)
    except OSError:
        return None


HEADER = ("# Written by meat3d for Wendy's Double Baconator. Do not edit: change the settings in meat3 "
          "(the desktop app or meat3-baconator set).")


def expect_conf(lines: list) -> str:
    # the master switch is On in this test: its WDB_LIVE=on follows WDB_MODE (docs/baconator.md "The switch")
    if "WDB_LIVE=on" not in lines and lines and lines[0].startswith("WDB_MODE="):
        lines = lines[:1] + ["WDB_LIVE=on"] + lines[1:]
    return "\n".join([HEADER] + lines) + "\n"


# ----------------------------------------------------------------------------- setup
def setup(src: str, build: str) -> None:
    log("== setup: users, meat3 under /opt/meat3, the layer system-wide, Xvfb")
    sh(["groupadd", "--system", "meat3"])
    sh(["useradd", "-m", "-u", "1001", "-G", "meat3", "gamer"])       # a named member of meat3: may write
    sh(["useradd", "-m", "-u", "1002", "gamer2"])                     # not in meat3
    sh(["useradd", "-m", "-u", "1003", "webish"])                     # meat3 only as a supplementary group (meat3-web)
    # meat3 installed the way packaging/install.sh does: a root-owned copy and launchers that cd into it
    os.makedirs(PREFIX)
    sh(["bash", "-c", f"cd {src} && tar --exclude=./.git --exclude='./wdb/build*' --exclude='./build*' "
                      f"--exclude=__pycache__ -cf - . | tar -C {PREFIX} -xf -"])
    sh(["chown", "-R", "root:root", PREFIX])
    sh(["chmod", "-R", "go-w,a+rX", PREFIX])
    with open(os.path.join(PREFIX, "VERSION"), "w") as f:
        f.write("e2e\n")
    for name, mod in (("meat3d", "meat3.daemon"), ("meat3-baconator", "meat3.baconator")):
        with open(f"/usr/local/bin/{name}", "w") as f:
            f.write(f"#!/bin/sh\ncd {PREFIX} && exec /usr/bin/python3 -m {mod} \"$@\"\n")
        os.chmod(f"/usr/local/bin/{name}", 0o755)
    # the layer, as packaging/baconator.sh installs it
    os.makedirs(os.path.dirname(LIB), exist_ok=True)
    os.makedirs(os.path.dirname(MANIFEST), exist_ok=True)
    shutil.copy(os.path.join(build, "libVkLayer_wdb_afr.so"), LIB)
    os.chmod(LIB, 0o755)
    with open(os.path.join(src, "wdb/layer/VkLayer_wdb_afr.json.in")) as f:
        manifest = f.read().replace("@WDB_LIBRARY_PATH@", LIB)
    with open(MANIFEST, "w") as f:
        f.write(manifest)
    shutil.copy(os.path.join(build, "tools/wdb_smoke/wdb_smoke"), "/usr/local/bin/wdb_smoke")
    os.chmod("/usr/local/bin/wdb_smoke", 0o755)
    # the daemon's config: the Experimental notice accepted, the backend switched on
    os.makedirs(os.path.dirname(CONFIG_JSON), exist_ok=True)
    with open(CONFIG_JSON, "w") as f:
        # enabled: the master switch On; scan_always: the administrator's switch (formerly "enabled")
        json.dump({"experimental": {"accepted": True}, "baconator": {"enabled": True, "scan_always": True}}, f)
    # a root-owned, world-readable file named like a layer log: the scanner must never read it for a user's game
    os.makedirs(SECRET_DIR, mode=0o755, exist_ok=True)
    with open(os.path.join(SECRET_DIR, "layer-root.log"), "w") as f:
        f.write(f"{time.monotonic_ns()} T1/root INFO AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner\n")
        f.write(f"{time.monotonic_ns()} T1/root INFO AFR_STATS why=periodic state=on frame=777777 frames=777777 "
                f"frames_a=1 frames_b=1 handovers=1 handover_fail=0\n")
    os.chmod(os.path.join(SECRET_DIR, "layer-root.log"), 0o644)
    # a display every user can draw on
    xvfb = spawn("xvfb", ["Xvfb", DISPLAY, "-screen", "0", "1280x720x24", "-ac", "-nolisten", "tcp"])
    if not wait_for(lambda: os.path.exists("/tmp/.X11-unix/X99") or xvfb.poll() is not None, 20):
        raise RuntimeError("Xvfb did not start")
    if xvfb.poll() is not None:
        raise RuntimeError("Xvfb exited")


def plant_unsafe_tmp() -> None:
    """Before the daemon starts, a user makes /tmp/meat3 first and plants symlinks where meat3d writes."""
    shutil.rmtree(CONF_DIR, ignore_errors=True)
    r = run_as("gamer", ["bash", "-c", f"mkdir -m 777 {CONF_DIR} && echo mine > $HOME/stolen && "
                                       f"ln -s $HOME/stolen {CONF_DIR}/wdb.conf.tmp && "
                                       f"ln -s $HOME/stolen {CONF_DIR}/wdb.conf && ln -s $HOME/stolen {CONF_DIR}/osd.txt.tmp"])
    if r.returncode != 0:
        raise RuntimeError(f"could not plant the user's /tmp/meat3: {r.stderr}")


# ----------------------------------------------------------------------------- the checks
def check_daemon_up(daemon: subprocess.Popen) -> None:
    up = wait_for(lambda: os.path.exists(SOCK) or daemon.poll() is not None, 90)
    ok = bool(up) and daemon.poll() is None
    hello = call({"cmd": "hello"}) if ok else {}
    names = [b.get("name") for b in hello.get("backends", [])]
    st = os.stat(SOCK) if ok else None
    sock_ok = st is not None and stat.S_IMODE(st.st_mode) == 0o660 and st.st_gid == grp.getgrnam("meat3").gr_gid
    record("1.1", ok and "Wendy's Double Baconator" in names and sock_ok,
           "meat3d starts as root with the baconator backend; socket root:meat3 0660",
           f"backends={names} socket_mode={oct(stat.S_IMODE(st.st_mode)) if st else '-'}")


def check_tmp_dir() -> None:
    aside = glob.glob(CONF_DIR + ".unsafe-*")
    st_dir = os.lstat(CONF_DIR) if os.path.lexists(CONF_DIR) else None
    st = wait_for(conf_stat, 10)
    with open("/home/gamer/stolen") as f:
        stolen = f.read()
    ok_dir = st_dir is not None and stat.S_ISDIR(st_dir.st_mode) and st_dir.st_uid == 0 and \
        stat.S_IMODE(st_dir.st_mode) == 0o755
    ok_file = st is not None and stat.S_ISREG(st.st_mode) and st.st_uid == 0 and st.st_gid == 0 and \
        stat.S_IMODE(st.st_mode) == 0o644
    record("1.2", bool(aside) and ok_dir and ok_file and stolen == "mine\n",
           "a user's /tmp/meat3 is moved aside; wdb.conf is a root:root 0644 regular file in a root 0755 directory; "
           "the planted symlinks' target untouched",
           f"aside={[os.path.basename(a) for a in aside]} dir_mode={oct(stat.S_IMODE(st_dir.st_mode)) if st_dir else '-'} "
           f"conf_mode={oct(stat.S_IMODE(st.st_mode)) if st else '-'} stolen={stolen!r}")
    want = expect_conf(["WDB_MODE=afr", "WDB_AFR_PATTERN=ab", "WDB_AFR_EXEC=owner", "WDB_HUD=log",
                        "WDB_HUD_POS=top-right", "WDB_LOG_LEVEL=info"])
    text = conf_text()
    record("1.3", text == want, "wdb.conf at daemon start holds the defaults", "" if text == want else f"got {text!r}")


def check_settings() -> None:
    # accepted change, through the CLI as a member of meat3
    r = run_as("gamer", ["meat3-baconator", "set", "mode=mirror", "hud=off", "log_level=debug", "pattern=aab",
                         "games=wdb_smoke,second_game"])
    want = expect_conf(["WDB_MODE=mirror", "WDB_AFR_PATTERN=aab", "WDB_AFR_EXEC=owner", "WDB_HUD_POS=top-right",
                        "WDB_PROCESS=wdb_smoke,second_game", "WDB_LOG_LEVEL=debug"])
    text = conf_text()
    record("2.1", r.returncode == 0 and text == want, "baconator_set (meat3-baconator set) re-renders wdb.conf",
           f"rc={r.returncode} {r.stdout.strip()[:160]}" + ("" if text == want else f" got {text!r}"))
    before, st_before = conf_text(), conf_stat()

    # refused changes: wdb.conf must not change at all (same bytes, same inode: not even re-written)
    refused = []
    for argv in (["extra=WDB_TEST_MEM=shadow_cached"], ["extra=WDB_LOG_DIR=/root"], ["extra=WDB_TEST_SAME_DEVICE=1"],
                 ["gpu_a=0000:03:00.0"], ["mode=recon", "pattern=abc"], ["hud=loud"]):
        r = run_as("gamer", ["meat3-baconator", "set"] + argv)
        refused.append((argv, r.returncode, r.stderr.strip()))
    raw = []
    for settings in ({"games": ["a\nWDB_MODE=recon"]}, {"extra": ["WDB_HIDE=x\nWDB_LOG=/etc/x"]}, {"bogus": 1},
                     {"same_device": "yes"}, "not an object"):
        rc, reply, err = call_as("gamer", {"cmd": "baconator_set", "settings": settings})
        raw.append((settings, rc, reply))
    st = status("gamer") or {}
    after, st_after = conf_text(), conf_stat()
    same_file = st_before is not None and st_after is not None and \
        (st_before.st_ino, st_before.st_mtime_ns) == (st_after.st_ino, st_after.st_mtime_ns)
    all_refused = all(rc == 1 and err.startswith("refused:") for _, rc, err in refused) and \
        all(rc == 0 and reply is not None and reply.get("ok") is False for _, rc, reply in raw)
    still = (st.get("settings") or {}).get("mode") == "mirror" and (st.get("settings") or {}).get("pattern") == "aab"
    record("2.2", all_refused and after == before and same_file and still,
           "refused changes (WDB_TEST_* / WDB_LOG_DIR in extra, unknown GPU, a bad value next to a good one, a newline, "
           "an unknown key) leave settings and wdb.conf untouched (all or nothing)",
           "; ".join(f"{' '.join(a)} -> {e[:90]}" for a, _, e in refused[:3]) +
           f"; raw: {[(r[2] or {}).get('msg', '')[:60] for r in raw]}")

    # someone outside group meat3 cannot even connect (socket 0660 root:meat3)
    r = run_as("gamer2", ["meat3-baconator", "set", "mode=recon"])
    r2 = run_as("gamer2", ["meat3-baconator", "status"])
    record("2.3", r.returncode == 1 and r2.returncode == 1 and "Permission denied" in r.stderr and conf_text() == before,
           "a user outside group meat3 can neither change nor read the settings", r.stderr.strip()[:160])

    # meat3 only as a supplementary group (how meat3-web runs): may read, must not write
    rc, reply, err = call_as("webish", {"cmd": "baconator_get"}, groups="meat3")
    rc2, reply2, err2 = call_as("webish", {"cmd": "baconator_set", "settings": {"mode": "recon"}}, groups="meat3")
    record("2.4", rc == 0 and reply and reply.get("ok") and reply.get("can_write") is False and
           rc2 == 0 and reply2 and reply2.get("ok") is False and "permission denied" in str(reply2.get("msg")) and
           conf_text() == before,
           "a supplementary member of meat3 (meat3-web's way) reads but cannot change settings",
           f"get.can_write={(reply or {}).get('can_write')} set.msg={(reply2 or {}).get('msg')!r}")

    # the settings the games below run with: AFR on one card (two devices of lavapipe), every program
    r = run_as("gamer", ["meat3-baconator", "set", "mode=afr", "same_device=true", "pattern=ab", "exec=owner",
                         "hud=log", "log_level=info", "games="])
    want = expect_conf(["WDB_MODE=afr", "WDB_AFR_PATTERN=ab", "WDB_AFR_EXEC=owner", "WDB_HUD=log",
                        "WDB_HUD_POS=top-right", "WDB_TEST_SAME_DEVICE=1", "WDB_TEST_B_EXEC=full",
                        "WDB_LOG_LEVEL=info"])
    text = conf_text()
    with open(CONFIG_JSON) as f:
        saved = json.load(f).get("baconator", {})
    record("2.5", r.returncode == 0 and text == want and saved.get("mode") == "afr" and saved.get("same_device") is True,
           "mode=afr same_device=true: wdb.conf selects AFR with the one-card test mode; the daemon's config keeps it",
           f"rc={r.returncode} config.baconator={saved}" + ("" if text == want else f" got {text!r}"))

    # wdb.conf deleted under the daemon (tmpfiles ageing) comes back at a poll
    os.unlink(CONF)
    back = wait_for(lambda: conf_text() == want, 10)
    record("2.6", bool(back), "a deleted wdb.conf is re-created within a few polls")

    # ruling 52: Hold GPU clocks. The container has no amdgpu card, so the real daemon must save the option, leave
    # wdb.conf alone, hold nothing and write no state file (the hold itself: tests/test_baconator_clocks.py)
    r = run_as("gamer", ["meat3-baconator", "hold-clocks", "on"])
    with open(CONFIG_JSON) as f:
        saved = json.load(f).get("baconator", {})
    st = status() or {}
    cards = (st.get("clocks") or {}).get("cards") or []
    r2 = run_as("gamer", ["meat3-baconator", "hold-clocks", "off"])
    with open(CONFIG_JSON) as f:
        saved2 = json.load(f).get("baconator", {})
    record("2.10", r.returncode == 0 and r2.returncode == 0 and saved.get("hold_clocks") is True and
           saved2.get("hold_clocks") is False and conf_text() == want and isinstance(st.get("clocks"), dict) and
           not any(c.get("held") for c in cards) and not os.path.exists("/run/meat3/clock_hold.json"),
           "meat3-baconator hold-clocks on/off: saved with the settings, wdb.conf unchanged, no card held (none is "
           "amdgpu here), no state file", f"rc={r.returncode}/{r2.returncode} clocks={st.get('clocks')} "
           f"out={r.stdout[-200:]!r} err={r.stderr[-200:]!r}")

    # ruling 55: vsync. off reaches wdb.conf as WDB_VSYNC=off (after the AFR knobs) and shows in status; app (the default)
    # writes no line again
    r = run_as("gamer", ["meat3-baconator", "set", "vsync=off"])
    text_off = conf_text()
    want_off = expect_conf(["WDB_MODE=afr", "WDB_AFR_PATTERN=ab", "WDB_AFR_EXEC=owner", "WDB_HUD=log",
                            "WDB_HUD_POS=top-right", "WDB_TEST_SAME_DEVICE=1", "WDB_TEST_B_EXEC=full",
                            "WDB_LOG_LEVEL=info", "WDB_VSYNC=off"])
    rs = run_as("gamer", ["meat3-baconator", "status"])
    r2 = run_as("gamer", ["meat3-baconator", "set", "vsync=app"])
    record("2.11", r.returncode == 0 and text_off == want_off and rs.returncode == 0 and
           re.search(r"\n    vsync +off\n", rs.stdout) is not None and r2.returncode == 0 and conf_text() == want,
           "meat3-baconator set vsync=off writes WDB_VSYNC=off into wdb.conf and status shows it; vsync=app removes the line",
           f"rc={r.returncode}/{rs.returncode}/{r2.returncode}" + ("" if text_off == want_off else f" got {text_off!r}"))

    # ruling 66: history images. own reaches wdb.conf as WDB_AFR_HISTORY=own and shows in status; sync (the default) writes
    # no line again
    r = run_as("gamer", ["meat3-baconator", "set", "history=own"])
    text_own = conf_text()
    want_own = expect_conf(["WDB_MODE=afr", "WDB_AFR_PATTERN=ab", "WDB_AFR_EXEC=owner", "WDB_HUD=log",
                            "WDB_HUD_POS=top-right", "WDB_TEST_SAME_DEVICE=1", "WDB_TEST_B_EXEC=full",
                            "WDB_LOG_LEVEL=info", "WDB_AFR_HISTORY=own"])
    rs = run_as("gamer", ["meat3-baconator", "status"])
    r2 = run_as("gamer", ["meat3-baconator", "set", "history=sync"])
    record("2.12", r.returncode == 0 and text_own == want_own and rs.returncode == 0 and
           re.search(r"\n    history +own\n", rs.stdout) is not None and r2.returncode == 0 and conf_text() == want,
           "meat3-baconator set history=own writes WDB_AFR_HISTORY=own into wdb.conf and status shows it; history=sync removes the line",
           f"rc={r.returncode}/{rs.returncode}/{r2.returncode}" + ("" if text_own == want_own else f" got {text_own!r}"))


# Per-game profiles: game 1 (wdb_smoke, app id 4242) and game 2 (second_game) each get their own settings over the
# global ones above; every game below still runs AFR, so the other checks hold (game 1 keeps pattern ab, which 3.2's
# equal frame rates need, and takes a setting that changes nothing it measures: the latency gate's site).
PROFILE_LINES = {"4242": ["# profile 4242", "[process wdb_smoke]", "WDB_PROCESS=wdb_smoke",
                          "WDB_AFR_LATENCY_SITE=none"],
                 "second_game": ["# profile second_game", "[process second_game]", "WDB_PROCESS=second_game",
                                 "WDB_AFR_PATTERN=abb", "WDB_AFR_PACE=off"]}


def check_profiles() -> None:
    before = conf_text() or ""
    r1 = run_as("gamer", ["meat3-baconator", "profile", "set", "4242", "name=Game one", "processes=wdb_smoke",
                          "latency_site=none"])
    r2 = run_as("gamer", ["meat3-baconator", "profile", "set", "second_game", "pattern=abb", "pace=off"])
    want = before + "\n".join(PROFILE_LINES["4242"] + PROFILE_LINES["second_game"] + ["[all]"]) + "\n"
    text = conf_text()
    record("2.7", r1.returncode == 0 and r2.returncode == 0 and text == want,
           "meat3-baconator profile set: two per-game profiles become [process ...] blocks after the global lines",
           f"rc={r1.returncode},{r2.returncode} {r1.stderr.strip()[:120]} {r2.stderr.strip()[:120]}" +
           ("" if text == want else f" got {text!r}"))
    rc, reply, _ = call_as("webish", {"cmd": "baconator_profile_set", "key": "x", "profile": {"processes": ["x"]}},
                           groups="meat3")
    r3 = run_as("gamer", ["meat3-baconator", "profile", "set", "second_game", "mode=warp"])
    lst = run_as("gamer", ["meat3-baconator", "profile", "list"])
    record("2.8", rc == 0 and reply and reply.get("ok") is False and r3.returncode == 1 and conf_text() == want and
           "4242" in lst.stdout and "second_game" in lst.stdout,
           "a profile change without write permission, or with a bad value, is refused and leaves wdb.conf alone; "
           "profile list shows both", f"web.msg={(reply or {}).get('msg')!r} bad={r3.stderr.strip()[:100]}")
    check_dep_profile(want)


DEP_RULES = "version 1\nimage name=history policy=transfer\ndefault policy=tolerate\n"


def check_dep_profile(want_conf: str) -> None:
    """A game's dependency profile text is written to a file next to wdb.conf, the game's block names it
    (WDB_AFR_PROFILE=<path>), a user can read it, a bad text is refused with its line, and removing the profile
    removes the file and the line."""
    r = run_as("gamer", ["meat3-baconator", "profile", "set", "dep_probe", "processes=dep_probe", "depsync=auto", "audit=7",
                         "dep_profile=" + DEP_RULES.replace("\n", "\\n")])
    text = conf_text() or ""
    m = re.search(r"^WDB_AFR_PROFILE=(" + re.escape(CONF_DIR) + r"/wdb-dep-[0-9a-f]{16}\.txt)$", text, re.M)
    body = None
    if m:
        cat = run_as("gamer", ["cat", m.group(1)])
        body = cat.stdout if cat.returncode == 0 else None
    bad = run_as("gamer", ["meat3-baconator", "profile", "set", "dep_probe", "dep_profile=version 1\\nimage x"])
    d = run_as("gamer", ["meat3-baconator", "profile", "rm", "dep_probe"])
    gone = wait_for(lambda: conf_text() == want_conf and not glob.glob(CONF_DIR + "/wdb-dep-*.txt"), 10)
    record("2.9", r.returncode == 0 and bool(m) and body == DEP_RULES and "\nWDB_AFR_DEPSYNC=\n" in text and
           "WDB_AFR_AUDIT=7" in text and bad.returncode == 1 and "line 2" in bad.stderr and d.returncode == 0 and bool(gone),
           "a per-game dependency profile: its text is a file the game's block names (WDB_AFR_PROFILE), readable by the "
           "game's user; a bad text is refused naming the line; removing the profile removes the file and the line",
           f"rc={r.returncode} path={m.group(1) if m else None} body_ok={body == DEP_RULES} bad={bad.stderr.strip()[:100]}")


def check_game_profiles(g1: subprocess.Popen, g2: subprocess.Popen) -> None:
    """Each game's own log shows its own block applied, and the daemon names the profile that matched."""
    want = {g1.pid: ("4242", ["config: process block [process wdb_smoke] (line",
                              "config: WDB_AFR_LATENCY_SITE=none (process)", "config: WDB_AFR_PATTERN=ab (file)"],
                     ["WDB_AFR_PACE=off (process)"]),
            g2.pid: ("second_game", ["config: process block [process second_game] (line",
                                     "config: WDB_AFR_PATTERN=abb (process)", "config: WDB_AFR_PACE=off (process)"],
                     ["WDB_AFR_LATENCY_SITE=none"])}
    bad = []
    for pid, (key, has, lacks) in want.items():
        g = game(pid) or {}
        if g.get("profile") != key:
            bad.append(f"pid {pid}: profile={g.get('profile')!r}, want {key!r}")
        bad += [f"pid {pid}: no {t!r}" for t in has if not log_has(pid, t)]
        bad += [f"pid {pid}: has {t!r}" for t in lacks if log_has(pid, t)]
    s = sensors()
    hint = str((s.get("baconator.profile") or {}).get("hint"))
    record("4.4", not bad and (s.get("baconator.profile") or {}).get("value") == 1.0 and "second_game" in hint,
           "each game's layer log shows its own profile block (latency site none / pattern abb + pace off, source "
           "'process'), "
           "games[].profile and the baconator.profile sensor name the profile that matched", "; ".join(bad)[:500] or hint)


def check_switch(g1: subprocess.Popen) -> None:
    """The master switch while a game runs: Off is reflected in what the daemon writes and in the game's row at once;
    the running game drops to one GPU when the layer in this image knows WDB_LIVE (gated: older layer builds do not);
    On again restores the file."""
    before = conf_text()
    r = run_as("gamer", ["meat3-baconator", "off"])
    text = conf_text() or ""
    g = game(g1.pid) or {}
    record("4.5", r.returncode == 0 and "WDB_MODE=off\nWDB_LIVE=off\n" in text and "[process" not in text and
           g.get("with_it") is False and g.get("why") == "off by the switch",
           "meat3-baconator off while a game runs: wdb.conf says WDB_MODE=off WDB_LIVE=off (no profile blocks) and "
           "the game's row says without it, off by the switch",
           f"rc={r.returncode} {r.stdout.strip()[:120]} conf={text[:200]!r} row={g.get('with_it')}/{g.get('why')!r}")
    try:
        with open(LIB, "rb") as f:
            knows = b"WDB_LIVE" in f.read()
    except OSError:
        knows = False
    if knows:
        dropped = wait_for(lambda: (game(g1.pid) or {}).get("live") in ("off", "off_restart_needed"), 10)
        record("4.6", bool(dropped), "the running game's layer reports live=off within seconds",
               f"live={(game(g1.pid) or {}).get('live')!r}")
    else:
        record("4.6", None, "the layer in this image does not know WDB_LIVE yet (branch w4-toggle-layer): live drop "
                            "not checked")
    r = run_as("gamer", ["meat3-baconator", "on"])
    record("4.7", r.returncode == 0 and conf_text() == before and
           (game(g1.pid) or {}).get("why") != "off by the switch",
           "meat3-baconator on restores wdb.conf byte for byte", f"rc={r.returncode} {r.stdout.strip()[:200]}")


def game_cmd(user: str, exe: str, scenario: str, appid: str) -> list:
    return user_cmd(user, [exe, "--windowed", "--no-fork", "--scenario", scenario, "--frames", str(GAME_FRAMES),
                           "--timeout", "3600", "--global-timeout", "3600", "--out", "/tmp"],
                    [f"DISPLAY={DISPLAY}", "XDG_RUNTIME_DIR=/tmp", "WDB_ENABLE=1", f"WDB_CONFIG={CONF}",
                     f"SteamAppId={appid}"] + LAVAPIPE_ENV)


def sane_fps(v: Any) -> bool:
    return isinstance(v, (int, float)) and 0 < v < 100000


def check_game1(g1: subprocess.Popen) -> Optional[dict]:
    first = wait_for(lambda: (lambda g: g if g and g.get("afr") == "on" and g.get("fps_a") is not None else None)(
        game(g1.pid)), 90, 1.0)
    if not first:
        record("3.1", False, "game 1 listed with AFR on", f"exited={g1.poll()} last={game(g1.pid)}")
        return None
    ok = first.get("exe") == "wdb_smoke" and first.get("steam_appid") == "4242" and first.get("mode") == "afr" and \
        first.get("afr") == "on" and first.get("b_state") == "healthy" and first.get("handover_fail") == 0
    record("3.1", ok, "game 1 (wdb_smoke afr_clear as gamer, started with the launch line) is listed: pid, program, "
                      "Steam app id, mode afr, AFR on, device B healthy", json.dumps(first, sort_keys=True)[:400])
    time.sleep(3)
    second = game(g1.pid) or {}
    adv = all(isinstance(second.get(k), int) and isinstance(first.get(k), int) and second[k] > first[k]
              for k in ("frame", "handovers"))
    fps = sane_fps(second.get("fps_a")) and sane_fps(second.get("fps_b"))
    # pattern ab: A and B render every other frame, so their rates match
    balanced = fps and abs(second["fps_a"] - second["fps_b"]) <= 0.25 * max(second["fps_a"], second["fps_b"])
    record("3.2", adv and fps and balanced and (second.get("since_s") or 0) > (first.get("since_s") or 0),
           "counters advance between two calls; fps on A and B sane and equal for pattern ab",
           f"frame {first.get('frame')}->{second.get('frame')} handovers {first.get('handovers')}->"
           f"{second.get('handovers')} fps_a={second.get('fps_a')} fps_b={second.get('fps_b')} "
           f"p50={second.get('handover_ms_p50')}ms p99={second.get('handover_ms_p99')}ms "
           f"skipped={second.get('skipped_pct')}% since_s={second.get('since_s')}")
    return second


def check_sensors(n_games: int, cid: str, title: str) -> dict:
    s = sensors()
    have = [i for i in SENSOR_IDS if i in s]
    vals = {i: s[i].get("value") for i in have}
    ok = len(have) == len(SENSOR_IDS) and vals.get("baconator.games") == float(n_games)
    if n_games:
        ok = ok and vals.get("baconator.afr") == 1.0 and sane_fps(vals.get("baconator.fps_a")) and \
            sane_fps(vals.get("baconator.fps_b")) and vals.get("baconator.handover_fail") == 0.0 and \
            vals.get("baconator.b_degraded") == 0.0 and all(isinstance(vals.get(i), float) for i in SENSOR_IDS)
    else:
        ok = ok and all(vals.get(i) is None for i in SENSOR_IDS[1:])
    record(cid, ok, title, " ".join(f"{i.split('.')[1]}={vals.get(i)}" for i in SENSOR_IDS))
    return s


def log_has(pid: int, text: str) -> bool:
    """Whether the game's layer log (found through its open files; the test runs as root) holds a line with `text`."""
    try:
        for fd in os.listdir(f"/proc/{pid}/fd"):
            try:
                link = os.readlink(f"/proc/{pid}/fd/{fd}")
            except OSError:
                continue
            if "/layer-" in link and link.endswith(".log"):
                with open(f"/proc/{pid}/fd/{fd}", "rb") as f:
                    return text.encode() in f.read()
    except OSError:
        pass
    return False


def check_stage2b(g1: subprocess.Popen) -> None:
    """The Stage 2b figures arrive from a real layer run: the statistics lines the layer writes today (AFR_STATS'
    appended fields, AFR_PACE) fill the game's fields and the sensors; a line the library does not carry yet (see
    STAGE2B_LINES) is only required to be absent-as-None, and is required to arrive once the layer writes it."""
    def ready(g: Optional[dict]) -> Optional[dict]:
        ok = g and isinstance(g.get("mb_s"), (int, float)) and isinstance(g.get("pace_ft_ms_p50"), (int, float)) \
            and isinstance(g.get("queued_avg"), (int, float))
        return g if ok else None
    g = wait_for(lambda: ready(game(g1.pid)), 60, 1.0) or game(g1.pid) or {}
    ok = g.get("depth") == 2 and g.get("pt") == "on" and g.get("transport") in ("dmabuf", "hostptr", "memcpy") and \
        isinstance(g.get("mb_frame"), (int, float)) and g["mb_frame"] > 0 and isinstance(g.get("mb_s"), (int, float)) and \
        g["mb_s"] > 0 and isinstance(g.get("both_pct"), (int, float)) and 0 <= g["both_pct"] <= 100 and \
        isinstance(g.get("queued_avg"), (int, float)) and 1 <= g["queued_avg"] <= 4 and \
        isinstance(g.get("pace_ft_ms_p50"), (int, float)) and isinstance(g.get("pace_uneven_pct"), (int, float))
    record("3.4", bool(ok), "game 1's Stage 2b fields arrive from the layer's AFR_INIT / AFR_STATS / AFR_PACE lines: depth 2 "
           "(the owner default), present thread on, transport rung, MB per frame and per second, queued frames, "
           "share on both devices, pacer interval and unevenness",
           json.dumps({k: g.get(k) for k in ("depth", "pt", "transport", "mb_frame", "mb_s", "queued_avg", "both_pct",
                                              "pace_hold_ms", "pace_uneven_pct", "pace_ft_ms_p50", "pace_ft_ms_p99",
                                              "late_results")}, sort_keys=True))
    for text, (fields, ids) in STAGE2B_LINES.items():
        has = log_has(g1.pid, text)
        got = [g.get(k) for k in fields]
        if has:
            good = wait_for(lambda: all(game(g1.pid).get(k) is not None for k in fields), 60, 1.0)
            record("3.5", bool(good), f"the layer wrote {text.strip()}: {', '.join(fields)} arrive",
                   f"{fields}={[game(g1.pid).get(k) for k in fields]}")
        else:
            record("3.5", all(v is None for v in got), f"the layer has not written {text.strip()} in this run: "
                   f"{', '.join(fields)} stay None, never a made-up value", f"{fields}={got}")
    s = sensors()
    vals = {i: (s.get(i) or {}).get("value") for i in STAGE2B_SENSORS}
    record("3.6", all(i in s for i in STAGE2B_ALL) and all(isinstance(v, float) for v in vals.values()),
           "every Stage 2b sensor row exists; the ones whose lines this layer writes have values",
           " ".join(f"{i.split('.')[1]}={(s.get(i) or {}).get('value')}" for i in STAGE2B_ALL))


def main() -> int:
    global OUT
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default="/src")
    ap.add_argument("--build", default="/src/wdb/build-e2e")
    ap.add_argument("--out", default=OUT)
    ap.add_argument("--skip-unit", action="store_true")
    args = ap.parse_args()
    OUT = args.out
    os.makedirs(OUT, exist_ok=True)
    if os.geteuid() != 0 or not os.path.exists("/.dockerenv"):
        log("baconator_e2e: run this as root inside the container of tests/e2e/baconator_docker.sh")
        return 2
    try:
        return run(args)
    finally:
        for p in procs:
            if p.poll() is None:
                try:
                    p.kill()
                except OSError:
                    pass
        summary()


def summary() -> None:
    log("\n== SUMMARY")
    for cid, res, title, detail in rows:
        log(f"{cid:5} {res:4}  {title}")
        if res != "PASS" and detail:
            log(f"             {detail[:600]}")
    n_fail = sum(1 for r in rows if r[1] == "FAIL")
    log(f"\n{len(rows)} checks, {n_fail} failed, {sum(1 for r in rows if r[1] == 'SKIP')} skipped")


def run(args) -> int:
    setup(args.src, args.build)
    plant_unsafe_tmp()

    log("== daemon")
    dlog = open(os.path.join(OUT, "meat3d.log"), "wb")
    daemon = subprocess.Popen(["/usr/local/bin/meat3d"], stdout=dlog, stderr=subprocess.STDOUT,
                              env={"PATH": PATH, "PYTHONUNBUFFERED": "1", "PYTHONDONTWRITEBYTECODE": "1",
                                   "HOME": "/root", "LANG": "C.UTF-8"})
    procs.append(daemon)
    check_daemon_up(daemon)
    if daemon.poll() is not None:
        return 1
    check_tmp_dir()

    log("== settings")
    check_settings()
    check_profiles()

    log("== games")
    # inherits WDB_ENABLE=1 but never makes a Vulkan instance (a launcher, a shell): never listed
    idle = spawn("idle", user_cmd("gamer", ["sleep", "600"], ["WDB_ENABLE=1", f"WDB_CONFIG={CONF}"]))
    idle_t0 = time.monotonic()
    g1 = spawn("game1", game_cmd("gamer", "wdb_smoke", "afr_clear", "4242"), filter_expect=True)
    s1 = check_game1(g1)
    if s1 is None:
        return 1
    check_sensors(1, "3.3", "the nine baconator.* sensors are in the snapshot with values for the running game")
    check_stage2b(g1)

    # a second game, by another user, under another name
    os.makedirs("/home/gamer2/bin", exist_ok=True)
    shutil.copy("/usr/local/bin/wdb_smoke", "/home/gamer2/bin/second_game")
    os.chown("/home/gamer2/bin", 1002, 1002)
    os.chown("/home/gamer2/bin/second_game", 1002, 1002)
    g2 = spawn("game2", game_cmd("gamer2", "/home/gamer2/bin/second_game", "afr_draw", "777"), filter_expect=True)
    both = wait_for(lambda: (lambda gs: gs if len(gs) >= 2 and all(x.get("afr") == "on" and x.get("fps_a") is not None
                                                                     for x in gs) else None)(games()), 90, 1.0)
    gs = both or games()
    pids = [x.get("pid") for x in gs]
    record("4.1", bool(both) and pids[:2] == [g2.pid, g1.pid] and gs[0].get("exe") == "second_game" and
           gs[0].get("steam_appid") == "777" and gs[1].get("exe") == "wdb_smoke",
           "a second game (another user, afr_draw) is a second entry, newest first",
           f"pids={pids} want=[{g2.pid}, {g1.pid}] exes={[x.get('exe') for x in gs]}")
    check_game_profiles(g1, g2)
    check_switch(g1)
    s = sensors()
    record("4.2", s.get("baconator.games", {}).get("value") == 2.0 and
           f"pid {g2.pid}" in str(s.get("baconator.fps_a", {}).get("hint")),
           "sensors count two games and describe the newest", f"games={s.get('baconator.games', {}).get('value')} "
           f"hint={s.get('baconator.fps_a', {}).get('hint')!r}")

    rc2 = stop(g2)
    gone = wait_for(lambda: all(x.get("pid") != g2.pid for x in games()), 10)
    record("4.3", bool(gone) and (sensors().get("baconator.games") or {}).get("value") == 1.0,
           "a game that exits disappears from the list and the sensors", f"game2 exit={rc2}")

    hostile_checks(daemon, g1)

    # the WDB_ENABLE=1 process that never made a Vulkan instance, after the 30 s re-check window too
    left = 35 - (time.monotonic() - idle_t0)
    if left > 0:
        time.sleep(left)
    record("6.1", idle.poll() is None and all(x.get("pid") != idle.pid for x in games()),
           "a process with WDB_ENABLE=1 that never creates a Vulkan instance is never listed (checked after 35 s)",
           f"pid={idle.pid} age={time.monotonic() - idle_t0:.0f}s")
    stop(idle)

    rc1 = stop(g1)
    gone = wait_for(lambda: not games(), 10)
    check_sensors(0, "6.2", "after the last game exits the list is empty, games=0 and the other sensors are empty")
    if not gone:
        record("6.3", False, "no game left", f"{games()}")
    s = sensors()
    record("6.2b", all(i in s and s[i].get("value") is None for i in STAGE2B_ALL),
           "after the last game exits every Stage 2b row is still there with no value",
           " ".join(f"{i.split('.')[1]}={(s.get(i) or {}).get('value', 'missing')}" for i in STAGE2B_ALL))
    out1 = open(os.path.join(OUT, "game1.out"), "rb").read().decode(errors="replace")
    log(f"game1 exit={rc1}; {[ln for ln in out1.splitlines() if ln.startswith(('SMOKE ', 'AFR_FORMAT', 'afr_'))][:4]}")

    doctor = run_as("gamer", ["meat3-baconator", "doctor"])
    with open(os.path.join(OUT, "doctor.txt"), "w") as f:
        f.write(doctor.stdout + doctor.stderr)
    lines = doctor.stdout.splitlines()
    record("6.4", any(ln.startswith("ok") and "manifest" in ln.lower() for ln in lines) and
           any(ln.startswith("ok") and "wdb.conf" in ln for ln in lines),
           "meat3-baconator doctor finds the system-wide manifest and wdb.conf (pairing fails: lavapipe is no AMD GPU)",
           " | ".join(lines)[:500])

    # the daemon survived all of it and stops cleanly
    with open(os.path.join(OUT, "meat3d.log"), "rb") as f:
        dtext = f.read().decode(errors="replace")
    alive = daemon.poll() is None
    rc = stop(daemon, signal.SIGTERM, 15)
    record("7.1", alive and rc == 0 and "Traceback" not in dtext,
           "meat3d still running at the end, no traceback in its log, stops cleanly on SIGTERM",
           f"alive={alive} exit={rc} " + " | ".join(ln for ln in dtext.splitlines() if "baconator" in ln.lower())[:400])

    if not args.skip_unit:
        unit_tests()
    return 1 if any(r[1] == "FAIL" for r in rows) else 0


def hostile_checks(daemon: subprocess.Popen, g1: subprocess.Popen) -> None:
    log("== hostile processes on a real /proc")
    hd = "/home/gamer/hostile"
    os.makedirs(hd, exist_ok=True)
    os.chown(hd, 1001, 1001)
    hostile = os.path.join(PREFIX, "tests/e2e/hostile.py")
    henv = ["WDB_ENABLE=1", f"WDB_CONFIG={CONF}", f"E2E_READY_DIR={hd}"]

    def h(name: str, *argv: str) -> subprocess.Popen:
        sub = os.path.join(hd, name)
        os.makedirs(sub, exist_ok=True)
        os.chown(sub, 1001, 1001)
        a = [x.replace("@", sub) for x in argv]
        return spawn(f"hostile-{name}", user_cmd("gamer", ["python3", hostile] + a, henv))

    # the user's own file a symlink points at: lines the scanner must not take through the symlink
    os.makedirs(os.path.join(hd, "symlink"), exist_ok=True)
    os.chown(os.path.join(hd, "symlink"), 1001, 1001)
    target = os.path.join(hd, "symlink", "target.txt")
    with open(target, "w") as f:
        f.write(f"{time.monotonic_ns()} T1/x INFO AFR_STATS why=periodic state=on frame=888888 frames=888888 "
                f"frames_a=1 frames_b=1\n")
    os.chown(target, 1001, 1001)

    t_poll0, rchar0 = call({"cmd": "snapshot"}).get("t", 0), rchar(daemon.pid)
    fds0 = len(daemon_fd_links(daemon.pid))
    hp = {
        "fifo": h("fifo", "fifo", "@"),
        "swap": h("swap", "swap", "@"),
        "open": h("open", "open", os.path.join(SECRET_DIR, "layer-root.log")),
        "symlink": h("symlink", "symlink", "@", target),
        "huge": h("huge", "huge", "@"),
        "exec": h("exec", "exec", "@", "555000"),
        "reexec": h("reexec", "reexec", "@", "666"),
    }
    if not wait_for(lambda: len(glob.glob(os.path.join(hd, "*", "ready-*")) + glob.glob(os.path.join(hd, "ready-*")))
                    >= len(hp), 30):
        record("5.0", False, "hostile processes started", f"{[(k, p.poll()) for k, p in hp.items()]}")

    # every real open or read of the files the scanner must leave alone; the hostile processes made and opened them
    # before they said ready, so from here on only meat3d could
    watch = OpenWatch()
    secret = os.path.join(SECRET_DIR, "layer-root.log")
    for path, follow in ((os.path.join(hd, "fifo", "layer-fifo.log"), True),
                         (os.path.join(hd, "swap", "layer-swapf.log"), True), (secret, True),
                         (os.path.join(hd, "symlink", "layer-sym.log"), False), (target, True)):
        try:
            watch.add(path, follow)
        except OSError as e:
            record("5.0", False, "inotify watch on a hostile file", str(e))
    # and the daemon's descriptors, sampled while the scanner works through them
    bad_fds: set = set()
    frame0 = (game(g1.pid) or {}).get("frame") or 0
    end = time.monotonic() + 12
    while time.monotonic() < end:
        for link in daemon_fd_links(daemon.pid):
            if "layer-fifo" in link or "layer-swapf" in link or SECRET_DIR in link or "layer-sym" in link \
                    or "target.txt" in link:
                bad_fds.add(link)
        time.sleep(0.05)
    listed = {x.get("pid"): x for x in games()}
    frame1 = (listed.get(g1.pid) or {}).get("frame") or 0
    snap = call({"cmd": "snapshot"})
    touched = watch.events()
    with open(secret, "rb") as f:                   # the control: an ordinary read must show, or the check is blind
        f.read(1)
    control = watch.events()
    watch.close()
    record("5.1", not touched and (secret, "open") in control and (secret, "access") in control,
           "meat3d never opens (except O_PATH) or reads a FIFO, a root-owned file, a symlink or its target (inotify)",
           f"meat3d={sorted(set(touched))} control={sorted(set(control))}")
    record("5.1s", not bad_fds, "meat3d holds none of them open (its fd table sampled every 50 ms for 12 s)",
           f"seen={sorted(bad_fds)}")
    fields = ("frame", "fps_a", "fps_b", "handovers")
    for key, cid, title in (("fifo", "5.2", "a log descriptor that is a FIFO yields nothing (listed without values)"),
                            ("open", "5.3", "a root-owned file named layer-*.log is not read for a user's game"),
                            ("symlink", "5.4", "a log descriptor that is a symlink is not followed")):
        g = listed.get(hp[key].pid)
        # listed (seen as a game, so the hostile path was exercised) and without values
        record(cid, hp[key].poll() is None and g is not None and all(g.get(f) is None for f in fields), title,
               json.dumps(g)[:300] if g else "not listed")
    g = listed.get(hp["swap"].pid)
    record("5.5", hp["swap"].poll() is None and (g is None or g.get("frame") in (None,) + tuple(range(4444, 4464))),
           "a log descriptor flipping between a file and a FIFO: no block, only the regular file's lines",
           json.dumps(g)[:300] if g else "not listed")
    g = listed.get(hp["huge"].pid)
    record("5.6", g is not None and g.get("frame") == 1000,
           "a 64 GiB sparse log: the scanner skips to its end and reads the last lines only",
           json.dumps(g)[:300] if g else "not listed")
    reads = rchar(daemon.pid) - rchar0
    record("5.7", 0 <= reads < 64 << 20, "the daemon's reads stay bounded while the hostile processes run",
           f"rchar grew by {reads / 1e6:.1f} MB in {snap.get('t', 0) - t_poll0:.0f} s")
    alive = daemon.poll() is None and snap.get("t", 0) - t_poll0 >= 8 and frame1 > frame0
    record("5.8", alive, "the poll loop keeps running and game 1's counters keep advancing (the scan is not blocked)",
           f"snapshot t advanced {snap.get('t', 0) - t_poll0:.1f} s, poll_ms={snap.get('poll_ms')}, "
           f"game1 frame {frame0}->{frame1}")

    # exec: listed while it is the fake game; after it execs `sleep` (no layer) it must not stay listed as the game
    pe = hp["exec"]
    before = wait_for(lambda: game(pe.pid), 15)
    with open(os.path.join(hd, "exec", "go-exec"), "w") as f:
        f.write("go\n")
    after_exec = wait_for(lambda: open(f"/proc/{pe.pid}/comm").read().strip() == "sleep", 10)
    stale = wait_for(lambda: (lambda g: None if g and g.get("exe") != "sleep" else True)(game(pe.pid)), 15)
    g = game(pe.pid)
    record("5.9", bool(before) and bool(after_exec) and bool(stale) and g is None,
           "a game that execs a program without the layer is no longer listed as the game it was",
           f"before={json.dumps(before)[:160] if before else None} after={json.dumps(g)[:200] if g else None}")

    # an exec of the same program: the path of the executable does not change, the log descriptor does (the layer's
    # is close-on-exec, as this fake's is) and the new image logs to another file, as the layer does a second later
    pr = hp["reexec"]
    old = wait_for(lambda: (lambda g: g if g and isinstance(g.get("frame"), int) else None)(game(pr.pid)), 15)
    with open(os.path.join(hd, "reexec", "go-exec"), "w") as f:
        f.write("go\n")
    new = wait_for(lambda: (lambda g: g if g and isinstance(g.get("frame"), int) and g["frame"] >= 333000 else None)(
        game(pr.pid)), 20)
    record("5.12", bool(old) and old.get("frame", 0) < 333000 and bool(new) and pr.poll() is None,
           "a game that execs its own program again is followed into its new log (no frozen numbers)",
           f"before={json.dumps(old)[:160] if old else None} after={json.dumps(game(pr.pid))[:160]}")

    pid_reuse(hd, henv, hostile)

    for p in hp.values():
        stop(p, signal.SIGKILL)
    time.sleep(3)
    fds1 = len(daemon_fd_links(daemon.pid))
    record("5.11", fds1 <= fds0 + 2, "the daemon's descriptors are released when the hostile processes exit",
           f"fds before={fds0} after={fds1}")


def pid_reuse(hd: str, henv: list, hostile: str) -> None:
    """A game exits and a new process gets its pid between two polls: the old game's stats must not carry over."""
    pidat = "/tmp/pidat"
    if not os.path.exists(pidat):
        r = sh(["gcc", "-O1", "-o", pidat, os.path.join(PREFIX, "tests/e2e/pidat.c")], check=False)
        if r.returncode != 0:
            record("5.10", None, "pid reuse", f"pidat did not build: {r.stderr[:200]}")
            return
    sub = os.path.join(hd, "reuse")
    os.makedirs(sub, exist_ok=True)
    os.chown(sub, 1001, 1001)
    a = spawn("reuse-a", user_cmd("gamer", ["python3", hostile, "fake", sub, "111000"], henv))
    first = wait_for(lambda: (lambda g: g if g and isinstance(g.get("frame"), int) else None)(game(a.pid)), 20)
    pid = a.pid
    stop(a, signal.SIGKILL)               # reaped here: the pid is free
    # output to a file, not a pipe: the new process inherits it and would hold a pipe open for as long as it runs
    with open(os.path.join(OUT, "reuse-b.out"), "w+") as f:
        rc = subprocess.run([pidat, str(pid)] + user_cmd("gamer", ["python3", hostile, "fake", sub, "222000"], henv),
                            stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=30).returncode
        f.seek(0)
        said = f.read()
    if rc != 0:
        record("5.10", None, "pid reuse", f"could not start a process at pid {pid}: {said.strip()[:200]}")
        return
    try:
        # the new process is not this script's child (pidat exited), so it is ended by pid below
        newer = wait_for(lambda: (lambda g: g if g and isinstance(g.get("frame"), int) and g["frame"] >= 222000
                                  else None)(game(pid)), 20)
        seen_old = False
        for _ in range(6):
            g = game(pid)
            if g and isinstance(g.get("frame"), int) and g["frame"] < 222000:
                seen_old = True
            time.sleep(0.5)
        record("5.10", bool(first) and bool(newer) and not seen_old,
               "pid reuse: a new process at a finished game's pid is followed afresh (its own log, not the old one)",
               f"pid={pid} old={json.dumps(first)[:120] if first else None} new={json.dumps(newer)[:120] if newer else None}")
    finally:
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass


def unit_tests() -> None:
    """meat3's unit tests on Linux, as root and as an ordinary user (Linux-only paths such as O_PATH run here)."""
    log("== unit tests on Linux")
    for user in ("gamer", "root"):
        if user == "root":
            r = subprocess.run(["python3", "-B", "-m", "unittest", "discover", "-s", "tests"], cwd=PREFIX,
                               capture_output=True, text=True, timeout=900,
                               env={"PATH": PATH, "HOME": "/root", "LANG": "C.UTF-8"})
        else:
            r = subprocess.run(user_cmd(user, ["bash", "-c", f"cd {PREFIX} && python3 -B -m unittest discover -s tests"]),
                               capture_output=True, text=True, timeout=900)
        with open(os.path.join(OUT, f"unittest-{user}.txt"), "w") as f:
            f.write(r.stdout + r.stderr)
        tail = [ln for ln in (r.stdout + r.stderr).splitlines() if ln.startswith(("Ran ", "OK", "FAILED"))]
        record(f"8.{1 if user == 'gamer' else 2}", r.returncode == 0,
               f"python3 -m unittest discover -s tests on Linux as {user}", " ".join(tail))


if __name__ == "__main__":
    sys.exit(main())
