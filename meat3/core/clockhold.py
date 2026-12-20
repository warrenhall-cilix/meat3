"""Hold both cards' clocks up while Wendy's Double Baconator is on (wdb/docs/stage2b DECISIONS ruling 52).

Under alternate frames each card idles part of every frame period, and amdgpu's power management then drops its core
clock (measured on an RX 9070 XT: 3050 to 2540 MHz at 69 per cent busy), which costs the same in time per frame. The
layer cannot change a card's power policy; meat3d, as root, can. With the Baconator's "Hold GPU clocks while active"
option (baconator.hold_clocks, off by default) and the master switch On, the daemon sets each card of the pair to the
amdgpu performance level "high" and puts back exactly what was there when the hold ends.

Why "high" and nothing else (docs/baconator.md "Hold GPU clocks"): the kernel documents
power_dpm_force_performance_level "high" as forcing the clocks to their highest levels, which is the one thing wanted
here, and the power and thermal limits still apply. The profile_* levels are for profiling: they also switch off clock
and power gating, and profile_peak fixes clocks at a profiling peak, not the card's boost. A power profile
(pp_power_profile_mode COMPUTE or VR) only biases how quickly the firmware ramps, guarantees nothing at 69 per cent busy,
needs the "manual" level on some kernels, and since kernel 6.13 is a reference-counted mix of every client's workload
hints, so "what was there" cannot be put back exactly. One mechanism, not a setting.

Safety rules (the daemon's, as for fan control and power limits):
  * no caller names a file: the two control files are <sysfs>/bus/pci/devices/<pci>/power_dpm_force_performance_level
    for the pair's PCI addresses, which the daemon itself discovered; a write must resolve inside the sysfs root;
  * only cards of the pair, only AMD cards on the amdgpu driver, never an integrated GPU;
  * what was there is saved to STATE_FILE before the first write, so a crash or kill is put right on the next start
    (tmpfs /run: the driver resets the level at boot, so a record from an earlier boot is never applied); a level that
    cannot be read for the moment (a card in reset or runtime-suspended) keeps its record and is tried again;
  * one daemon at a time owns the hold (an flock on STATE_FILE.lock): a second instance never restores the first's;
  * a level someone changed while meat3 held it is theirs: logged and left, never fought;
  * a card in "manual" (hand-set clock masks a level change would wipe) or with meat3's clock pin is left alone, and
    the pin cannot be changed while the card is held (pin_change).
"""
from __future__ import annotations

import contextlib
import errno
import fcntl
import json
import os
import re
import threading
from typing import Callable, Optional

from . import baconator as bcn

LEVEL_FILE = "power_dpm_force_performance_level"
HOLD_LEVEL = "high"
LEVELS = ("auto", "low", "high", "manual", "profile_standard", "profile_min_sclk", "profile_min_mclk", "profile_peak")
STATE_FILE = "/run/meat3/clock_hold.json"     # tmpfs: cleared at boot, as the driver resets the level
SETTING = "hold_clocks"

_DPM_CUR_RE = re.compile(r"^\s*\S+:\s*(\d+(?:\.\d+)?)\s*([MG])hz\s*\*", re.I)


# ----------------------------------------------------------------------------- the pure decisions
def plan_hold(current: Optional[str]) -> tuple:
    """What to do with one card when a hold starts: ("write", HOLD_LEVEL) or ("skip", why)."""
    if current is None:
        return "skip", f"no {LEVEL_FILE} on this card"
    if current == HOLD_LEVEL:
        return "skip", "already at high (set outside meat3): left as it is"
    if current == "manual":
        return "skip", "performance level is manual (clocks set by hand): left alone"
    if current not in LEVELS:
        return "skip", f"unknown performance level {current[:32]!r}: left alone"
    return "write", HOLD_LEVEL


def plan_restore(saved: str, wrote: str, current: Optional[str]) -> tuple:
    """What to do with one held card when the hold ends: ("write", saved), ("none", why) when the level is already
    the saved one, or ("leave", why) when someone changed it meanwhile (or the control is gone)."""
    if current is None:
        return "leave", f"{LEVEL_FILE} gone: nothing restored"
    if current != wrote:
        if current == saved:
            return "none", f"already back at {saved}"
        return "leave", f"changed to {current[:32]} while meat3 held it at {wrote}: left as it is"
    if saved == wrote:
        return "none", f"was {saved} before: unchanged"
    return "write", saved


