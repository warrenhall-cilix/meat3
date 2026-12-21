"""meat3-fg: the Steam launch wrapper for frame generation.  Launch option: meat3-fg %command%

The game must always start: any problem or exception falls back to running the plain command."""
from __future__ import annotations

import datetime
import glob
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading

from meat3.core import dlss, framegen as core, kwinrule, mvfetch, mvkit, steamcmd, winecursor
from meat3.core.baconator import sysfs_gpus
from meat3.core.framegen import BRIDGE, HELPER_DIR, KWIN_SCRIPT, LAYER_DIR, VIEWER, XPASS

SHM_PATH = "/dev/shm/wdb-fgb"       # the bridge's frame buffer; removed at the end if it is still there
KWIN_NAME = "wdbfgh"
RESTART_PAUSE = 1.0                 # seconds between helper runs


def _now() -> str:
    return datetime.datetime.now().astimezone().isoformat(timespec="seconds")


def write_last(doc: dict) -> None:
    try:
        d = core.state_dir()
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "fg-last.json"), "w", encoding="utf-8") as f:
            json.dump(doc, f, indent=1)
    except OSError as e:
        print(f"meat3-fg: cannot write fg-last.json: {e}", file=sys.stderr)


def _ks(output: str, policy: str) -> bool:
    try:
        r = subprocess.run(["kscreen-doctor", f"output.{output}.vrrpolicy.{policy}"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=10)
        return r.returncode == 0
    except Exception as e:  # never fatal
        print(f"meat3-fg: warning: kscreen-doctor failed: {e}", file=sys.stderr)
        return False


def display_output(output: str) -> dict:
    """kscreen-doctor's record of that output, or of the main one when no name is given; {} when it cannot be read."""
    try:
        r = subprocess.run(["kscreen-doctor", "-j"], capture_output=True, text=True, timeout=5)
        if r.returncode != 0:
            return {}
        outs = [o for o in json.loads(r.stdout).get("outputs", []) if isinstance(o, dict)]
    except Exception:
        return {}
    pick = next((o for o in outs if output and o.get("name") == output), None)
    if pick is None:
        en = [o for o in outs if o.get("enabled")]
        prio = sorted((o for o in en if isinstance(o.get("priority"), (int, float)) and o["priority"] > 0),
                      key=lambda o: o["priority"])
        pick = prio[0] if prio else (en[0] if en else None)
    return pick or {}


def display_refresh(output: str) -> float:
    """The current refresh rate (Hz) of the output, or 0.0; MEAT3_FG_REFRESH overrides (for tests)."""
    env = os.environ.get("MEAT3_FG_REFRESH", "").strip()
    if env:
        try:
            return float(env)
        except ValueError:
            pass
    try:
        pick = display_output(output)
        mode = next(m for m in pick.get("modes", []) if m.get("id") == pick.get("currentModeId"))
        hz = float(mode["refreshRate"])
        return hz if hz > 0 else 0.0
    except Exception:
        return 0.0


def osd_prepare() -> None:
    """Create the folder of the OSD text file (the file lives in /tmp, which Steam's container shares)."""
    try:
        os.makedirs(os.path.dirname(core.fg_osd_file()), mode=0o700, exist_ok=True)
    except OSError as e:
        print(f"meat3-fg: warning: cannot create the OSD folder: {e}", file=sys.stderr)


def osd_cleanup() -> None:
    try:
        os.unlink(core.fg_osd_file())
    except OSError:
        pass


VRR_POLICY = {0: "never", 1: "always", 2: "automatic"}


def vrr_set(s: dict):
    """Switch VRR off; (output, policy to put back) when it was switched, else None. With VRR on KWin repaints the monitor only when
    the game draws, so generated frames are made and never shown (measured 2026-12-19: 165 shown/s fell to the game's 60)."""
    if not (s.get("vrr_off") and shutil.which("kscreen-doctor")):
        return None
    o = display_output(s.get("output", ""))
    name, before = o.get("name") or s.get("output", ""), VRR_POLICY.get(o.get("vrrPolicy"), "automatic")
    if not name:
        print("meat3-fg: warning: no monitor found to turn VRR off on", file=sys.stderr)
        return None
    if before == "never":
        return None
    if not _ks(name, "never"):
        print("meat3-fg: warning: could not turn VRR off", file=sys.stderr)
        return None
    return name, before


def vrr_restore(was) -> None:
    if not _ks(*was):
        print("meat3-fg: warning: could not restore VRR", file=sys.stderr)


def remove_stale_socket() -> None:
    path = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/run/user/%d" % os.getuid()), "wdb-tw.sock")
    if not os.path.exists(path):
        return
    c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        c.settimeout(1)
        c.connect(path)
        return                      # something listens: leave it
    except OSError:
        pass
    finally:
        c.close()
    try:
        os.unlink(path)
    except OSError:
        pass


def kwin_above(warn) -> bool:
    """Hold the generator's window (AMD's helper or the built-in viewer) above a fullscreen game; True when the script was loaded."""
    try:    # the window rule; left in place afterwards (it matches nothing else)
        kwinrule.install()
    except Exception as e:
        warn(f"KWin window rule not installed, the picture may sit behind the game: {e}")
    try:
        if os.path.isfile(KWIN_SCRIPT) and shutil.which("qdbus6"):
            r = subprocess.run(["qdbus6", "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting.loadScript",
                                KWIN_SCRIPT, KWIN_NAME], capture_output=True, text=True, timeout=10)
            sid = str(getattr(r, "stdout", "") or "").strip()
            if r.returncode == 0 and sid.isdigit():
                subprocess.run(["qdbus6", "org.kde.KWin", f"/Scripting/Script{sid}", "org.kde.kwin.Script.run"],
                               capture_output=True, text=True, timeout=10)
                return True
            warn("KWin script not loaded")
    except Exception as e:
        warn(f"KWin script not loaded: {e}")
    return False


def kwin_unload() -> None:
    try:
        subprocess.run(["qdbus6", "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting.unloadScript", KWIN_NAME],
                       capture_output=True, text=True, timeout=10)
    except Exception as e:
        _warn(f"KWin script not unloaded: {e}")


def place_game_window(s: dict) -> None:
    """Deliberately a no-op: window placement is done on Wayland later (X11 tools are not supported)."""


def _stop(p, secs: float = 3.0) -> None:
    try:
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=secs)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
    except Exception:
        pass


