"""Launch options and session file for Wendy's Double Baconator (the WDB Vulkan layer), Qt-free.

The layer stays inert until a process has WDB_ENABLE=1 in its environment, and reads its settings from the
file named by WDB_CONFIG, which meat3d renders to /tmp/meat3/wdb.conf (visible inside Steam's container). So
the launch line never changes when a setting does. This module hands out that line (built in
meat3.core.baconator, the same one the daemon reports) and writes the optional session-wide environment file ("In every listed game"); it mirrors meat3.osd.mangohud and reuses its atomic
writer.
"""
from __future__ import annotations

import os
from pathlib import Path

# The launch line and its path check live in core, so the daemon's baconator_get and this helper cannot differ.
from meat3.core.baconator import CONFIG_FILE as DEFAULT_CONFIG_FILE
from meat3.core.baconator import check_config_path, launch_options  # noqa: F401 (part of this module's API)
from meat3.osd.mangohud import write_config


def env_file() -> Path:
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return Path(base) / "environment.d" / "90-meat3-baconator.conf"


def global_enabled() -> bool:
    return env_file().exists()


def set_global(enabled: bool, config_file: str = DEFAULT_CONFIG_FILE) -> Path:
    """Put WDB_ENABLE=1 and WDB_CONFIG into the session environment (systemd environment.d, read at login), or
    remove the file. Callers refuse `enabled` while the games list is empty: without a process list the layer
    would load into every Vulkan program of the session."""
    p = env_file()
    if not enabled:
        try:
            p.unlink()
        except FileNotFoundError:
            pass
        return p
    cfg = check_config_path(config_file)
    write_config(str(p), "# written by meat3 (Wendy's Double Baconator > In every listed game); delete this file to undo\n"
                         f"WDB_ENABLE=1\nWDB_CONFIG={cfg}\n")
    return p


def drop_if_unlisted(settings: object) -> bool:
    """After a change the daemon accepted: remove the session file when the games list it now holds is empty,
    since WDB_ENABLE=1 for the whole session with no process list loads the layer into every Vulkan program.
    True when the file was removed. The GUI and the CLI both call this, so neither can leave that state behind."""
    if not isinstance(settings, dict) or "games" not in settings or settings.get("games"):
        return False
    if not global_enabled():
        return False
    set_global(False)
    return True


# ----------------------------------------------------------------------------- the master switch and the session
# The first switch-on writes the session file (when a games list exists) and tries to give the RUNNING session the two
# variables too, so no re-login is needed where systemd allows it. What already runs keeps its environment: Steam
# (and every game it starts) must be restarted to see them; a terminal opened before needs a re-login.
SESSION_VARS = ("WDB_ENABLE", "WDB_CONFIG")


def _run(argv: list, **kw):
    import subprocess
    return subprocess.run(argv, capture_output=True, text=True, timeout=5, **kw)


def steam_has_vars(config_file: str = DEFAULT_CONFIG_FILE, proc: str = "/proc", uid=None) -> "bool | None":
    """Whether this user's running Steam client was started with WDB_ENABLE=1 and this WDB_CONFIG (what the games it
    starts inherit); None when no Steam client of this user is running (or /proc cannot tell)."""
    uid = os.getuid() if uid is None else uid
    want = {b"WDB_ENABLE=1", b"WDB_CONFIG=" + config_file.encode()}
    found = None
    try:
        pids = [d for d in os.listdir(proc) if d.isdigit()]
    except OSError:
        return None
    for pid in pids:
        try:
            if os.stat(f"{proc}/{pid}").st_uid != uid:
                continue
            with open(f"{proc}/{pid}/comm", "rb") as f:
                if f.read().strip() != b"steam":
                    continue
            with open(f"{proc}/{pid}/environ", "rb") as f:
                env = set(f.read(1 << 20).split(b"\0"))
        except OSError:
            continue
        if want <= env:
            return True
        found = False
    return found


def session_state(config_file: str = DEFAULT_CONFIG_FILE, run=_run, environ=None, steam=None) -> dict:
    """{"file": session file present, "systemd": the user's systemd manager has both variables (what programs the
    desktop starts from now on get), "this_process": this program itself was started with them, "steam": the running
    Steam client has them (None: Steam is not running)}."""
    environ = os.environ if environ is None else environ
    want = {"WDB_ENABLE": "1", "WDB_CONFIG": config_file}
    systemd = False
    try:
        r = run(["systemctl", "--user", "show-environment"])
        if r.returncode == 0:
            got = dict(ln.split("=", 1) for ln in (r.stdout or "").splitlines() if "=" in ln)
            systemd = all(got.get(k) == v for k, v in want.items())
    except (OSError, ValueError, Exception):     # no systemctl, no user manager, a timeout
        systemd = False
    if steam is None:
        try:
            steam = steam_has_vars(config_file)
        except Exception:
            steam = None
    return {"file": global_enabled(), "systemd": systemd,
            "this_process": all(environ.get(k) == v for k, v in want.items()), "steam": steam}


def apply_to_session(config_file: str = DEFAULT_CONFIG_FILE, run=_run) -> list:
    """Put WDB_ENABLE=1 and WDB_CONFIG into the running user session: the systemd user manager and the D-Bus
    activation environment. Returns which of "systemd", "dbus" took it (an empty list: neither is there)."""
    cfg = check_config_path(config_file)
    done = []
    try:
        if run(["systemctl", "--user", "set-environment", "WDB_ENABLE=1", f"WDB_CONFIG={cfg}"]).returncode == 0:
            done.append("systemd")
    except (OSError, Exception):
        pass
    try:
        env = dict(os.environ, WDB_ENABLE="1", WDB_CONFIG=cfg)
        if run(["dbus-update-activation-environment", "--systemd", *SESSION_VARS], env=env).returncode == 0:
            done.append("dbus")
    except (OSError, Exception):
        pass
    return done


def session_advice(state: dict, applied: list, games: bool = True) -> str:
    """One plain sentence on what still needs a restart for listed games to get the layer; "" when nothing does."""
    if not games:
        return ("No games list yet, so no game gets the layer: add games (meat3-baconator add-game, or the Games list "
                "in the app); the switch never loads it into anything else.")
    if state.get("steam") is True:
        return ""                               # Steam has them: every game it starts gets them
    if state.get("steam") is False and (state.get("systemd") or applied or state.get("file")):
        return "Restart Steam (quit it fully, then start it again) so the games it starts get the layer."
    if state.get("this_process") and state.get("systemd"):
        return ""
    if state.get("systemd") or applied:
        return ("Restart Steam (quit it fully, then start it again) so the games it starts get the layer; programs "
                "started from a terminal opened before now need a log out and back in.")
    if state.get("file"):
        return "Log out and back in (or reboot) so Steam and its games get the layer."
    return "The session file is not written: run meat3-baconator session on, then log out and back in."