def wanted(section, gpus: list) -> tuple:
    """(cards, notes): the PCI addresses to hold for this raw `baconator` section and GPU inventory, and a note per
    pair card that is not eligible. Empty unless the switch is On, the option set and the pair usable."""
    on = bcn.switch_on(section) if isinstance(section, dict) and bcn.SWITCH_KEY in section else False
    s = bcn.normalise(section)
    if not (on and s.get(SETTING)):
        return [], {}
    p = bcn.pair(gpus, s)
    if not p.get("ok"):
        return [], {}
    by_pci = {g.get("pci"): g for g in gpus if isinstance(g, dict)}
    cards, notes = [], {}
    for pci in dict.fromkeys(x for x in (p.get("a"), p.get("b")) if x):
        why = ineligible(by_pci.get(pci))
        if why:
            notes[pci] = why
        else:
            cards.append(pci)
    return cards, notes


def ineligible(g: Optional[dict]) -> str:
    """Why a card may not be held ("" when it may)."""
    if not isinstance(g, dict) or not bcn._PCI_RE.fullmatch(str(g.get("pci") or "")):
        return "not in this machine"
    if g.get("vendor") != bcn.AMD_VENDOR:
        return "not an AMD card: left alone"
    if g.get("driver") != "amdgpu":
        return "not on the amdgpu driver: left alone"
    if g.get("integrated"):
        return "integrated GPU: left alone"
    return ""


def pair_cards(section, gpus: list) -> list:
    """The pair's cards whatever the option says (the page shows their level and clock either way)."""
    s = bcn.normalise(section)
    p = bcn.pair(gpus, s)
    return list(dict.fromkeys(x for x in (p.get("a"), p.get("b")) if x and bcn._PCI_RE.fullmatch(x)))


def current_mhz(text: Optional[str]) -> Optional[float]:
    """The current core clock from pp_dpm_sclk (the line marked '*')."""
    for line in (text or "").splitlines():
        m = _DPM_CUR_RE.match(line)
        if m:
            return float(m.group(1)) * (1000.0 if m.group(2).upper() == "G" else 1.0)
    return None