def _prefix_dir() -> str:
    return os.path.join(core.state_dir(), "fghelper-prefix")


def _stop_group(p, secs: float = 5.0) -> None:
    """Terminate a process and its group (Proton starts children)."""
    try:
        if p.poll() is None:
            try:
                os.killpg(p.pid, signal.SIGTERM)
            except Exception:
                p.terminate()
            try:
                p.wait(timeout=secs)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except Exception:
                    p.kill()
                p.wait()
    except Exception:
        pass


def _warn(msg: str) -> None:
    print("meat3-fg: warning: " + msg, file=sys.stderr)


class AmdSession:
    """The AMD generator's processes: bridge, helper (restarted), xpass, the KWin script."""

    def __init__(self, p: dict, base_env: dict):
        self.p, self.base_env = p, base_env
        self.bridge = self.xpass = self.helper = None
        self.kwin = False
        self.stop = threading.Event()
        self.thread = None
        self.warnings = []

    def _log(self, name: str):
        return open(os.path.join(core.state_dir(), name), "ab")

    def start(self) -> None:
        os.makedirs(core.state_dir(), exist_ok=True)
        log = self._log("fg-bridge.log")
        try:
            self.bridge = subprocess.Popen(self.p["bridge_cmd"], env=self.base_env, stdout=log, stderr=log)
        finally:
            log.close()
        try:
            if os.path.isfile(XPASS) and os.access(XPASS, os.X_OK):
                self.xpass = subprocess.Popen([XPASS, "--class", "fghelper", "--watch", "0"], env=self.base_env,
                                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception as e:
            self._w(f"xpass not started: {e}")
        self.kwin = kwin_above(self._w)
        self.thread = threading.Thread(target=self._loop, name="fg-helper", daemon=True)
        self.thread.start()

    def _w(self, msg: str) -> None:
        self.warnings.append(msg)
        _warn(msg)

    def _loop(self) -> None:
        env = core.helper_base_env(self.base_env)
        env.update(self.p["helper_env"])
        try:        # Proton does not create the folder of its prefix itself (seen 2026-12-14: FileNotFoundError on pfx.lock)
            os.makedirs(env["STEAM_COMPAT_DATA_PATH"], exist_ok=True)
            if self.p.get("helper_from"):
                core.link_helper(*self.p["helper_from"])
        except (KeyError, OSError) as e:
            self._w(f"helper folder: {e}")
            return
        while not self.stop.is_set() and self.bridge.poll() is None:
            try:
                log = self._log("fg-helper.log")
                try:
                    self.helper = subprocess.Popen(self.p["helper_cmd"], env=env, cwd=self.p["helper_dir"], stdout=log,
                                                   stderr=log, start_new_session=True)
                finally:
                    log.close()
            except Exception as e:
                self._w(f"helper not started: {e}")
                return
            rc = self.helper.wait()  # exit code 3: the game's buffers changed; it is simply started again
            if rc == 4:              # the helper refuses to run without AMD's trained model: restarting cannot help
                self._w("AMD's trained model is not available (amdxcffx64.dll missing?): no frame generation this session")
                _notify("AMD's FSR 4 model could not be loaded. The game runs on without generated frames.")
                return
            if self.stop.wait(RESTART_PAUSE):
                break

    def close(self) -> None:
        self.stop.set()
        if self.helper is not None:
            _stop_group(self.helper)
        if self.thread is not None:
            self.thread.join(timeout=10)
            if self.helper is not None:     # one that was started while stopping
                _stop_group(self.helper)
        for pr in (self.bridge, self.xpass):
            if pr is not None:
                _stop(pr)
        if self.kwin:
            kwin_unload()
        try:
            if os.path.lexists(SHM_PATH):
                os.unlink(SHM_PATH)
        except OSError as e:
            _warn(f"cannot remove {SHM_PATH}: {e}")


def plan(s: dict) -> dict:
    """Everything the launch needs, without starting anything."""
    gpus = sysfs_gpus()
    fg_pci, game_pci, problems = core.choose_cards(s, gpus)
    amd = s.get("generator") == "amd" and bool(s.get("use_mv"))
    proton = core.find_proton(os.environ) if amd else ""
    model = core.find_model(os.environ, proton, HELPER_DIR, _prefix_dir()) if amd else ""
    problems = list(core.preflight(s, gpus=gpus, viewer=VIEWER, layer_dir=LAYER_DIR, dlss_dir=dlss.dlss_dir(),
                                   bridge=BRIDGE, helper_dir=HELPER_DIR, prefix_dir=_prefix_dir(), proton_dir=proton,
                                   model=model))
    refresh = display_refresh(s.get("output", "")) if s.get("cap_to_refresh") else 0.0
    cap = core.fps_cap(dict(s, generator="amd" if amd else s.get("generator")), refresh)
    osd = core.fg_osd_file() if s.get("osd_generated") else ""
    plan_ = {"problems": problems, "fg_pci": fg_pci, "game_pci": game_pci, "env": {}, "viewer_cmd": [],
             "generator": "amd" if amd else "builtin", "fps_cap": cap, "refresh_hz": refresh}
    if problems:
        return plan_
    cards = {g["pci"]: g for g in gpus}
    disc = sorted(g["pci"] for g in gpus if not g.get("integrated"))
    fg_name, game_name = cards[fg_pci].get("name", ""), cards[game_pci].get("name", "")
    plan_["env"] = core.game_env(s, fg_pci, game_pci, layer_dir=LAYER_DIR,
                                 gpu_name_filter=steamcmd.name_filter(gpus, game_pci, steamcmd.vulkan_names()),
                                 rocr_index=disc.index(game_pci) if game_pci in disc else None, lll_dir=None,
                                 fps_cap=cap, gpu_uuid=steamcmd.vulkan_uuids().get(game_pci, ""),
                                 dxvk_config=os.environ.get("DXVK_CONFIG", ""),
                                 pin=os.environ.get("MEAT3_FG_LAYERED") == "1")
    if amd:
        del plan_["viewer_cmd"]
        run_dir = core.helper_run_dir(HELPER_DIR, model)
        plan_.update(bridge_cmd=core.bridge_argv(fg_pci, bridge=BRIDGE), helper_dir=run_dir, helper_from=(HELPER_DIR, model, run_dir),
                     helper_cmd=core.helper_argv(proton, helper_dir=run_dir, osd_file=osd),
                     helper_env=core.helper_env(fg_pci, prefix_dir=_prefix_dir(), base_env=os.environ))
        if os.environ.get("MEAT3_FG_OSD_ON_HELPER") != "0":      # MangoHud after generation, not before it; "0" turns it off
            osd_helper, osd_game = core.osd_on_helper(os.environ)
            if osd_helper:
                plan_["helper_env"].pop("DISABLE_MANGOHUD", None)    # the Vulkan loader looks at its presence, not its value
                plan_["helper_env"].update(osd_helper)
                plan_["env"].update(osd_game)
        return plan_
    plan_["viewer_cmd"] = core.viewer_argv(s, fg_pci, viewer=VIEWER, display=0, follow_title=s.get("title", ""), osd_file=osd)
    return plan_


def _busy() -> bool:
    """Another game's frame generation is running (one viewer, one bridge, one socket)."""
    for p in glob.glob("/proc/[0-9]*/comm"):
        try:
            with open(p) as f:
                if f.read().strip() in ("twviewer", "fgbridge"):
                    return True
        except OSError:
            pass
    return False


def prepare(cmd: list) -> tuple:
    """(command, environment, the game has motion vectors) for launch(). _Problems when this game has to start without us."""
    p = steamcmd.parse(cmd)
    if p is None:
        if any(os.path.basename(a) == "_v2-entry-point" for a in cmd):
            raise _Problems(["only Windows games that start through Proton are supported"])
        return cmd, dict(os.environ), True
    why = steamcmd.cheat_protection(os.environ.get("SteamAppId", ""), p["game"])
    if why:
        raise _Problems([why])
    motion = steamcmd.has_motion_vectors(p["game"])
    app = os.environ.get("SteamAppId", "")
    layered = False
    if not motion and os.environ.get("MEAT3_FG_WITHOUT_MOTION") != "1":     # the tester's rule, 2026-12-19; the variable is for tests
        why = mvkit.problem(app, p["game"])
        if why:
            raise _Problems([why])
        layered = motion = True
    if _busy():
        raise _Problems(["frame generation is already running for another game"])
    env = steamcmd.game_environment(os.environ)
    if layered:
        how = mvkit.recipe(app, p["game"])
        p["pre"] += mvkit.wrap(app, p["game"], core.data_dir(), how.get("cwd") or os.getcwd())
        if how:
            p["game"], p["rest"] = how["game"], how["args"] + p["rest"]
            env.update(how["env"])
        if how.get("pin", True):
            env["MEAT3_FG_LAYERED"] = "1"
    return steamcmd.without_container(p), env, motion


def _notify(text: str, title: str = "Frame generation is off") -> None:
    if shutil.which("notify-send"):
        try:
            subprocess.run(["notify-send", title, text], timeout=5,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass


def _settings(motion: bool = True) -> dict:
    s = core.for_game(core.load()[0], os.environ.get("SteamAppId", ""))
    return s if motion else core.without_motion(s)


def _cursor(app_id: str, game_over) -> None:
    try:
        winecursor.run(app_id, game_over, os.path.join(core.state_dir(), "fg-cursor.log"))
    except Exception as e:      # cosmetic: never a reason to touch the game
        _warn(f"cursor helper: {e}")


def launch(cmd: list, motion: bool = True) -> int:
    s = _settings(motion)
    p = plan(s)
    if p["problems"]:
        raise _Problems(p["problems"])
    env = dict(os.environ)
    env.update(p["env"])
    game_cmd = list(cmd) + core.game_args(s)
    venv = {k: v for k, v in os.environ.items() if k not in core.VIEWER_ENV_DROP}
    remove_stale_socket()
    if s.get("osd_generated"):
        osd_prepare()
    vrr = vrr_set(dict(s, vrr_off=True))     # always, whatever the setting says: with VRR on neither generator gets its frames shown
    viewer = game = None
    amd = None
    above = False
    cursor = None
    game_over = threading.Event()
    if p["generator"] == "builtin":
        osd_viewer, osd_game = core.osd_on_viewer(os.environ, core.fg_osd_file() if s.get("osd_generated") else "")
        venv.update(osd_viewer)
        env.update(osd_game)
    old = {}
    code = 1
    fg_problems = []
    try:
        os.makedirs(core.state_dir(), exist_ok=True)
        if p["generator"] == "amd":
            amd = AmdSession(p, venv)
            amd.start()
        else:
            above = kwin_above(lambda m: (fg_problems.append(m), _warn(m)))
            log = open(os.path.join(core.state_dir(), "fg-viewer.log"), "ab")
            try:
                viewer = subprocess.Popen(p["viewer_cmd"], env=venv, stdout=log, stderr=log)
            finally:
                log.close()
        place_game_window(s)
        game = subprocess.Popen(game_cmd, env=env)
        cursor = threading.Thread(target=_cursor, args=(env.get("SteamAppId", ""), game_over), name="fg-cursor", daemon=True)
        cursor.start()

        def fwd(sig, _frm):
            try:
                game.send_signal(sig)
            except Exception:
                pass
        for sig in (signal.SIGTERM, signal.SIGINT):
            old[sig] = signal.signal(sig, fwd)
        code = game.wait()
    finally:
        game_over.set()
        if cursor is not None:
            cursor.join(timeout=8)
        # What went wrong with the generator while the game ran: the game is never stopped for it, but the record says so.
        if viewer is not None:
            if viewer.poll() is not None:
                fg_problems.append(f"the frame generation viewer ended before the game did (exit {viewer.returncode})")
            _stop(viewer)
        if above:
            kwin_unload()
        if amd is not None:
            if amd.bridge is not None and amd.bridge.poll() is not None:
                fg_problems.append(f"the frame bridge ended before the game did (exit {amd.bridge.returncode})")
            amd.close()
            fg_problems.extend(amd.warnings)
        if s.get("osd_generated"):
            osd_cleanup()
        if vrr:
            # restore must not be cut short by a second signal
            for sig in (signal.SIGTERM, signal.SIGINT):
                old.setdefault(sig, signal.signal(sig, signal.SIG_IGN))
            vrr_restore(vrr)
        for sig, h in old.items():
            signal.signal(sig, h)
    write_last({"ok": not fg_problems, "problems": fg_problems, "time": _now(), "fg_pci": p["fg_pci"], "game_pci": p["game_pci"],
                "mult": s["mult"], "generator": p["generator"], "fps_cap": p.get("fps_cap", 0),
                "refresh_hz": p.get("refresh_hz", 0.0), "exit": code})
    return code


class _Problems(Exception):
    def __init__(self, problems):
        super().__init__("; ".join(problems))
        self.problems = problems


def _plain(cmd: list):
    os.execvp(cmd[0], cmd)


def motion_cmd(argv: list) -> int:
    """meat3-fg motion [status | install [--dest DIR] [--from ZIP] | remove [--dest DIR]]"""
    act, opts = (argv[0] if argv else "status"), argv[1:]
    given = dict(zip(opts[::2], opts[1::2]))
    if act not in ("status", "install", "remove") or len(opts) % 2 or set(given) - {"--dest", "--from"}:
        print("usage: meat3-fg " + motion_cmd.__doc__[len("meat3-fg "):], file=sys.stderr)
        return 2
    if act == "status":
        todo = mvkit.missing()
        print("\n".join(todo) if todo else f"ready: {mvkit.kit_dir()}")
        return 1 if todo else 0
    dest = os.path.abspath(given.get("--dest") or mvkit.user_kit())
    if act == "remove":
        mvfetch.remove(dest)
        return 0
    if mvfetch.installed(dest):
        print(f"motion data files: already there ({dest})")
        return 0
    print(f"motion data files: d4r {mvfetch.VERSION} (GPL-3.0) from {given.get('--from') or mvfetch.URL}, {mvfetch.SIZE_TEXT}", flush=True)
    why = mvfetch.install(dest, source=given.get("--from", ""))
    print(f"motion data files: NOT installed: {why}" if why else f"motion data files: installed in {dest}")
    return 1 if why else 0


def main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv[:1] == ["motion"]:
        return motion_cmd(argv[1:])
    if argv[:1] == ["doctor"]:
        try:
            s = _settings()
            problems = plan(s)["problems"]
            amd = s.get("generator") == "amd" and bool(s.get("use_mv"))
            if core.INSTALL in problems:
                problems += [f"(missing: {p})" for p in core.missing_parts(amd)]
            if s.get("use_mv"):
                problems += [f"for games that need meat3's motion data files: {t}" for t in mvkit.missing()]
        except Exception as e:
            problems = [f"error: {e}"]
        print("\n".join(problems) if problems else "ready")
        return 1 if problems else 0
    if argv[:1] == ["kwin-rule"]:
        act = argv[1] if len(argv) > 1 else "status"
        if act not in ("install", "remove", "status"):
            print("usage: meat3-fg kwin-rule [install|remove|status]\n"
              "       meat3-fg motion [status|install|remove]", file=sys.stderr)
            return 2
        try:
            if act != "status":
                getattr(kwinrule, act)()
            print(f"{kwinrule.status()}: {kwinrule.path()}")
            return 0
        except Exception as e:
            print(f"meat3-fg: kwin-rule {act}: {e}", file=sys.stderr)
            return 1
    dry = False
    if argv[:1] == ["--dry-run"]:
        dry, argv = True, argv[1:]
    if argv[:1] == ["--"]:
        argv = argv[1:]
    if not argv:
        print("usage: meat3-fg [--dry-run] [--] CMD [ARGS...] | meat3-fg doctor | meat3-fg kwin-rule [install|remove|status]\n"
              "       meat3-fg motion [status|install|remove]", file=sys.stderr)
        return 2
    cwd = os.environ.get("MEAT3_CWD")
    if cwd and os.path.isdir(cwd):
        os.chdir(cwd)               # the launcher script cd's into the library; the game keeps Steam's directory
    given = dict(os.environ)
    try:
        if dry:
            cmd, env, motion = prepare(argv)
            os.environ.clear()
            os.environ.update(env)
            s = _settings(motion)
            p = plan(s)
            doc = {"problems": p["problems"], "env": p["env"], "game_cmd": cmd + core.game_args(s),
                   "generator": p["generator"], "fps_cap": p.get("fps_cap", 0), "refresh_hz": p.get("refresh_hz", 0.0)}
            if p["generator"] == "amd":
                doc.update({k: p.get(k, []) for k in ("bridge_cmd", "helper_cmd", "helper_env")})
            else:
                doc["viewer_cmd"] = p["viewer_cmd"]
            print(json.dumps(doc, indent=1))
            return 0
        if _settings().get("enabled"):
            cmd, env, motion = prepare(argv)
            os.environ.clear()
            os.environ.update(env)
            if steamcmd.cards_with_same_id(env.get("STEAM_COMPAT_DATA_PATH", "")):
                _warn("two cards share one ID in this game's Proton folder: a DX12 game may run on the wrong card")
                _notify("This game's Proton folder mixes up your two cards, so it may run on the wrong one and slower.", "Frame generation")
            return launch(cmd, motion)
    except Exception as e:
        problems = getattr(e, "problems", None) or [f"{type(e).__name__}: {e}"]
        if dry:                         # a dry run never starts anything
            print(json.dumps({"problems": problems}, indent=1))
            return 0
        print("meat3-fg: frame generation off, starting the game plainly: " + "; ".join(problems), file=sys.stderr)
        write_last({"ok": False, "problems": problems, "time": _now()})
        os.environ.clear()
        os.environ.update(given)        # the game gets exactly what Steam gave
        _notify("; ".join(problems) + ". Starting the normal game.")
    _plain(argv)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
