"""Wendy's Double Baconator tab: two identical GPUs rendering alternate frames through the WDB Vulkan layer.

The page only shows and edits what meat3d owns (`baconator_get`, `baconator_set`): the daemon validates every
change, writes /tmp/meat3/wdb.conf and reads the running games' statistics from the layer's log. The one thing
done here, as the user, is the optional session file for "In every listed game" (meat3.osd.baconator).
The page sits under the Experimental tab, next to its Hardware page, and behind the same notice.
"""
from __future__ import annotations

import html
import os
import time
from typing import Optional

from PySide6.QtCore import Qt, QThread, QTimer, Signal
from PySide6.QtWidgets import (QAbstractItemView, QCheckBox, QComboBox, QDialog, QFormLayout, QGroupBox, QHBoxLayout,
                               QHeaderView, QLabel, QLineEdit, QPlainTextEdit, QPushButton, QScrollArea, QStackedWidget,
                               QTableWidget, QTableWidgetItem, QVBoxLayout, QWidget)

from meat3.core import baconator as core
from meat3.core import clockhold
from meat3.core.fmt import NONE_TEXT
from meat3.gui.common import mono_font, theme
from meat3.osd import baconator, steamlib

TITLE = "Wendy's Double Baconator"

GATE = """<h3>Wendy's Double Baconator is experimental</h3>
<p>It runs a game on two identical graphics cards, one frame on each, through a Vulkan layer that is loaded
into the game. It has been tried on a few games and can crash one, or show wrong frames. Nothing happens
until you start a game with the launch options below, and the layer does nothing in programs that are not
started that way.</p>
<p>Accept the notice on the <b>Hardware</b> page of this Experimental tab first; this page then unlocks.</p>"""

# The values come from meat3.core.baconator, so the combos offer exactly what the daemon accepts; only the words
# shown live here, and a value added in core without a label here fails loudly at import.
_LABELS = {"afr": "Alternate frames (afr)", "mirror": "Mirror both cards (mirror)", "recon": "Record only (recon)",
           "owner": "Frame owner only (faster)", "both": "Both cards, every frame (safe, no speed-up)",
           "off": "Off", "log": "Log only", "compact": "Compact", "full": "Full",
           "top-right": "Top right", "top-left": "Top left", "bottom-left": "Bottom left", "bottom-right": "Bottom right",
           "error": "Errors", "warn": "Warnings", "info": "Info", "debug": "Debug",
           # Advanced (the layer's own default marked)
           "auto": "Automatic", "0": "0 (blocking handover)", "1": "1", "2": "2", "3": "3",
           "low": "Low (younger frames, less frame rate headroom)", "ultra": "Ultra", "present": "At the game's present", "token": "At the game's frame-end wait",
           "none": "Nowhere", "release": "Release times (as before)", "image": "Image-complete times (serialised queues)",
           "app": "The game's queue", "own": "The layer's own queue"}
MODES = tuple((k, _LABELS[k]) for k in reversed(core.MODES))       # afr first: the point of the feature
EXECS = tuple((k, _LABELS[k]) for k in core.EXECS)
HUDS = tuple((k, _LABELS[k]) for k in core.HUD_MODES)
HUD_POS = tuple((k, _LABELS[k]) for k in core.HUD_POSITIONS)
LEVELS = tuple((k, _LABELS[k]) for k in core.LOG_LEVELS)
DEPTHS = tuple((k, _LABELS[k] if k != "auto" else "Automatic (2 with the frame owner only)") for k in core.DEPTHS)
PACES = (("auto", "Automatic (even out the frame times)"), ("off", "Off (show every frame when ready)"))
LATENCIES = tuple((k, "Off" if k == "off" else _LABELS[k]) for k in core.LATENCIES)
LATENCY_SITES = (("auto", "Automatic (the frame-end wait when found, else nowhere)"), ("present", _LABELS["present"]),
                 ("token", _LABELS["token"]), ("none", _LABELS["none"]))
PACE_POLICIES = tuple((k, _LABELS[k]) for k in core.PACE_POLICIES)
DEPSYNCS = (("off", "Off (only for a game with a complete dependency profile or no history: faster, wrong pixels otherwise)"),
            ("auto", "Automatic (the default: copy what a later frame reads, found by measuring)"))
PRESENT_QUEUES = (("auto", "Automatic"), ("app", _LABELS["app"]), ("own", _LABELS["own"]))
VSYNCS = (("app", "Game decides"), ("off", "Off"), ("on", "On"))    # ruling 55, WDB_VSYNC
VSYNC_TIP = ("Vsync for games running with the layer (WDB_VSYNC). Game decides: the game's own setting is used.\n"
             "Off: no frame-rate cap; the picture may tear. On: the frame rate is capped at the display's refresh rate.\n"
             "Applies in the mirror and AFR modes, from the next swapchain the game creates (usually the next start).")
HISTORIES = (("sync", "Copied between the cards"), ("own", "Each card keeps its own"),
             ("own_pairs", "Each card keeps its own, pairs too"))    # rulings 66 and 68.10, WDB_AFR_HISTORY
HISTORY_TIP = ("History images (WDB_AFR_HISTORY), for the AFR mode with each frame drawn by one card. Copied between the cards (the\n"
               "default): what a game carries from frame to frame (temporal anti-aliasing, exposure) is copied to the card that\n"
               "draws the next frame: the picture is exact. Each card keeps its own: an image both cards redraw every frame is not\n"
               "copied any more and each card reads the one it drew two frames earlier: faster, but the picture may shimmer, ghost\n"
               "or show a double image on movement, by game. Images a game draws only now and then are still copied.\n"
               "Each card keeps its own, pairs too: the same, and also for the usual temporal anti-aliasing history, two images\n"
               "drawn in turn: each card keeps both and reads its own two frames old. Fastest; moving objects may show double\n"
               "edges or shimmer and fine detail may flicker, more than with the setting above. Try it per game and look.")
REPORTS = (("0", "Off"), ("1", "Measure which data the cards would need to share"),
           ("2", "Measure, and list every resource"))

INSTALL_HINT = ("Not installed. Run the installer again with --baconator (it needs Docker or Podman to build "
                "a layer that loads inside Steam), or install the meat3 package that ships it.")

SWITCH_TEXT = {False: "Wendy's Double Baconator: Off", True: "Wendy's Double Baconator: On"}
COLUMNS = ("Program", "Mode", "AFR", "Why", "FPS A", "FPS B", "Handover ms (p50 / p99)", "Failed", "Card B",
           "Frame age ms (p50 / p99)", "Uneven %", "Profile")
GAME_COLUMNS = ("Game", "Key", "Programs", "Profile")
GLOBAL = ""                                 # a profile combo's "use the global setting" entry
# The profile dialog's choices: (setting, label, values); each combo starts with "Global setting".
PROFILE_CHOICES = (("mode", "Mode", tuple((k, _LABELS[k]) for k in reversed(core.PROFILE_MODES))),
                   ("exec", "Who renders", EXECS), ("hud", "HUD", HUDS), ("depth", "Present depth", DEPTHS),
                   ("pace", "Frame pacing", PACES), ("pace_policy", "Pacer evens", PACE_POLICIES),
                   ("latency", "Latency", LATENCIES),
                   ("latency_site", "Latency gate site", LATENCY_SITES), ("present_queue", "Present queue", PRESENT_QUEUES),
                   ("report", "Dependency report", REPORTS), ("depsync", "Dependency sync", DEPSYNCS),
                   ("vsync", "Vsync", VSYNCS), ("history", "History images", HISTORIES))
AUDIT_TIP = ("Audit (WDB_AFR_AUDIT): every n-th frame runs on both cards and the two results are compared, to find data\n"
             "a game carries from one frame to the next. 0 is off. Slow: for finding a dependency profile, not for playing.")
DEP_PROFILE_TIP = ("Rules naming the images a game carries from frame to frame, so the cards can swap them (WDB_AFR_PROFILE).\n"
                   "Grammar: wdb/docs/stage2b/P6-depsync-audit.md section 4, for example:\n"
                   "version 1\nimage name=history policy=transfer\ndefault policy=tolerate\n"
                   "Used whenever it is set, with the frame owner rendering; Dependency sync on Automatic also finds the images\n"
                   "it does not name.")