# ----------------------------------------------------------------------------- the daemon's side
class ClockHold:
    """The daemon's clock hold. Every method may run from the poll loop or a socket thread: one lock."""

    def __init__(self, sys_root: str = "/sys", state_path: str = STATE_FILE, log: Callable[[str], None] = print):
        self.sys_root = sys_root
        self.state_path = state_path
        self.log = log
        self.lock = threading.RLock()
        self.held: dict = {}          # pci -> {"saved": level before, "wrote": HOLD_LEVEL}  (mirrors STATE_FILE)
        self.notes: dict = {}         # pci -> one line for the status
        self.overridden: set = set()  # changed by someone while held: not taken again until the hold ends
        self.cards: list = []         # the pair's cards at the last reconcile (status rows)
        self.active = False           # the option set and the switch On at the last reconcile
        self.stopped = False          # release_all ran (the daemon stops), or another instance owns the hold
        self.foreign = False          # another meat3d owns the hold: this instance never touches it
        self._owner_fd = None         # the flock on state_path + ".lock" for this daemon's lifetime

    # -- files
    def _dev(self, pci: str) -> str:
        if not isinstance(pci, str) or not bcn._PCI_RE.fullmatch(pci):
            raise ValueError(f"not a PCI address: {str(pci)[:20]!r}")
        return os.path.join(self.sys_root, "bus", "pci", "devices", pci)

    def _read(self, pci: str, name: str) -> Optional[str]:
        try:
            with open(os.path.join(self._dev(pci), name), "rb") as f:
                return f.read(8192).decode("ascii", errors="replace").strip()
        except (OSError, ValueError):
            return None

    def level(self, pci: str) -> Optional[str]:
        return self._read(pci, LEVEL_FILE)

    def _level_now(self, pci: str) -> tuple:
        """(level, unreadable): level None with unreadable True when the file is there but a read failed for the
        moment (amdgpu answers EBUSY/EPERM while a card is in reset or suspended); None, False when it is gone."""
        try:
            with open(os.path.join(self._dev(pci), LEVEL_FILE), "rb") as f:
                return f.read(8192).decode("ascii", errors="replace").strip(), False
        except (FileNotFoundError, ValueError):
            return None, False
        except OSError as e:
            return None, e.errno != errno.ENODEV

    def _path_problem(self, pci: str) -> str:
        path = os.path.join(self._dev(pci), LEVEL_FILE)
        if not os.path.exists(path):
            return f"no {LEVEL_FILE} on this card (driver without power management?)"
        if not os.access(path, os.W_OK):
            return f"{LEVEL_FILE} is not writable (meat3d must run as root)"
        return ""

    def _write_level(self, pci: str, value: str) -> None:
        if value not in LEVELS:
            raise ValueError(f"not a performance level: {value[:32]!r}")
        path = os.path.join(self._dev(pci), LEVEL_FILE)
        root = os.path.realpath(self.sys_root)
        real = os.path.realpath(path)
        if not real.startswith(root + os.sep):
            raise PermissionError(errno.EPERM, f"refusing write outside {self.sys_root}: {path}")
        fd = os.open(real, os.O_WRONLY | os.O_TRUNC | getattr(os, "O_NOFOLLOW", 0))   # as `echo high >` does
        try:
            os.write(fd, (value + "\n").encode())      # one write() == one sysfs store()
        finally:
            os.close(fd)

    def _save(self) -> None:
        """STATE_FILE: what was there, for each card meat3 holds; removed when it holds none."""
        try:
            if not self.held:
                try:
                    os.unlink(self.state_path)
                except FileNotFoundError:
                    pass
                return
            os.makedirs(os.path.dirname(self.state_path), exist_ok=True)
            tmp = self.state_path + ".tmp"
            with open(tmp, "w") as f:
                json.dump(self.held, f, indent=1, sort_keys=True)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, self.state_path)
        except OSError as e:
            self.log(f"meat3d: clock hold: could not save {self.state_path}: {e}")

    # -- hold and release
    def _restore(self, pci: str, rec: dict) -> bool:
        """Put one card back. False when its level cannot be read for the moment: the caller keeps the record."""
        cur, unreadable = self._level_now(pci)
        if unreadable:
            self.log(f"meat3d: clock hold: {pci} {LEVEL_FILE} unreadable for now: restore kept for a retry")
            self.notes[pci] = f"{LEVEL_FILE} unreadable for now: restore to {rec.get('saved')} kept for a retry"
            return False
        what, arg = plan_restore(rec.get("saved", ""), rec.get("wrote", HOLD_LEVEL), cur)
        if what == "write":
            try:
                self._write_level(pci, arg)
                self.log(f"meat3d: clock hold: {pci} performance level {rec.get('wrote')} -> {arg} (restored)")
                self.notes[pci] = f"restored to {arg}"
            except (OSError, ValueError) as e:
                self.log(f"meat3d: clock hold: {pci} could not restore {arg}: {e}")
                self.notes[pci] = f"could not restore {arg}: {e}"
        else:
            self.log(f"meat3d: clock hold: {pci} {arg}")
            self.notes[pci] = arg
        return True

    def _hold(self, pci: str) -> None:
        prob = self._path_problem(pci)
        if prob:
            self.notes[pci] = prob
            return
        cur = self.level(pci)
        what, arg = plan_hold(cur)
        if what != "write":
            self.notes[pci] = arg
            return
        self.held[pci] = {"saved": cur, "wrote": arg}
        self._save()                                  # before the write: a crash after it is put right on restart
        try:
            self._write_level(pci, arg)
        except (OSError, ValueError) as e:
            del self.held[pci]
            self._save()
            self.notes[pci] = f"could not set {arg}: {e}"
            self.log(f"meat3d: clock hold: {pci} could not set {arg}: {e}")
            return
        self.notes[pci] = f"held at {arg} (was {cur})"
        self.log(f"meat3d: clock hold: {pci} performance level {cur} -> {arg}")

    def reconcile(self, section, gpus: list, pinned: frozenset = frozenset()) -> None:
        """Bring the cards in line with the settings: hold the cards wanted, release the others. `pinned`: PCI
        addresses with meat3's clock pin set (a level write would clear it)."""
        with self.lock:
            if self.stopped:
                return
            want, why = wanted(section, gpus)
            on = bcn.switch_on(section) if isinstance(section, dict) and bcn.SWITCH_KEY in section else False
            self.active = bool(on and bcn.normalise(section).get(SETTING))
            self.cards = pair_cards(section, gpus)
            for pci in list(self.held):
                if pci not in want and self._restore(pci, self.held[pci]):   # restored before the record goes
                    self.held.pop(pci)
                    self._save()
            self.overridden &= set(want)
            for pci, note in why.items():
                self.notes[pci] = note
            for pci in want:
                if pci in self.held:
                    cur, unreadable = self._level_now(pci)
                    if unreadable:                       # unknown, not changed: the record stays, read again next time
                        continue
                    if cur != self.held[pci]["wrote"]:
                        rec = self.held.pop(pci)
                        self._save()
                        self.overridden.add(pci)
                        msg = (f"changed to {cur} while meat3 held it at {rec['wrote']}: left as it is"
                               if cur else f"{LEVEL_FILE} gone")
                        self.notes[pci] = msg
                        self.log(f"meat3d: clock hold: {pci} {msg}")
                    continue
                if pci in self.overridden:
                    continue
                if pci in pinned:
                    self.notes[pci] = "meat3's GFX clock pin is set on this card: left alone"
                    continue
                self._hold(pci)

    def release_all(self) -> None:
        """The daemon stops: put every card back."""
        with self.lock:
            if self.foreign:
                return
            self.stopped = True                          # a request after this point changes nothing
            for pci in list(self.held):
                if self._restore(pci, self.held[pci]):
                    self.held.pop(pci)
            self._save()                                 # an unreadable card's record stays for the next start

    def recover(self) -> int:
        """At start: a state file left by a crash or kill names cards meat3 still held; put them back. Returns how
        many entries it found."""
        with self.lock:
            if not self._own():
                return 0
            try:
                with open(self.state_path) as f:
                    doc = json.load(f)
            except FileNotFoundError:
                return 0
            except (OSError, ValueError) as e:
                self.log(f"meat3d: clock hold: {self.state_path} unreadable ({e}): ignored")
                doc = {}
            n = 0
            kept: dict = {}
            if isinstance(doc, dict):
                for pci, rec in doc.items():
                    if not (isinstance(pci, str) and bcn._PCI_RE.fullmatch(pci) and isinstance(rec, dict)
                            and rec.get("saved") in LEVELS and rec.get("wrote") in LEVELS):
                        self.log(f"meat3d: clock hold: {self.state_path}: bad entry {str(pci)[:20]!r} ignored")
                        continue
                    n += 1
                    self.log(f"meat3d: clock hold: {pci} was held when meat3d last stopped without restoring")
                    if not self._restore(pci, rec):
                        kept[pci] = {"saved": rec["saved"], "wrote": rec["wrote"]}
            self.held = kept                             # unreadable now: reconcile tries again (or keeps holding)
            self._save()
            return n

    def _own(self) -> bool:
        """Take the hold's flock for this daemon's lifetime; False (and the hold off here) when another has it."""
        if self._owner_fd is not None:
            return True
        try:
            os.makedirs(os.path.dirname(self.state_path), exist_ok=True)
            fd = os.open(self.state_path + ".lock", os.O_RDWR | os.O_CREAT, 0o644)
        except OSError as e:
            self.log(f"meat3d: clock hold: could not open {self.state_path}.lock ({e}): going on without it")
            return True
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            self.stopped = self.foreign = True
            self.log(f"meat3d: clock hold: another meat3d owns {self.state_path}: the hold is off in this instance")
            return False
        self._owner_fd = fd
        return True

    @contextlib.contextmanager
    def pin_change(self, pci: str):
        """Around a change of meat3's clock pin on `pci` (the backend writes the level there): no reconcile runs
        meanwhile, and the value is True when the hold has the card (the change is then refused)."""
        with self.lock:
            yield pci in self.held

    # -- status
    def status(self) -> dict:
        """The baconator_get "clocks" object: per pair card the level, whether meat3 holds it, clock and busy."""
        with self.lock:
            rows = []
            for pci in self.cards:
                busy = self._read(pci, "gpu_busy_percent")
                try:
                    busy_v = int(busy) if busy is not None else None
                except ValueError:
                    busy_v = None
                rows.append({"pci": pci, "level": self.level(pci), "held": pci in self.held,
                             "sclk_mhz": current_mhz(self._read(pci, "pp_dpm_sclk")), "busy": busy_v,
                             "note": self.notes.get(pci, "")})
            return {"active": self.active, "cards": rows, "line": status_line(self.active, rows)}


def status_line(active: bool, rows: list) -> str:
    n = sum(1 for r in rows if r.get("held"))
    if not active:
        return "Off: the cards' clocks follow their own power management"
    if not rows:
        return "On, but no usable pair: nothing held"
    if n == len(rows):
        return f"Holding {n} card{'' if n == 1 else 's'} at the highest clocks"
    return f"Holding {n} of {len(rows)} cards (see each card's note)"


def status_rows_text(clocks) -> list:
    """Plain lines for the CLI, the TUI and the page: one per card."""
    out = []
    if not isinstance(clocks, dict):
        return out
    for r in clocks.get("cards") or []:
        if not isinstance(r, dict):
            continue
        mhz = r.get("sclk_mhz")
        busy = r.get("busy")
        live = (f"{mhz:.0f} MHz" if isinstance(mhz, (int, float)) else "— MHz") + \
               (f", {busy}% busy" if isinstance(busy, int) else "")
        held = "held by meat3" if r.get("held") else "not held"
        note = f"; {r['note']}" if r.get("note") and not r.get("held") else ""
        out.append(f"{str(r.get('pci'))[:14]}  level {str(r.get('level') or '—')[:20]}, {held}, {live}{note}")
    return out