def _num(v, nd: int = 1) -> str:
    if v is None:
        return NONE_TEXT
    try:
        return f"{float(v):.{nd}f}"
    except (TypeError, ValueError):
        return NONE_TEXT


def _fill_combo(cmb: QComboBox, items, value: str) -> None:
    if cmb.count() != len(items):
        cmb.blockSignals(True)
        cmb.clear()
        for key, label in items:
            cmb.addItem(label, key)
        cmb.blockSignals(False)
    i = cmb.findData(value)
    cmb.blockSignals(True)
    cmb.setCurrentIndex(max(0, i))
    cmb.blockSignals(False)


def name_problem(name: str) -> str:
    """Why the daemon would refuse this process name ("" when it would take it), by asking its own validator."""
    try:
        core.validate({"games": [name]})
    except ValueError as e:
        return str(e)
    return ""


def merge_games(current: list, new: list) -> list:
    """The games list with `new` appended, without duplicates, keeping the order."""
    out = [g for g in current if g]
    seen = {g.casefold() for g in out}              # the layer matches names case-insensitively
    for g in new:
        if g and g.casefold() not in seen:
            out.append(g)
            seen.add(g.casefold())
    return out


_ORPHAN_THREADS: set = set()


class _ScanThread(QThread):
    """Runs the (bounded, read-only) Steam scan off the GUI thread."""
    done = Signal(object)

    def __init__(self, scanner, parent=None):
        super().__init__(parent)
        self.scanner = scanner

    def run(self) -> None:
        try:
            r = self.scanner()
        except Exception as e:                      # noqa: BLE001 - steamlib.scan never raises; a test double might
            r = steamlib.Scan(problems=[f"scan failed: {e}"])
        self.done.emit(r)


class SteamPickerDialog(QDialog):
    """Lists the installed Steam games; the chosen programs' names are what `chosen()` returns after Add."""

    def __init__(self, existing: list, parent=None, scanner=None):
        super().__init__(parent)
        self.setWindowTitle("Pick games from Steam")
        self.resize(720, 460)
        self.existing = list(existing)
        self.scan: Optional[steamlib.Scan] = None
        self._rows: list = []                       # (game, combo or None, items)
        v = QVBoxLayout(self)
        self.info = QLabel("Looking for Steam libraries…")
        self.info.setWordWrap(True)
        self.info.setObjectName("dim")
        v.addWidget(self.info)
        self.filter = QLineEdit()
        self.filter.setPlaceholderText("filter by name or app id")
        self.filter.setClearButtonEnabled(True)
        self.filter.textChanged.connect(self._apply_filter)
        v.addWidget(self.filter)
        self.table = QTableWidget(0, 3)
        self.table.setHorizontalHeaderLabels(["Game", "App id", "Program"])
        self.table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.table.setSelectionBehavior(QAbstractItemView.SelectRows)
        self.table.setSelectionMode(QAbstractItemView.ExtendedSelection)
        self.table.verticalHeader().hide()
        hh = self.table.horizontalHeader()
        hh.setSectionResizeMode(0, QHeaderView.Stretch)
        hh.setSectionResizeMode(1, QHeaderView.ResizeToContents)
        hh.setSectionResizeMode(2, QHeaderView.Interactive)
        self.table.setColumnWidth(2, 260)
        self.table.itemSelectionChanged.connect(self._sel_changed)
        v.addWidget(self.table, 1)
        self.empty = QLabel("")
        self.empty.setWordWrap(True)
        self.empty.setAlignment(Qt.AlignCenter)
        v.addWidget(self.empty)
        self.empty.hide()
        h = QHBoxLayout()
        self.note = QLabel("")
        self.note.setObjectName("dim")
        h.addWidget(self.note, 1)
        self.btn_add = QPushButton("Add")
        self.btn_add.setObjectName("primary")
        self.btn_add.setEnabled(False)
        self.btn_add.clicked.connect(self.accept)
        btn_cancel = QPushButton("Cancel")
        btn_cancel.clicked.connect(self.reject)
        h.addWidget(btn_cancel)
        h.addWidget(self.btn_add)
        v.addLayout(h)
        self._thread = _ScanThread(scanner or steamlib.scan, self)
        self._thread.done.connect(self._scanned)
        self._thread.start()

    def done(self, code: int) -> None:
        # never wait for the scan here (a stale network mount would freeze the GUI): detach, and let the thread
        # finish on its own and clean itself up
        try:
            self._thread.done.disconnect(self._scanned)
        except (RuntimeError, TypeError):
            pass
        if self._thread.isRunning():
            th = self._thread
            th.setParent(None)
            _ORPHAN_THREADS.add(th)                         # keep the Python wrapper alive until it has finished
            th.finished.connect(lambda th=th: (_ORPHAN_THREADS.discard(th), th.deleteLater()))
        super().done(code)

    @staticmethod
    def _skipped_text(r) -> str:
        sk = [s[1] for s in (getattr(r, "skipped", None) or []) if len(s) > 1 and s[1]]
        if not sk:
            return ""
        shown = ", ".join(sk[:4]) + (f" and {len(sk) - 4} more" if len(sk) > 4 else "")
        return f" Left out as tools or runtimes: {shown}."

    # ------------------------------------------------------------ filling
    def _scanned(self, r) -> None:
        self.scan = r
        games = list(r.games)
        if not r.roots and not games:
            self.info.setText("")
            self._empty("No Steam library was found. Looked in ~/.steam/steam, ~/.local/share/Steam and the Flatpak "
                         "folder. Type the program names into the Games field instead.")
            return
        if not games:
            self.info.setText(f"{len(r.libraries)} Steam librar{'y' if len(r.libraries) == 1 else 'ies'} found.")
            self._empty("Steam is installed but no games are installed in it.")
            return
        self.info.setText(f"{len(games)} installed game{'s' if len(games) != 1 else ''} in "
                          f"{len(r.libraries)} librar{'y' if len(r.libraries) == 1 else 'ies'}. The program is a guess "
                          "from the files." + self._skipped_text(r))
        self.table.setRowCount(len(games))
        for i, g in enumerate(games):
            name = QTableWidgetItem(g.name)
            name.setToolTip(g.path or "not installed where Steam says")
            self.table.setItem(i, 0, name)
            aid = QTableWidgetItem(g.appid)
            aid.setTextAlignment(Qt.AlignRight | Qt.AlignVCenter)
            self.table.setItem(i, 1, aid)
            names = g.exe_names
            combo = None
            if len(names) > 1:
                combo = QComboBox()
                for n in names:
                    combo.addItem(n)
                combo.currentIndexChanged.connect(lambda _i, row=i: self._row_state(row))
                self.table.setCellWidget(i, 2, combo)
            else:
                self.table.setItem(i, 2, QTableWidgetItem(names[0] if names else ""))
            self._rows.append((g, combo))
            self._row_state(i)
        self._apply_filter()

    def _empty(self, text: str) -> None:
        self.empty.setText(text)
        self.empty.show()
        self.table.hide()
        self.filter.setEnabled(False)

    def exe_of(self, row: int) -> str:
        g, combo = self._rows[row]
        if combo is not None:
            return combo.currentText()
        names = g.exe_names
        return names[0] if names else ""

    def _row_state(self, row: int) -> None:
        """Grey the row (and make it unselectable) when the daemon would refuse its program name."""
        exe = self.exe_of(row)
        why = ("no program found in the install folder; type its name into the Games field" if not exe
               else name_problem(exe))
        tip = why or ("already in the list" if exe in self.existing else "")
        for c in range(3):
            it = self.table.item(row, c)
            if it is None:
                continue
            on = Qt.ItemIsEnabled | Qt.ItemIsSelectable
            it.setFlags(it.flags() & ~on if why else it.flags() | on)
            if c == 2 and not exe:
                it.setText("(not found)")
            if tip or c == 2:
                it.setToolTip(tip)
        if self.table.item(row, 0) is not None and why:
            self.table.item(row, 0).setToolTip(why)
        combo = self.table.cellWidget(row, 2)
        if combo is not None:
            combo.setToolTip(tip)
        self._sel_changed()

    def _apply_filter(self) -> None:
        q = self.filter.text().strip().lower()
        for i, (g, _c) in enumerate(self._rows):
            self.table.setRowHidden(i, bool(q) and q not in g.name.lower() and q != g.appid and q not in g.appid)

    # ------------------------------------------------------------ choosing
    def selected_rows(self) -> list:
        rows = sorted({ix.row() for ix in self.table.selectedIndexes()})
        return [r for r in rows if r < len(self._rows) and not self.table.isRowHidden(r) and self.exe_of(r)
                and not name_problem(self.exe_of(r))]

    def _sel_changed(self) -> None:
        rows = self.selected_rows()
        self.btn_add.setEnabled(bool(rows))
        self.note.setText(f"{len(rows)} selected" if rows else "")

    def chosen(self) -> list:
        return merge_games([], [self.exe_of(r) for r in self.selected_rows()])


def profile_summary(prof: dict) -> str:
    """One line for the Games list: off, or the settings the profile overrides."""
    if not prof:
        return "global settings"
    if not prof.get("enabled", True) or prof.get("mode") == "off":
        return "off for this game"
    over = [f"{k}={prof[k]}" for k in core.PROFILE_KNOBS if k in prof]
    if prof.get("dep_profile"):
        over.append(f"dependency profile ({len(str(prof['dep_profile']).splitlines())} lines)")
    return ", ".join(over) if over else "on, global settings"


class ProfileDialog(QDialog):
    """One game's profile: the programs it matches (the .exe names found in its install folder, or typed), on/off,
    and each setting either "Global setting" or its own value. `profile()` is the baconator_profile_set patch."""

    def __init__(self, key: str, name: str, exe_names: list, prof: Optional[dict] = None, parent=None,
                 vsync: bool = True, history: bool = True):
        super().__init__(parent)
        prof = dict(prof or {})
        self.key = key
        self.setWindowTitle(f"Profile: {name or key}")
        v = QVBoxLayout(self)
        head = QLabel(f"<b>{html.escape(name or key)}</b> <span>({html.escape(key)})</span><br>"
                      "Settings left at <i>Global setting</i> follow the page's settings.")
        head.setWordWrap(True)
        v.addWidget(head)
        f = QFormLayout()
        v.addLayout(f)
        self.cmb_exe = QComboBox()
        self.cmb_exe.setEditable(True)            # a program the scan did not find can be typed
        names = list(prof.get("processes") or [])
        for n in exe_names:
            if n not in names:
                names.append(n)
        self.cmb_exe.addItems(names)
        if prof.get("processes"):
            self.cmb_exe.setEditText(", ".join(prof["processes"]))
        self.cmb_exe.setToolTip("The program name the layer matches (under Proton the game's .exe); several separated by commas")
        f.addRow("Programs", self.cmb_exe)
        self.chk_on = QCheckBox("Wendy's Double Baconator on for this game")
        self.chk_on.setChecked(bool(prof.get("enabled", True)))
        f.addRow("", self.chk_on)
        self.ed_pattern = QLineEdit(str(prof.get("pattern") or ""))
        self.ed_pattern.setPlaceholderText("Global setting (e.g. ab, aab)")
        self.combos: dict = {}
        self._had_vsync = "vsync" in prof
        self._had_history = "history" in prof
        for key_, label, values in PROFILE_CHOICES:
            if key_ == "vsync" and not vsync:
                continue                        # a meat3d older than ruling 55 refuses a profile that holds vsync
            if key_ == "history" and not history:
                continue                        # ... and one older than ruling 66 a profile that holds history
            cmb = QComboBox()
            cmb.addItem("Global setting", GLOBAL)
            for val, text in values:
                cmb.addItem(text, val)
            i = cmb.findData(str(prof[key_])) if key_ in prof else 0
            cmb.setCurrentIndex(max(i, 0))
            self.combos[key_] = cmb
            f.addRow(label, cmb)
            if key_ == "mode":
                f.addRow("Pattern", self.ed_pattern)
        self.ed_audit = QLineEdit(str(prof.get("audit") or ""))
        self.ed_audit.setPlaceholderText("Global setting (0 or every n-th frame)")
        self.ed_audit.setToolTip(AUDIT_TIP)
        f.addRow("Audit", self.ed_audit)
        self.ed_dep = QPlainTextEdit(str(prof.get("dep_profile") or ""))
        self.ed_dep.setPlaceholderText("version 1\nimage name=... policy=transfer\ndefault policy=tolerate")
        self.ed_dep.setToolTip(DEP_PROFILE_TIP)
        self.ed_dep.setFont(mono_font(-1))
        self.ed_dep.setFixedHeight(110)
        self.ed_dep.setTabChangesFocus(True)
        f.addRow("Dependency profile", self.ed_dep)
        self.problem = QLabel("")
        self.problem.setWordWrap(True)
        v.addWidget(self.problem)
        h = QHBoxLayout()
        h.addStretch(1)
        cancel = QPushButton("Cancel")
        cancel.clicked.connect(self.reject)
        self.btn_save = QPushButton("Save")
        self.btn_save.setObjectName("primary")
        self.btn_save.clicked.connect(self._save)
        h.addWidget(cancel)
        h.addWidget(self.btn_save)
        v.addLayout(h)

    def profile(self) -> dict:
        out: dict = {"processes": [n.strip() for n in self.cmb_exe.currentText().split(",") if n.strip()],
                     "enabled": self.chk_on.isChecked(), "pattern": self.ed_pattern.text().strip() or None}
        for key_, cmb in self.combos.items():
            out[key_] = cmb.currentData() or None
        if out.get("vsync") is None and not self._had_vsync:
            out.pop("vsync", None)              # nothing to clear: a meat3d older than ruling 55 does not know the key
        if out.get("history") is None and not self._had_history:
            out.pop("history", None)            # the same for ruling 66
        out["audit"] = self.ed_audit.text().strip() or None
        out["dep_profile"] = self.ed_dep.toPlainText().strip() or None
        return out

    def _save(self) -> None:
        try:
            core.validate_profile(self.profile())       # the daemon checks again; this only keeps the dialog open
        except ValueError as e:
            self.problem.setText(f"<span style='color:{theme().amber.name()}'>{html.escape(str(e))}</span>")
            return
        self.accept()


class BaconatorPage(QWidget):
    status = Signal(str)                      # transient text for the status bar
    open_experimental = Signal()              # the gate's button: show the Experimental tab

    def __init__(self, link, parent=None):
        super().__init__(parent)
        self.link = link
        self.state: dict = {}
        self.can_write = True
        self._accepted: Optional[bool] = None
        self._pending = 0                     # baconator_set requests in flight (refills wait for them)
        self._gpu_sig: tuple = ()
        root = QVBoxLayout(self)
        root.setContentsMargins(12, 12, 12, 12)
        self.stack = QStackedWidget()
        root.addWidget(self.stack, 1)
        self.stack.addWidget(self._build_gate())
        self.stack.addWidget(self._build_body())
        self.unavailable = QLabel("Waiting for the daemon…")
        self.unavailable.setWordWrap(True)
        self.unavailable.setAlignment(Qt.AlignTop | Qt.AlignLeft)
        self.stack.addWidget(self.unavailable)
        self.stack.setCurrentIndex(2)
        self.timer = QTimer(self)
        self.timer.timeout.connect(self.refresh)

    # ---------------------------------------------------------------- gate
    def _build_gate(self) -> QWidget:
        w = QWidget()
        v = QVBoxLayout(w)
        lbl = QLabel(GATE)
        lbl.setWordWrap(True)
        lbl.setTextFormat(Qt.RichText)
        v.addWidget(lbl)
        h = QHBoxLayout()
        self.btn_goto = QPushButton("Go to the notice")
        self.btn_goto.clicked.connect(self.open_experimental)
        h.addWidget(self.btn_goto)
        h.addStretch(1)
        v.addLayout(h)
        v.addStretch(1)
        return w

    def set_experimental(self, accepted: bool) -> None:
        """Slot for ExperimentalPage.accepted_changed: the notice was accepted or withdrawn."""
        self._accepted = bool(accepted)
        if not accepted:
            self.stack.setCurrentIndex(0)
        elif self.state.get("ok"):
            self.stack.setCurrentIndex(1)
        else:
            self.unavailable.setText("Waiting for the daemon…")
            self.stack.setCurrentIndex(2)
        if accepted and self.isVisible():
            self.refresh()

    # ---------------------------------------------------------------- body
    def _build_body(self) -> QWidget:
        area = QScrollArea()
        area.setWidgetResizable(True)
        w = QWidget()
        v = QVBoxLayout(w)
        area.setWidget(w)

        # the master switch ("Wendy's Double Baconator: On / Off", docs/baconator.md "The switch") ------------
        self.switch_box = QWidget()
        sw = QVBoxLayout(self.switch_box)
        sw.setContentsMargins(0, 0, 0, 6)
        self.btn_switch = QPushButton(SWITCH_TEXT[False])
        self.btn_switch.setCheckable(True)
        self.btn_switch.setMinimumHeight(44)
        f = self.btn_switch.font()
        f.setPointSizeF(f.pointSizeF() * 1.35)
        f.setBold(True)
        self.btn_switch.setFont(f)
        self.btn_switch.setToolTip("Off: running games drop to one GPU within about a second and new games start "
                                   "without it. On: the listed games use both GPUs (a game started while it was Off "
                                   "needs a restart).")
        self.btn_switch.clicked.connect(self.set_switch)
        sw.addWidget(self.btn_switch)
        self.switch_lbl = QLabel("Off")
        self.switch_lbl.setWordWrap(True)
        sw.addWidget(self.switch_lbl)
        self.session_lbl = QLabel("")
        self.session_lbl.setWordWrap(True)
        self.session_lbl.setVisible(False)
        sw.addWidget(self.session_lbl)
        # ruling 52: meat3d holds both cards at the highest performance level while the switch is On
        self.chk_hold = QCheckBox("Hold GPU clocks while active")
        self.chk_hold.setToolTip("meat3d sets both cards of the pair to the amdgpu performance level \"high\" while "
                                 "the switch is On,\nand puts back what was there when the switch goes Off, this is "
                                 "cleared or meat3d stops.")
        self.chk_hold.toggled.connect(lambda on: self._send({"hold_clocks": bool(on)}))
        sw.addWidget(self.chk_hold)
        self.hold_lbl = QLabel("Keeps both cards at full clock while a game alternates frames: more heat and fan "
                               "noise while active; restores on switch-off.")
        self.hold_lbl.setWordWrap(True)
        sw.addWidget(self.hold_lbl)
        self.clocks_lbl = QLabel("")
        self.clocks_lbl.setWordWrap(True)
        self.clocks_lbl.setTextFormat(Qt.PlainText)
        self.clocks_lbl.setTextInteractionFlags(Qt.TextSelectableByMouse)
        sw.addWidget(self.clocks_lbl)
        v.addWidget(self.switch_box)

        top = QHBoxLayout()
        v.addLayout(top)

        # status -------------------------------------------------------
        g = QGroupBox("Status")
        gv = QVBoxLayout(g)
        self.layer_lbl = QLabel("…")
        self.layer_lbl.setWordWrap(True)
        self.layer_lbl.setTextFormat(Qt.RichText)
        self.gpus_lbl = QLabel("")
        self.gpus_lbl.setWordWrap(True)
        self.gpus_lbl.setTextFormat(Qt.RichText)
        self.pair_lbl = QLabel("")
        self.pair_lbl.setWordWrap(True)
        self.pair_lbl.setTextFormat(Qt.RichText)
        for lb in (self.layer_lbl, self.gpus_lbl, self.pair_lbl):
            gv.addWidget(lb)
        gv.addStretch(1)
        top.addWidget(g, 1)

        # settings -----------------------------------------------------
        g = QGroupBox("Settings")
        gl = QVBoxLayout(g)
        cols = QHBoxLayout()
        gl.addLayout(cols)
        f = QFormLayout()
        f2 = QFormLayout()
        cols.addLayout(f, 1)
        cols.addSpacing(24)
        cols.addLayout(f2, 1)
        self.cmb_mode = QComboBox()
        self.cmb_gpu_a = QComboBox()
        self.cmb_gpu_b = QComboBox()
        self.ed_pattern = QLineEdit()
        self.ed_pattern.setMaxLength(32)
        self.ed_pattern.setToolTip("Which card renders each frame, repeated: ab alternates, aab gives A two in three.\n"
                                   "Letters a and b only, up to 32.")
        self.cmb_exec = QComboBox()
        self.cmb_hud = QComboBox()
        self.cmb_hud_pos = QComboBox()
        self.ed_games = QLineEdit()
        self.ed_games.setPlaceholderText("program names, comma separated, e.g. Darktide.exe, eurotrucks2")
        self.ed_games.setToolTip("The layer only loads into programs with these names (the process name, as the\n"
                                 "Running table shows it). Needed before it can be switched on for every game.")
        self.chk_same = QCheckBox("Test with one card (two devices on the same GPU)")
        self.chk_same.setToolTip("For development: lets the layer pair a card with itself. No speed-up.")
        self.cmb_level = QComboBox()
        self.cmb_vsync = QComboBox()
        self.cmb_vsync.setToolTip(VSYNC_TIP)
        self.cmb_history = QComboBox()
        self.cmb_history.setToolTip(HISTORY_TIP)
        for key, cmb in (("mode", self.cmb_mode), ("exec", self.cmb_exec), ("hud", self.cmb_hud),
                         ("hud_pos", self.cmb_hud_pos), ("log_level", self.cmb_level), ("gpu_a", self.cmb_gpu_a),
                         ("gpu_b", self.cmb_gpu_b), ("vsync", self.cmb_vsync), ("history", self.cmb_history)):
            cmb.activated.connect(lambda _i, k=key, c=cmb: self._send({k: c.currentData()}))
        self.ed_pattern.editingFinished.connect(lambda: self._send({"pattern": self.ed_pattern.text().strip().lower()}))
        self.ed_games.editingFinished.connect(self._send_games)
        self.chk_same.toggled.connect(lambda on: self._send({"same_device": bool(on)}))
        f.addRow("Mode", self.cmb_mode)
        f.addRow("Frame pattern", self.ed_pattern)
        f.addRow("Work on the cards", self.cmb_exec)
        self.vsync_lbl = QLabel("Vsync")
        f.addRow(self.vsync_lbl, self.cmb_vsync)
        self.history_lbl = QLabel("History images")
        f.addRow(self.history_lbl, self.cmb_history)
        f2.addRow("On-screen display", self.cmb_hud)
        f2.addRow("Display corner", self.cmb_hud_pos)
        f2.addRow("Log detail", self.cmb_level)
        f2.addRow("", self.chk_same)
        f3 = QFormLayout()
        games_row = QHBoxLayout()
        games_row.addWidget(self.ed_games, 1)
        self.btn_steam = QPushButton("Pick from Steam…")
        self.btn_steam.setToolTip("List the games installed in your Steam libraries and add the ones you choose.")
        self.btn_steam.clicked.connect(self.pick_from_steam)
        games_row.addWidget(self.btn_steam)
        f3.addRow("Games", games_row)
        gl.addLayout(f3)
        # advanced: collapsed until asked for; the layer's Stage 2b tuning (docs/baconator.md)
        self.btn_adv = QPushButton("Advanced ▸")
        self.btn_adv.setCheckable(True)
        self.btn_adv.setFlat(True)
        self.btn_adv.setObjectName("dim")
        self.btn_adv.setToolTip("The cards to use, and tuning of the deferred present, the pacer, frame age and the measuring run.\n"
                                "The defaults are right for most games.")
        gl.addWidget(self.btn_adv, 0, Qt.AlignLeft)
        self.advanced = QWidget()
        af = QFormLayout(self.advanced)
        af.setContentsMargins(0, 0, 0, 0)
        self.cmb_depth = QComboBox()
        self.cmb_depth.setToolTip("How many frames the game's present may run ahead of the real present (WDB_AFR_DEPTH).\n"
                                  "0 waits for every frame from card B, as before.")
        self.cmb_pace = QComboBox()
        self.cmb_pace.setToolTip("Holds a finished frame back for a moment to even out the frame times (WDB_AFR_PACE).")
        self.cmb_latency = QComboBox()
        self.cmb_latency.setToolTip("Starts a frame a little later so it is younger when shown (WDB_AFR_LATENCY).\n"
                                    "Costs frame rate headroom; does nothing for most games unless the site below is set.")
        self.cmb_latency_site = QComboBox()
        self.cmb_latency_site.setToolTip("Where the delay is applied (WDB_AFR_LATENCY_SITE). \"At the game's present\" only\n"
                                         "suits games that start each frame on the thread that presents; \"At the game's\n"
                                         "frame-end wait\" acts where the game waits for an earlier frame to finish.")
        self.cmb_present_queue = QComboBox()
        self.cmb_present_queue.setToolTip("Which queue of card A issues the real present (WDB_AFR_PRESENT_QUEUE).")
        self.cmb_report = QComboBox()
        self.cmb_report.setToolTip("Measure-only run (WDB_AFR_REPORT): logs which data a frame leaves for the next one, "
                                   "to learn if a game can use alternate frames. Costs a little CPU time.")
        self.cmb_pace_policy = QComboBox()
        self.cmb_pace_policy.setToolTip("What the pacer evens out (WDB_AFR_PACE_POLICY): the times frames are released, or the\n"
                                        "times their images are complete. The second suits drivers that run one card's queues\n"
                                        "one after the other (NVIDIA); use it with depth 3.")
        self.cmb_depsync = QComboBox()
        self.cmb_depsync.setToolTip("Automatic (the default): the layer measures which images a frame reads from an earlier frame\n"
                                    "(temporal anti-aliasing and upscaler history, exposure) and copies them between the cards when\n"
                                    "the next frame belongs to the other card (WDB_AFR_DEPSYNC=auto). It costs time in the game's\n"
                                    "present call for each image copied. Off: each card renders only its own frames and nothing is\n"
                                    "copied: faster, but a game that reads such an image shows wrong pixels; use it only for a game\n"
                                    "with a complete dependency profile (Games list) or none of that history.")
        self.ed_audit = QLineEdit()
        self.ed_audit.setMaxLength(7)
        self.ed_audit.setPlaceholderText("0 (off) or every n-th frame")
        self.ed_audit.setToolTip(AUDIT_TIP)
        self.ed_extra = QLineEdit()
        self.ed_extra.setPlaceholderText("WDB_AFR_TRANSPORT=hostptr, WDB_AFR_XFER=off")
        self.ed_extra.setToolTip("Other tuning knobs of the layer, WDB_NAME=value, comma separated. Only the knobs listed in\n"
                                 "docs/configuration.md are accepted (for example WDB_AFR_TRANSPORT, WDB_AFR_XFER).")
        for key, cmb in (("depth", self.cmb_depth), ("pace", self.cmb_pace), ("latency", self.cmb_latency),
                         ("latency_site", self.cmb_latency_site), ("present_queue", self.cmb_present_queue),
                         ("report", self.cmb_report), ("pace_policy", self.cmb_pace_policy),
                         ("depsync", self.cmb_depsync)):
            cmb.activated.connect(lambda _i, k=key, c=cmb: self._send({k: c.currentData()}))
        self.ed_extra.editingFinished.connect(self._send_extra)
        self.ed_audit.editingFinished.connect(lambda: self._send({"audit": self.ed_audit.text().strip() or "0"}))
        af.addRow("Card A", self.cmb_gpu_a)
        af.addRow("Card B", self.cmb_gpu_b)
        af.addRow("Deferred present depth", self.cmb_depth)
        af.addRow("Frame pacing", self.cmb_pace)
        af.addRow("Pacer evens", self.cmb_pace_policy)
        af.addRow("Frame-start delay", self.cmb_latency)
        af.addRow("Delay applied", self.cmb_latency_site)
        af.addRow("Real present on", self.cmb_present_queue)
        af.addRow("Measuring run", self.cmb_report)
        af.addRow("Dependency sync", self.cmb_depsync)
        af.addRow("Audit every n frames", self.ed_audit)
        af.addRow("Other knobs", self.ed_extra)
        self.advanced.setVisible(False)
        gl.addWidget(self.advanced)
        self.btn_adv.toggled.connect(self._toggle_advanced)
        self.msg = QLabel("")
        self.msg.setWordWrap(True)
        self.msg.setTextFormat(Qt.RichText)
        gl.addWidget(self.msg)
        self.settings_box = g
        v.addWidget(g)

        # start a game -------------------------------------------------
        g = QGroupBox("Start a game with it")
        gv = QVBoxLayout(g)
        hint = QLabel("Steam: right-click the game, Properties, Launch options, paste:")
        hint.setObjectName("dim")
        gv.addWidget(hint)
        self.launch_lbl = QLabel("")
        self.launch_lbl.setFont(mono_font(-1))
        self.launch_lbl.setWordWrap(True)
        self.launch_lbl.setTextInteractionFlags(Qt.TextSelectableByMouse)
        gv.addWidget(self.launch_lbl)
        self.chk_every = QCheckBox("In every listed game")
        self.chk_every.setChecked(baconator.global_enabled())
        self.chk_every.setToolTip("Put WDB_ENABLE=1 into your session environment so the games in the list load the layer\n"
                                  "without launch options. Needs at least one game in the list. Takes effect after you log\n"
                                  "out and back in.")
        self.chk_every.toggled.connect(self._set_global)
        gv.addWidget(self.chk_every)
        gv.addStretch(1)
        top.addWidget(g, 1)

        # per-game profiles ---------------------------------------------
        g = QGroupBox("Games")
        gv = QVBoxLayout(g)
        hint = QLabel("A game can have its own settings (a profile); the settings above are the default for every "
                      "other game. Profiles apply from the game's next start.")
        hint.setObjectName("dim")
        hint.setWordWrap(True)
        gv.addWidget(hint)
        self.games_table = QTableWidget(0, len(GAME_COLUMNS))
        self.games_table.setHorizontalHeaderLabels(list(GAME_COLUMNS))
        self.games_table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.games_table.setSelectionBehavior(QAbstractItemView.SelectRows)
        self.games_table.setSelectionMode(QAbstractItemView.SingleSelection)
        self.games_table.verticalHeader().hide()
        self.games_table.setMinimumHeight(140)
        gh = self.games_table.horizontalHeader()
        gh.setSectionResizeMode(QHeaderView.ResizeToContents)
        gh.setSectionResizeMode(3, QHeaderView.Stretch)
        self.games_table.cellDoubleClicked.connect(lambda r, _c: self.edit_profile(r))
        self.games_table.itemSelectionChanged.connect(self._games_sel)
        gv.addWidget(self.games_table)
        h = QHBoxLayout()
        self.btn_profile = QPushButton("Profile…")
        self.btn_profile.setEnabled(False)
        self.btn_profile.clicked.connect(lambda: self.edit_profile(self.games_table.currentRow()))
        self.btn_profile_rm = QPushButton("Remove profile")
        self.btn_profile_rm.setEnabled(False)
        self.btn_profile_rm.clicked.connect(lambda: self.remove_profile(self.games_table.currentRow()))
        self.ed_new_game = QLineEdit()
        self.ed_new_game.setPlaceholderText("or a program name, e.g. Game.exe")
        self.ed_new_game.setMinimumWidth(240)
        self.ed_new_game.returnPressed.connect(self._new_by_name)
        h.addWidget(self.btn_profile)
        h.addWidget(self.btn_profile_rm)
        h.addStretch(1)
        h.addWidget(self.ed_new_game)
        gv.addLayout(h)
        v.addWidget(g)
        self._steam_games: Optional[list] = None   # from one background scan, when the page is first shown
        self._game_rows: list = []                 # (key, name, exe names) per row
        self._scan_thread = None
        self.profile_dialog: Optional[ProfileDialog] = None

        # running now --------------------------------------------------
        g = QGroupBox("Running now")
        gv = QVBoxLayout(g)
        self.empty_lbl = QLabel("No game is running with the layer loaded. Start one with the launch options above.")
        self.empty_lbl.setObjectName("dim")
        self.empty_lbl.setWordWrap(True)
        gv.addWidget(self.empty_lbl)
        self.table = QTableWidget(0, len(COLUMNS))
        self.table.setHorizontalHeaderLabels(list(COLUMNS))
        self.table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.table.setSelectionMode(QAbstractItemView.NoSelection)
        self.table.verticalHeader().hide()
        self.table.setMinimumHeight(120)
        hh = self.table.horizontalHeader()
        hh.setSectionResizeMode(QHeaderView.ResizeToContents)
        hh.setSectionResizeMode(3, QHeaderView.Stretch)
        gv.addWidget(self.table)
        self.table.hide()
        v.addWidget(g)
        v.addStretch(1)
        return area

    # ---------------------------------------------------------------- daemon I/O
    def showEvent(self, e):
        super().showEvent(e)
        self.scan_steam()
        self.refresh()
        self.timer.start(2000)

    def hideEvent(self, e):
        self.timer.stop()
        super().hideEvent(e)

    def refresh(self) -> None:
        if self._accepted and getattr(self.link, "is_connected", True):
            self.link.request({"cmd": "baconator_get"}, self.on_state)

    def on_state(self, r: dict) -> None:
        if not r.get("ok"):
            self.state = {}
            self.unavailable.setText("This daemon has no Wendy's Double Baconator support (update meat3d) or "
                                     "refused: " + html.escape(str(r.get("msg", ""))))
            if self._accepted:
                self.stack.setCurrentIndex(2)
            return
        self.state = r
        self.can_write = bool(r.get("can_write", True))
        if not self._accepted or not r.get("accepted", True):
            self.stack.setCurrentIndex(0)
            return
        self.stack.setCurrentIndex(1)
        self._show_switch(r)
        self._show_status(r)
        if not self._pending:
            self._fill_settings(r)
        self._show_launch(r)
        self._show_games(r.get("games") or [])
        self._show_profiles()

    # ---------------------------------------------------------------- showing state
    def retheme(self) -> None:
        """The status colours are baked into rich text; MainWindow.set_theme calls this."""
        if self.state.get("ok"):
            self._show_status(self.state)

    switch_changed = Signal(bool)             # the master switch as the daemon reports it (the tray follows it)

    def _show_switch(self, r: dict) -> None:
        sw = r.get("switch") if isinstance(r.get("switch"), dict) else {}
        on = bool(sw.get("on"))
        t = theme()
        self.btn_switch.blockSignals(True)
        self.btn_switch.setChecked(on)
        self.btn_switch.blockSignals(False)
        self.btn_switch.setText(SWITCH_TEXT[on])
        self.btn_switch.setStyleSheet(f"QPushButton {{ color: {(t.green if on else t.dim).name()}; }}")
        self.btn_switch.setEnabled(self.can_write)
        self.switch_lbl.setText(str(sw.get("line") or ("On" if on else "Off")))
        advice = ""
        if on:
            # asks systemctl and reads /proc: at most every 10 s, not at every refresh
            games = bool((r.get("settings") or {}).get("games"))
            now = time.monotonic()
            cached = getattr(self, "_advice_cache", None)
            if cached is not None and cached[0] == games and now - cached[1] < 10.0:
                advice = cached[2]
            else:
                try:
                    advice = baconator.session_advice(
                        baconator.session_state(str(r.get("config_file") or baconator.DEFAULT_CONFIG_FILE)), [], games)
                except Exception:
                    advice = ""
                self._advice_cache = (games, now, advice)
        self.session_lbl.setText(advice)
        self.session_lbl.setVisible(bool(advice))
        self._show_clocks(r)
        if on != getattr(self, "_switch_seen", None):
            self._switch_seen = on
            self.switch_changed.emit(on)

    def _show_clocks(self, r: dict) -> None:
        has = isinstance(r.get("clocks"), dict)       # an older meat3d has no clock hold: the option is not offered
        clocks = r.get("clocks") if has else {}
        for w in (self.chk_hold, self.hold_lbl, self.clocks_lbl):
            w.setVisible(has)
        if not has:
            return
        hold = bool((r.get("settings") or {}).get("hold_clocks"))
        if not self._pending:
            self.chk_hold.blockSignals(True)
            self.chk_hold.setChecked(hold)
            self.chk_hold.blockSignals(False)
        self.chk_hold.setEnabled(self.can_write)
        lines = [str(clocks.get("line") or "")] + clockhold.status_rows_text(clocks)
        self.clocks_lbl.setText("\n".join(x for x in lines if x))

    def set_switch(self, on: bool) -> None:
        """The master switch: tell the daemon; after the first switch-on also give listed games the session
        variables (never without a games list) and say plainly what still needs a restart."""
        on = bool(on)

        def done(r: dict) -> None:
            if not r.get("ok"):
                self._say(f"Not switched: {r.get('msg', 'refused')}", bad=True)
                if self.state.get("ok"):
                    self._show_switch(self.state)
                return
            self.on_state(r)
            msg = str(r.get("msg") or "")
            if on and (r.get("settings") or {}).get("games"):
                cfg = str(r.get("config_file") or baconator.DEFAULT_CONFIG_FILE)
                try:
                    if not baconator.global_enabled():
                        baconator.set_global(True, cfg)
                        self.chk_every.blockSignals(True)
                        self.chk_every.setChecked(True)
                        self.chk_every.blockSignals(False)
                    applied = baconator.apply_to_session(cfg)
                    advice = baconator.session_advice(baconator.session_state(cfg), applied, True)
                except (OSError, ValueError) as e:
                    advice = f"The session file could not be written: {e}"
                self._advice_cache = (True, time.monotonic(), advice)
                if advice:
                    self.session_lbl.setText(advice)
                    self.session_lbl.setVisible(True)
            self._say(msg or ("On" if on else "Off"))
        self.link.request({"cmd": "baconator_switch", "on": on}, done)

    def _show_status(self, r: dict) -> None:
        t = theme()
        layer = r.get("layer") or {}
        if layer.get("installed"):
            ver = f" version {html.escape(str(layer['version']))}" if layer.get("version") else ""
            lib = f" ({html.escape(str(layer['library']))})" if layer.get("library") else ""
            self.layer_lbl.setText(f"<span style='color:{t.green.name()}'>Layer installed</span>{ver}{lib}")
        else:
            self.layer_lbl.setText(f"<span style='color:{t.amber.name()}'>{html.escape(INSTALL_HINT)}</span>")
        gpus = r.get("gpus") or []
        pair_r = r.get("pair") if isinstance(r.get("pair"), dict) else {}
        if gpus:
            # two identical cards share one name: the role and the address tell them apart
            rows = [f"{html.escape(str(g.get('name') or g.get('pci')))} "
                    f"<span style='color:{t.dim.name()}'>{html.escape(str(g.get('pci', '')))}"
                    f"{''.join(' · ' + role for role in core.gpu_roles(g, pair_r))}"
                    f"{' · integrated' if g.get('integrated') else ''}"
                    f"{' · boot display' if g.get('boot_vga') else ''}</span>" for g in gpus]
            self.gpus_lbl.setText("Graphics cards found:<br>" + "<br>".join(rows))
        else:
            self.gpus_lbl.setText("No graphics cards found.")
        pair = r.get("pair") or {}
        col = t.green if pair.get("ok") else t.amber
        warn_a = ""
        if pair.get("a_ambiguous"):
            # several discrete cards and Card A on Automatic: the layer chooses by its rule and logs a WARN
            n = len(pair.get("a_candidates") or [])
            warn_a = (f"<br><span style='color:{t.amber.name()}'>Card A is chosen automatically among {n} discrete "
                      f"GPUs: pick one under Card A to be sure</span>")
        self.pair_lbl.setText(f"<span style='color:{col.name()}'>{'●' if pair.get('ok') else '○'} "
                              f"{html.escape(str(pair.get('reason', '')))}</span>{warn_a}")

    def _fill_settings(self, r: dict) -> None:
        st = r.get("settings") or {}
        gpus = r.get("gpus") or []
        pair = r.get("pair") or {}
        sig = (tuple((g.get("pci"), g.get("name")) for g in gpus), st.get("gpu_a"), st.get("gpu_b"), pair.get("a"),
               pair.get("b"))
        if sig != self._gpu_sig:
            self._gpu_sig = sig
            names = {g.get("pci"): g.get("name") or g.get("pci") for g in gpus}
            for cmb, key in ((self.cmb_gpu_a, "gpu_a"), (self.cmb_gpu_b, "gpu_b")):
                cur = str(st.get(key) or "")
                cmb.blockSignals(True)
                cmb.clear()
                # Automatic names the card the layer will take (the daemon's pair, the layer's own rule)
                auto = str(pair.get(key[-1]) or "")
                cmb.addItem(f"Automatic ({names.get(auto, auto)}, {auto})" if auto and not cur and auto in names
                            else "Automatic", "")
                for g in gpus:
                    cmb.addItem(f"{g.get('name') or g.get('pci')} ({g.get('pci')})", g.get("pci"))
                if cur and cmb.findData(cur) < 0:
                    cmb.addItem(f"{cur} (not found)", cur)
                cmb.setCurrentIndex(max(0, cmb.findData(cur)))
                cmb.blockSignals(False)
        _fill_combo(self.cmb_mode, MODES, st.get("mode", "afr"))
        _fill_combo(self.cmb_exec, EXECS, st.get("exec", "owner"))
        _fill_combo(self.cmb_hud, HUDS, st.get("hud", "log"))
        _fill_combo(self.cmb_hud_pos, HUD_POS, st.get("hud_pos", "top-right"))
        _fill_combo(self.cmb_level, LEVELS, st.get("log_level", "info"))
        # a meat3d older than ruling 55 has no vsync setting (and would refuse it): the combo is not offered
        has_vsync = "vsync" in st
        for w in (self.cmb_vsync, self.vsync_lbl):
            w.setVisible(has_vsync)
        if has_vsync:
            _fill_combo(self.cmb_vsync, VSYNCS, str(st.get("vsync") or core.DEFAULTS["vsync"]))
        # ruling 66: the same for the history setting
        has_history = "history" in st
        for w in (self.cmb_history, self.history_lbl):
            w.setVisible(has_history)
        if has_history:
            _fill_combo(self.cmb_history, HISTORIES, str(st.get("history") or core.DEFAULTS["history"]))
        for cmb, items, key in ((self.cmb_depth, DEPTHS, "depth"), (self.cmb_pace, PACES, "pace"),
                                (self.cmb_latency, LATENCIES, "latency"), (self.cmb_latency_site, LATENCY_SITES, "latency_site"),
                                (self.cmb_present_queue, PRESENT_QUEUES, "present_queue"), (self.cmb_report, REPORTS, "report"),
                                (self.cmb_pace_policy, PACE_POLICIES, "pace_policy"), (self.cmb_depsync, DEPSYNCS, "depsync")):
            _fill_combo(cmb, items, str(st.get(key, core.DEFAULTS[key])))
        if not self.ed_audit.hasFocus():
            self.ed_audit.setText(str(st.get("audit", core.DEFAULTS["audit"])))
        if not self.ed_extra.hasFocus():
            self.ed_extra.setText(", ".join(str(x) for x in st.get("extra") or []))
        # a setting that is not at its default must not hide in a collapsed group
        if any(st.get(k, d) != d for k, d in core.DEFAULTS.items()
               if k in ("depth", "pace", "pace_policy", "latency", "latency_site", "present_queue", "report",
                          "depsync", "audit", "extra", "gpu_a", "gpu_b")):
            self.btn_adv.setText("Advanced ▸ (changed)" if not self.btn_adv.isChecked() else "Advanced ▾")
        else:
            self.btn_adv.setText("Advanced ▾" if self.btn_adv.isChecked() else "Advanced ▸")
        if not self.ed_pattern.hasFocus():
            self.ed_pattern.setText(str(st.get("pattern", "ab")))
        if not self.ed_games.hasFocus():
            self.ed_games.setText(", ".join(str(x) for x in st.get("games") or []))
        self.chk_same.blockSignals(True)
        self.chk_same.setChecked(bool(st.get("same_device")))
        self.chk_same.blockSignals(False)
        for cmb, key in ((self.cmb_gpu_a, "gpu_a"), (self.cmb_gpu_b, "gpu_b")):
            cmb.blockSignals(True)
            cmb.setCurrentIndex(max(0, cmb.findData(str(st.get(key) or ""))))
            cmb.blockSignals(False)
        self.settings_box.setEnabled(self.can_write)
        self.settings_box.setToolTip("" if self.can_write else "join the meat3 group to change anything here")

    def _show_launch(self, r: dict) -> None:
        text = str(r.get("launch_options") or "")
        if not text:
            try:
                text = baconator.launch_options(str(r.get("config_file") or baconator.DEFAULT_CONFIG_FILE))
            except ValueError:
                text = ""
        self.launch_lbl.setText(text)

    @staticmethod
    def details_tooltip(g: dict) -> str:
        """The figures that do not fit the table, for the program cell's tooltip (the CLI's detail lines)."""
        from meat3 import baconator as cli
        lines = [t.strip() for t in cli.detail_lines(g)]
        return "\n".join(lines)

    @staticmethod
    def why_text(g: dict) -> str:
        """The Why cell: with it / without it and why (the daemon's with_it / why), else the layer's off reason."""
        if "with_it" in g:
            why = str(g.get("why") or "")
            return ("with it" if g["with_it"] else "without it") + (f": {why}" if why else "")
        return str(g.get("off_reason") or "")

    def _show_games(self, games: list) -> None:
        self.table.setRowCount(len(games))
        for i, g in enumerate(games):
            if not isinstance(g, dict):
                continue
            exe = QTableWidgetItem(str(g.get("exe") or g.get("pid") or ""))
            tip = f"pid {g.get('pid')}" + (f", Steam app {g['steam_appid']}" if g.get("steam_appid") else "")
            more = self.details_tooltip(g)
            exe.setToolTip(tip + ("\n\n" + more if more else ""))
            h50, h99 = g.get("handover_ms_p50"), g.get("handover_ms_p99")
            cells = [exe, QTableWidgetItem(str(g.get("mode") or NONE_TEXT)), QTableWidgetItem(str(g.get("afr") or NONE_TEXT)),
                     QTableWidgetItem(self.why_text(g)), QTableWidgetItem(_num(g.get("fps_a"))),
                     QTableWidgetItem(_num(g.get("fps_b"))),
                     QTableWidgetItem(f"{_num(h50, 2)} / {_num(h99, 2)}"),
                     QTableWidgetItem(NONE_TEXT if g.get("handover_fail") is None else str(g["handover_fail"])),
                     QTableWidgetItem(str(g.get("b_state") or NONE_TEXT)),
                     QTableWidgetItem(f"{_num(g.get('age_p50_ms'))} / {_num(g.get('age_p99_ms'))}"),
                     QTableWidgetItem(_num(g.get("pace_uneven_pct"))),
                     QTableWidgetItem(str(g.get("profile") or "global"))]
            for c, it in enumerate(cells):
                if 4 <= c < len(COLUMNS) - 1:
                    it.setTextAlignment(Qt.AlignRight | Qt.AlignVCenter)
                    it.setFont(mono_font(-1))
                self.table.setItem(i, c, it)
        self.table.setVisible(bool(games))
        self.empty_lbl.setVisible(not games)

    # ---------------------------------------------------------------- per-game profiles
    def scan_steam(self, scanner=None) -> None:
        """One background scan of the Steam libraries for the Games list (never on the GUI thread)."""
        if self._steam_games is not None or self._scan_thread is not None:
            return
        self._scan_thread = _ScanThread(scanner or steamlib.scan, self)
        self._scan_thread.done.connect(self._steam_scanned)
        self._scan_thread.start()

    def _steam_scanned(self, r) -> None:
        self._steam_games = list(getattr(r, "games", []) or [])
        self._scan_thread = None
        self._show_profiles()

    def _show_profiles(self) -> None:
        profiles = self.state.get("profiles") if isinstance(self.state.get("profiles"), dict) else {}
        rows: list = []
        seen: set = set()
        for g in self._steam_games or []:
            rows.append((g.appid, g.name, list(g.exe_names)))
            seen.add(g.appid)
        for key in sorted(profiles):
            if key not in seen:
                prof = profiles[key] if isinstance(profiles[key], dict) else {}
                rows.append((key, str(prof.get("name") or key), list(prof.get("processes") or [])))
        # games with a profile first, then by name
        rows.sort(key=lambda x: (x[0] not in profiles, x[1].lower()))
        sel = self._game_rows[self.games_table.currentRow()][0] if 0 <= self.games_table.currentRow() < len(self._game_rows) else None
        self._game_rows = rows
        self.games_table.blockSignals(True)
        self.games_table.setRowCount(len(rows))
        for i, (key, name, exes) in enumerate(rows):
            prof = profiles.get(key) if isinstance(profiles.get(key), dict) else None
            progs = (prof or {}).get("processes") or exes[:1]
            for c, text in enumerate((name, key, ", ".join(str(x) for x in progs) or "(not found)",
                                      profile_summary(prof) if prof else "global settings")):
                it = QTableWidgetItem(text)
                if c == 3 and not prof:
                    it.setForeground(theme().dim)
                self.games_table.setItem(i, c, it)
            if key == sel:
                self.games_table.selectRow(i)
        self.games_table.blockSignals(False)
        self._games_sel()

    def _games_sel(self) -> None:
        r = self.games_table.currentRow()
        ok = 0 <= r < len(self._game_rows) and bool(self.games_table.selectedIndexes()) and self.can_write
        self.btn_profile.setEnabled(ok)
        profiles = self.state.get("profiles") or {}
        self.btn_profile_rm.setEnabled(ok and self._game_rows[r][0] in profiles)

    def edit_profile(self, row: int) -> Optional[ProfileDialog]:
        if not 0 <= row < len(self._game_rows):
            return None
        key, name, exes = self._game_rows[row]
        prof = (self.state.get("profiles") or {}).get(key)
        st = self.state.get("settings") or {}
        dlg = ProfileDialog(key, name, exes, prof, self, vsync="vsync" in st, history="history" in st)
        dlg.accepted.connect(lambda: self._send_profile(key, {**dlg.profile(), "name": name}))
        dlg.finished.connect(lambda _c: dlg.deleteLater())
        self.profile_dialog = dlg
        dlg.open()
        return dlg

    def _new_by_name(self) -> None:
        word = self.ed_new_game.text().strip()
        try:
            key = core.profile_key(word)
        except ValueError as e:
            self._say(str(e), bad=True)
            return
        if not any(r[0] == key for r in self._game_rows):
            self._game_rows.append((key, key, [key]))
            self.games_table.setRowCount(len(self._game_rows))
            for c, text in enumerate((key, key, key, "global settings")):
                self.games_table.setItem(len(self._game_rows) - 1, c, QTableWidgetItem(text))
        self.ed_new_game.clear()
        self.edit_profile(next(i for i, r in enumerate(self._game_rows) if r[0] == key))

    def remove_profile(self, row: int) -> None:
        if 0 <= row < len(self._game_rows):
            self._send_profile(self._game_rows[row][0], None)

    def _send_profile(self, key: str, prof: Optional[dict]) -> None:
        req = ({"cmd": "baconator_profile_del", "key": key} if prof is None else
               {"cmd": "baconator_profile_set", "key": key, "profile": prof})

        def done(r: dict) -> None:
            if r.get("ok"):
                self.on_state(r)
                self._say(f"Profile {'saved' if prof is not None else 'removed'}; it applies the next time the game starts")
            else:
                self._say(f"Not saved: {r.get('msg', 'refused')}", bad=True)
        self.link.request(req, done)

    # ---------------------------------------------------------------- editing
    def _say(self, text: str, bad: bool = False) -> None:
        t = theme()
        col = t.red if bad else t.dim
        self.msg.setText(f"<span style='color:{col.name()}'>{html.escape(text, quote=False)}</span>" if text else "")
        if text:
            self.status.emit(text)

    def _toggle_advanced(self, on: bool) -> None:
        self.advanced.setVisible(on)
        self.btn_adv.setText("Advanced ▾" if on else "Advanced ▸")

    def _send_extra(self) -> None:
        self._send({"extra": [s.strip() for s in core.EXTRA_SPLIT.split(self.ed_extra.text()) if s.strip()]})

    def _send_games(self) -> None:
        names = [s.strip() for s in self.ed_games.text().split(",") if s.strip()]
        self._send({"games": names})

    def pick_from_steam(self, scanner=None) -> SteamPickerDialog:
        """Open the Steam picker (not modal: the scan runs in the background); Add merges into the Games field."""
        names = [s.strip() for s in self.ed_games.text().split(",") if s.strip()]
        dlg = SteamPickerDialog(names, self, scanner)
        dlg.accepted.connect(lambda: self._steam_chosen(dlg.chosen()))
        self.steam_dialog = dlg
        dlg.finished.connect(lambda _c: dlg.deleteLater())
        dlg.open()
        return dlg

    def _steam_chosen(self, chosen: list) -> None:
        current = [s.strip() for s in self.ed_games.text().split(",") if s.strip()]
        merged = merge_games(current, chosen)
        if len(merged) > core.MAX_GAMES:
            self._say(f"Not added: the list would have {len(merged)} names, the most it takes is {core.MAX_GAMES}.", bad=True)
            return
        if merged == current:
            self._say("Those games are already in the list.")
            return
        self.ed_games.setText(", ".join(merged))
        self._send_games()

    def _send(self, settings: dict) -> None:
        cur = self.state.get("settings") or {}
        if all(cur.get(k) == v for k, v in settings.items()):
            return
        self._pending += 1

        def done(r: dict, sent=settings):
            self._pending -= 1
            if r.get("ok"):
                if "pair" in r or "settings" in r:
                    self.on_state(r)
                self._say("saved; it applies the next time a game starts")
                if "games" in sent:
                    self._drop_global(r.get("settings") if isinstance(r.get("settings"), dict) else sent,
                                      "The games list is empty, so \"In every listed game\" was switched off "
                                      "(it would load the layer into every Vulkan program).")
            else:
                self._say(f"Not saved: {r.get('msg', 'refused')}", bad=True)
                self._fill_settings(self.state)         # put the field back to what the daemon holds
        self.link.request({"cmd": "baconator_set", "settings": settings}, done)

    def _set_global(self, on: bool) -> None:
        games = (self.state.get("settings") or {}).get("games") or []
        try:
            if on and not games:
                raise ValueError("add at least one game to the list first, or the layer would load into every "
                                 "Vulkan program")
            baconator.set_global(on, str(self.state.get("config_file") or baconator.DEFAULT_CONFIG_FILE))
        except (OSError, ValueError) as e:
            self._say(f"Couldn't change it: {e}", bad=True)
            self.chk_every.blockSignals(True)
            self.chk_every.setChecked(baconator.global_enabled())
            self.chk_every.blockSignals(False)
            return
        self._say("The listed games will load the layer after you log out and back in." if on else
                  "No longer set for the session (after you log out and back in); use the launch options per game.")

    def _drop_global(self, settings: dict, why: str) -> None:
        try:
            if not baconator.drop_if_unlisted(settings):
                return
        except OSError as e:
            self._say(f"Couldn't remove the session file: {e}", bad=True)
            return
        self.chk_every.blockSignals(True)
        self.chk_every.setChecked(False)
        self.chk_every.blockSignals(False)
        self._say(why)
