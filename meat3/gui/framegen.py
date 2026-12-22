"""Frame generation page: the settings of meat3.core.framegen and the user's own DLSS files (meat3.core.dlss).

Sits under Experimental, behind the same notice as the Baconator page. Qt only here; every error is shown as
status text and never raised, so the page builds without a daemon, a second GPU or any file.
"""
from __future__ import annotations

import html
import os
from typing import Optional

import threading

from PySide6.QtCore import QTimer, Qt, Signal
from PySide6.QtWidgets import (QAbstractItemView, QCheckBox, QComboBox, QFileDialog, QFormLayout, QGroupBox,
                               QHBoxLayout, QHeaderView, QLabel, QLineEdit, QPushButton, QScrollArea, QSlider, QStackedWidget,
                               QTableWidget, QTableWidgetItem, QVBoxLayout, QWidget, QApplication)

from meat3.core import dlss, framegen, mvfetch, mvkit, steam

TITLE = "Framenator"            # the tab's name (the tester, 2026-12-19: a play on Baconator); the feature is still "frame generation" in text
VIEWER, LAYER_DIR = framegen.VIEWER, framegen.LAYER_DIR
BRIDGE, HELPER_DIR = framegen.BRIDGE, framegen.HELPER_DIR
GENERATORS = (("builtin", "meat3 (2× to 25×)"),
              ("amd", "AMD FSR 4 (trained model, needs DLSS + motion vectors)"))
AMD_MULT_TIP = "AMD's generator makes one in-between frame: 2×"
PARTS_TIP = ("Runs meat3's update, which installs meat3's own frame generation programs and AMD's two FSR 4 files "
             "(downloaded from AMD and checked). meat3d restarts at the end.")
MOTION_NOTE = (f"Games give their motion data through d4r (GPL-3.0, github.com/countervolts/d4r), version {mvfetch.VERSION}, "
               f"downloaded from its own page: {mvfetch.SIZE_TEXT}. It also needs NVIDIA's nvngx_dlss.dll and _nvngx.dll below.")
AUTO = ""   # item data of the "Automatic" entry
AMBER = "#d9a000"

GATE = """<h3>Frame generation is experimental</h3>
<p>It shows extra frames made on a second graphics card. Nothing happens until you start a game with the launch
option below.</p>
<p>Accept the notice on the <b>Hardware</b> page of this Experimental tab first; this page then unlocks.</p>"""


class _DropGroup(QGroupBox):
    """A group box that takes local .dll files dropped on it."""
    dropped = Signal(list)

    def __init__(self, title: str):
        super().__init__(title)
        self.setAcceptDrops(True)

    @staticmethod
    def _paths(event) -> list:
        return [u.toLocalFile() for u in event.mimeData().urls() if u.isLocalFile() and u.toLocalFile()]

    def dragEnterEvent(self, e):
        if self._paths(e):
            e.acceptProposedAction()
        else:
            e.ignore()

    def dropEvent(self, e):
        p = self._paths(e)
        if p:
            e.acceptProposedAction()
            self.dropped.emit(p)


class FrameGenPage(QWidget):
    status = Signal(str)
    open_experimental = Signal()
    osd_rows_changed = Signal()      # the "generated frames on the OSD" box changed: MangoHud's config needs regenerating
    install_requested = Signal()     # "Install missing parts": the window runs meat3's update (packaging/framegen.sh)
    _motion_done = Signal(str)

    def __init__(self, gpus: Optional[list] = None, config_path: Optional[str] = None,
                 dlss_dir: Optional[str] = None, gated: bool = False):
        super().__init__()
        self._config_path = config_path
        self._dlss_dir = dlss_dir
        self._rejected: list = []
        self._loading = True
        self._accepted = not gated
        if gpus is None:
            try:
                from meat3.core.baconator import sysfs_gpus
                gpus = sysfs_gpus()
            except Exception:
                gpus = []
        self.gpus = [g for g in gpus if isinstance(g, dict) and g.get("pci")]
        self.settings = framegen.defaults()
        self._load_note = ""
        self._motion_progress = -1       # bytes so far while downloading, else -1
        self._motion_done.connect(self._motion_finished)

        outer = QVBoxLayout(self)
        self.stack = QStackedWidget()
        outer.addWidget(self.stack)
        self.stack.addWidget(self._build_gate())
        self.area = QScrollArea()        # without it a small window squeezes the rows into each other
        self.area.setWidgetResizable(True)
        self.area.setFrameShape(QScrollArea.NoFrame)
        self.area.setWidget(self._build_body())
        self.stack.addWidget(self.area)
        self.stack.setCurrentIndex(1 if self._accepted else 0)

        self.reload()

    # ------------------------------------------------------------------ build
    def _build_gate(self) -> QWidget:
        w = QWidget()
        v = QVBoxLayout(w)
        lbl = QLabel(GATE)
        lbl.setWordWrap(True)
        lbl.setTextFormat(Qt.RichText)
        v.addWidget(lbl)
        h = QHBoxLayout()
        btn = QPushButton("Go to the notice")
        btn.clicked.connect(self.open_experimental)
        h.addWidget(btn)
        h.addStretch(1)
        v.addLayout(h)
        v.addStretch(1)
        return w

    def _gpu_combo(self) -> QComboBox:
        c = QComboBox()
        c.addItem("Automatic", AUTO)
        for g in self.gpus:
            c.addItem(f"{g.get('name', 'GPU')} ({g['pci']})", g["pci"])
        c.currentIndexChanged.connect(self._changed)
        return c

    def _check(self, text: str) -> QCheckBox:
        c = QCheckBox(text)
        c.toggled.connect(self._changed)
        return c

    @staticmethod
    def _style_table(t: QTableWidget, headers: list) -> None:
        t.setHorizontalHeaderLabels(headers)
        t.setEditTriggers(QAbstractItemView.NoEditTriggers)
        t.setSelectionMode(QAbstractItemView.NoSelection)
        t.verticalHeader().hide()
        t.horizontalHeader().setSectionResizeMode(1, QHeaderView.Stretch)

    def _build_body(self) -> QWidget:
        w = QWidget()
        v = QVBoxLayout(w)

        g = QGroupBox(TITLE)
        f = QFormLayout(g)
        self.cmb_gen = QComboBox()
        for key, label in GENERATORS:
            self.cmb_gen.addItem(label, key)
        self.cmb_gen.currentIndexChanged.connect(self._changed)
        f.addRow("Generator", self.cmb_gen)
        self.chk_enabled = self._check("Enable frame generation")
        f.addRow(self.chk_enabled)
        self.cmb_fg = self._gpu_combo()
        self.cmb_game = self._gpu_combo()
        f.addRow("Frame generation card", self.cmb_fg)
        f.addRow("Game card", self.cmb_game)
        self.sld_mult = QSlider(Qt.Horizontal)
        self.sld_mult.setRange(2, 25)
        self.lbl_mult = QLabel("")
        self.sld_mult.valueChanged.connect(self._changed)
        row = QHBoxLayout()
        row.addWidget(self.sld_mult, 1)
        row.addWidget(self.lbl_mult)
        f.addRow("Multiplier", row)
        self.cmb_quality = QComboBox()
        for q in range(4):
            self.cmb_quality.addItem(str(q), q)
        self.cmb_quality.currentIndexChanged.connect(self._changed)
        f.addRow("Quality", self.cmb_quality)
        self.chk_mv = self._check("Use the game's motion vectors (needs DLSS)")
        self.chk_reflex = self._check("Reflex low latency (needs DLSS)")
        self.chk_warp = self._check("Mouse warp (experimental, known to distort)")
        self.chk_vrr = self._check("VRR is switched off while playing (generated frames are not shown otherwise)")
        self.chk_vrr.setEnabled(False)
        self.chk_cap = self._check("Keep generated frame rate at or below the display's refresh rate")
        self.chk_cap.setToolTip("Caps the game's real frame rate at refresh rate ÷ multiplier, so real and generated "
                                "frames together never exceed what the monitor can show. Off: meat3's generator makes "
                                "every frame of the multiplier, but the monitor still shows only its own refresh rate.")
        self.chk_osd = self._check("Show generated frames on the in-game OSD")
        self.chk_osd.setToolTip("Adds 'Generated fps' and 'Shown fps' rows to the MangoHud OSD. meat3 updates its MangoHud "
                                "config by itself if you already generated one on the OSD tab.")
        for c in (self.chk_mv, self.chk_reflex, self.chk_warp, self.chk_vrr, self.chk_cap, self.chk_osd):
            f.addRow(c)
        v.addWidget(g)

        sg = QGroupBox("Setup")
        sv = QVBoxLayout(sg)
        self.lbl_parts = QLabel("")
        self.lbl_parts.setWordWrap(True)
        sv.addWidget(self.lbl_parts)
        h = QHBoxLayout()
        self.btn_parts = QPushButton("Install missing parts")
        self.btn_parts.setToolTip(PARTS_TIP)
        self.btn_parts.clicked.connect(self._install_parts)
        h.addWidget(self.btn_parts)
        self.btn_proton = QPushButton("Get Proton Experimental")
        self.btn_proton.setToolTip("AMD's FSR 4 model comes with Proton Experimental (free). This opens its install in Steam.")
        self.btn_proton.clicked.connect(self._get_proton)
        h.addWidget(self.btn_proton)
        h.addStretch(1)
        sv.addLayout(h)
        self.lbl_motion = QLabel("")
        self.lbl_motion.setWordWrap(True)
        sv.addWidget(self.lbl_motion)
        h = QHBoxLayout()
        self.btn_motion = QPushButton(f"Download motion data ({mvfetch.SIZE // 10**6} MB)")
        self.btn_motion.setToolTip(MOTION_NOTE)
        self.btn_motion.clicked.connect(self._download_motion)
        h.addWidget(self.btn_motion)
        h.addStretch(1)
        sv.addLayout(h)
        v.addWidget(sg)

        d = _DropGroup("DLSS (your own NVIDIA files)")
        d.dropped.connect(self.import_paths)
        dv = QVBoxLayout(d)
        self.chk_dlss = self._check("Use DLSS")
        dv.addWidget(self.chk_dlss)
        note = QLabel("NVIDIA's DLSS files are not included with meat3. Add your own copies here "
                      "(Browse, or drop them on this box). " + dlss.WHERE)
        note.setWordWrap(True)
        dv.addWidget(note)
        h = QHBoxLayout()
        self.btn_browse = QPushButton("Browse…")
        self.btn_browse.clicked.connect(self._browse)
        h.addWidget(self.btn_browse)
        h.addStretch(1)
        dv.addLayout(h)
        self.table = QTableWidget(0, 4)
        self._style_table(self.table, ["File", "What it is for", "Version", "Status"])
        self.table.setMinimumHeight(150)
        dv.addWidget(self.table)
        v.addWidget(d)

        st = QGroupBox("Steam")
        sv = QVBoxLayout(st)
        h = QHBoxLayout()
        self.cmb_steam = QComboBox()
        h.addWidget(self.cmb_steam, 1)
        self.btn_steam_setup = QPushButton("Set up in Steam")
        self.btn_steam_setup.setToolTip("Copies the launch option and opens the game's properties in Steam")
        self.btn_steam_setup.clicked.connect(self._steam_setup)
        h.addWidget(self.btn_steam_setup)
        self.btn_steam_play = QPushButton("Play")
        self.btn_steam_play.clicked.connect(self._steam_play)
        h.addWidget(self.btn_steam_play)
        sv.addLayout(h)
        self.lbl_steam = QLabel("")
        self.lbl_steam.setWordWrap(True)
        sv.addWidget(self.lbl_steam)
        option, self._launch_problem = steam.launch_option()
        h = QHBoxLayout()
        self.ed_launch = QLineEdit(option)
        self.ed_launch.setReadOnly(True)
        h.addWidget(self.ed_launch, 1)
        self.btn_copy = QPushButton("Copy")
        self.btn_copy.clicked.connect(self._copy)
        h.addWidget(self.btn_copy)
        sv.addLayout(h)
        v.addWidget(st)
        self._fill_steam()

        s = QGroupBox("Status")
        sv = QVBoxLayout(s)
        self.lbl_status = QLabel("")
        self.lbl_status.setWordWrap(True)
        self.lbl_status.setTextFormat(Qt.RichText)
        sv.addWidget(self.lbl_status)
        v.addWidget(s)
        v.addStretch(1)
        return w

    # ------------------------------------------------------------------ gate
    def set_experimental(self, accepted: bool) -> None:
        self._accepted = bool(accepted)
        self.stack.setCurrentIndex(1 if accepted else 0)

    # ------------------------------------------------------------------ settings
    def _dir(self) -> str:
        return self._dlss_dir or dlss.dlss_dir()

    def reload(self) -> None:
        """Fill the controls from the file; nothing is saved by this."""
        try:
            s, warns = framegen.load(self._config_path)
        except Exception as e:
            s, warns = framegen.defaults(), [str(e)]
        self.settings = s
        self._load_note = "; ".join(warns)
        self._loading = True
        try:
            self.chk_enabled.setChecked(bool(s["enabled"]))
            self.cmb_gen.setCurrentIndex(max(self.cmb_gen.findData(s.get("generator", "builtin")), 0))
            for cmb, key in ((self.cmb_fg, "fg_pci"), (self.cmb_game, "game_pci")):
                i = cmb.findData(s.get(key) or AUTO)
                cmb.setCurrentIndex(max(i, 0))
            self.sld_mult.setValue(int(s["mult"]))
            self.cmb_quality.setCurrentIndex(max(self.cmb_quality.findData(int(s["quality"])), 0))
            self.chk_mv.setChecked(bool(s["use_mv"]))
            self.chk_reflex.setChecked(bool(s["reflex"]))
            self.chk_warp.setChecked(bool(s["warp"]))
            self.chk_vrr.setChecked(True)
            self.chk_cap.setChecked(bool(s.get("cap_to_refresh", True)))
            self.chk_osd.setChecked(bool(s.get("osd_generated", False)))
            self.chk_dlss.setChecked(bool((s.get("dlss") or {}).get("enabled")))
            self._sync_enabled()
            self.lbl_mult.setText(f"{self.sld_mult.value()}×")
        finally:
            self._loading = False
        self.refresh_table()
        self.refresh_status()

    def _sync_enabled(self) -> None:
        on = self.chk_dlss.isChecked()
        why = "" if on else "Turn on \"Use DLSS\" below first."
        for c in (self.chk_mv, self.chk_reflex):
            c.setEnabled(on)
            c.setToolTip(why)
        amd = self._generator() == "amd"
        self.sld_mult.setEnabled(not amd)
        self.sld_mult.setToolTip(AMD_MULT_TIP if amd else "")
        self.refresh_parts()

    def _generator(self) -> str:
        return self.cmb_gen.currentData() or "builtin"

    def _prefix_dir(self) -> str:
        return os.path.join(framegen.state_dir(), "fghelper-prefix")

    def refresh_parts(self) -> None:
        """One line per thing still to do, each with its button; nothing about single files."""
        amd = self._generator() == "amd"
        try:
            missing = framegen.missing_parts(amd)
            proton = framegen.find_proton(os.environ) if amd else ""
            model = framegen.find_model(os.environ, proton, HELPER_DIR, self._prefix_dir()) if amd else "-"
            motion_todo = mvkit.missing(self._dir()) if self.chk_mv.isChecked() else []
            kit = mvkit.kit_dir()
        except Exception as e:
            missing, proton, model, motion_todo, kit = [f"check failed: {e}"], "", "-", [], ""
        need_proton = amd and not (model and proton)      # as preflight(): either one missing gives the "Get Proton Experimental" warning
        if missing:
            self.lbl_parts.setText("Some parts of frame generation are not installed yet. Press \"Install missing parts\".")
        elif need_proton:
            self.lbl_parts.setText("AMD's FSR 4 model is missing: it comes with Proton Experimental. Press \"Get Proton Experimental\", "
                                   "let Steam install it, then come back.")
        else:
            self.lbl_parts.setText("All parts are installed.")
        self.btn_parts.setVisible(bool(missing))
        self.btn_proton.setVisible(not missing and need_proton)
        if self._motion_progress >= 0:
            text = f"Downloading motion data: {self._motion_progress * 100 // mvfetch.SIZE}%"
        elif not self.chk_mv.isChecked():
            text = ""
        elif not kit:
            text = "Motion data files: not downloaded yet. " + MOTION_NOTE
        elif motion_todo:
            text = "Motion data files: downloaded. Still to do: " + "; ".join(motion_todo)
        else:
            text = f"Motion data files: ready (d4r {mvfetch.VERSION})."
        self.lbl_motion.setText(text)
        self.lbl_motion.setVisible(bool(text))
        self.btn_motion.setVisible(self.chk_mv.isChecked() and not kit and self._motion_progress < 0)

    def _install_parts(self) -> None:
        self.btn_parts.setEnabled(False)
        self.install_requested.emit()

    def _get_proton(self) -> None:
        problem = steam.open_link("install", steam.PROTON_EXPERIMENTAL)
        self.status.emit(problem or "Steam asked to install Proton Experimental")

    def _download_motion(self) -> None:
        if self._motion_progress >= 0:
            return
        self._motion_progress = 0
        self.btn_motion.setVisible(False)

        def progress(n):
            self._motion_progress = n

        def work():
            try:
                why = mvfetch.install(mvkit.user_kit(), progress=progress)
            except Exception as e:      # never into Qt's event loop
                why = str(e)
            self._motion_done.emit(why)

        threading.Thread(target=work, name="mvfetch", daemon=True).start()
        self._motion_timer = QTimer(self)
        self._motion_timer.timeout.connect(self.refresh_parts)
        self._motion_timer.start(500)

    def _motion_finished(self, why: str) -> None:
        self._motion_progress = -1
        if getattr(self, "_motion_timer", None):
            self._motion_timer.stop()
        self.status.emit(f"Motion data files: {why}" if why else "Motion data files downloaded")
        self.refresh_parts()
        self.refresh_status()

    def _changed(self, *_a) -> None:
        if self._loading:
            return
        self._sync_enabled()
        on = self.chk_dlss.isChecked()
        if not on:
            self._loading = True
            self.chk_mv.setChecked(False)
            self.chk_reflex.setChecked(False)
            self._loading = False
        self.lbl_mult.setText(f"{self.sld_mult.value()}×")
        s = dict(self.settings)
        s.update(generator=self._generator(), enabled=self.chk_enabled.isChecked(),
                 fg_pci=self.cmb_fg.currentData() or "", game_pci=self.cmb_game.currentData() or "",
                 mult=self.sld_mult.value(), quality=self.cmb_quality.currentData(),
                 use_mv=on and self.chk_mv.isChecked(), reflex=on and self.chk_reflex.isChecked(),
                 warp=self.chk_warp.isChecked(), vrr_off=self.chk_vrr.isChecked(),
                 cap_to_refresh=self.chk_cap.isChecked(), osd_generated=self.chk_osd.isChecked())
        osd_was = bool(self.settings.get("osd_generated", False))
        d = dict(s.get("dlss") or {})
        d["enabled"] = on
        s["dlss"] = d
        try:
            s, warns = framegen.normalise(s)
        except Exception as e:
            self._set_status([f"settings not valid: {e}"])
            return
        self.settings = s
        try:
            framegen.save(s, self._config_path)
            self._load_note = "; ".join(w for w in warns if "generator" in w)
            if bool(s.get("osd_generated", False)) != osd_was:
                self.osd_rows_changed.emit()
        except Exception as e:
            self._load_note = f"cannot save settings: {e}"
        self.refresh_status()

    # ------------------------------------------------------------------ DLSS files
    def _browse(self) -> None:
        paths, _ = QFileDialog.getOpenFileNames(self, "Add DLSS files", "", "DLSS files (*.dll)")
        if paths:
            self.import_paths(paths)

    def import_paths(self, paths) -> list:
        try:
            res = dlss.import_files([str(p) for p in paths], self._dir())
        except Exception as e:
            res = [{"name": "", "ok": False, "problem": f"import failed: {e}"}]
        self._rejected = [r for r in res if not r.get("ok")]
        self.refresh_table()
        self.refresh_status()
        self.status.emit(f"{len(res) - len(self._rejected)} of {len(res)} DLSS file(s) added")
        return res

    def refresh_table(self) -> None:
        try:
            inst = dlss.installed(self._dir())
        except Exception:
            inst = []
        by_name = {r.get("name", ""): r for r in inst}
        rows = []
        for name in dlss.ALLOWED:  # always one row per file meat3 knows, so it is clear what is missing and what it is for
            purpose, required = dlss.PURPOSE.get(name, ("", False))
            r = by_name.get(name)
            if r is None:
                status = "Missing (required)" if required else "Not added (optional)"
            else:
                status = "Installed" if r.get("ok") else str(r.get("problem", ""))
            rows.append((name, purpose, (r or {}).get("version", ""), status))
        rows += [(r.get("name") or "?", "", "", "Rejected: " + str(r.get("problem", ""))) for r in self._rejected]
        self.table.setRowCount(len(rows))
        for i, row in enumerate(rows):
            for j, t in enumerate(row):
                self.table.setItem(i, j, QTableWidgetItem(t))

    # ------------------------------------------------------------------ Steam
    def _fill_steam(self) -> None:
        try:
            games = steam.installed_games()
        except Exception:
            games = []
        self.cmb_steam.clear()
        for g in games:
            self.cmb_steam.addItem(g["name"], g["appid"])
        self.cmb_steam.setCurrentIndex(max(self.cmb_steam.findData(os.environ.get("MEAT3_FG_STEAM_APP", "")), 0) if games else -1)
        for w in (self.cmb_steam, self.btn_steam_play):
            w.setEnabled(bool(games))
        self.btn_steam_setup.setEnabled(bool(games) and not self._launch_problem)
        if self._launch_problem:
            self.lbl_steam.setText(self._launch_problem + ".")
        elif not games:
            self.lbl_steam.setText("No Steam games found.")
        else:
            self.lbl_steam.setText("Once per game: press \"Set up in Steam\", then paste into the Launch Options box that opens. "
                                   "After that, Play here or in Steam starts it with frame generation. "
                                   "Frames are only generated in games that give meat3 their motion data: Subnautica 2, and The Witcher 3 "
                                   "with the game's own frame generation off and Anti-aliasing on FSR or XeSS, not DLSS. Other games start normally. "
                                   "Known online games with cheat protection start without it, but meat3 cannot know them all: "
                                   "do not use this in online games that ban for modifications.")

    def _steam_setup(self) -> None:
        QApplication.clipboard().setText(self.ed_launch.text())
        problem = steam.open_link("gameproperties", self.cmb_steam.currentData() or "")
        self.status.emit(problem or "Copied. Paste it into Launch Options in the Steam window")

    def _steam_play(self) -> None:
        problem = steam.open_link("rungameid", self.cmb_steam.currentData() or "")
        self.status.emit(problem or f"Starting {self.cmb_steam.currentText()} through Steam")

    # ------------------------------------------------------------------ status
    def _copy(self) -> None:
        QApplication.clipboard().setText(self.ed_launch.text())
        self.status.emit("Launch option copied")

    def refresh_status(self) -> None:
        try:
            proton = framegen.find_proton(os.environ)
            model = framegen.find_model(os.environ, proton, HELPER_DIR, self._prefix_dir())
            problems = list(framegen.preflight(self.settings, gpus=self.gpus, viewer=VIEWER, layer_dir=LAYER_DIR,
                                               dlss_dir=self._dir(), bridge=BRIDGE, helper_dir=HELPER_DIR,
                                               prefix_dir=self._prefix_dir(),
                                               proton_dir=proton, model=model))
        except Exception as e:
            problems = [f"check failed: {e}"]
        if self._load_note:
            problems.append(self._load_note)
        self._set_status(problems)

    def _set_status(self, problems: list) -> None:
        if problems:
            body = "<br>".join("• " + html.escape(str(p)) for p in problems)
            self.lbl_status.setText(f'<span style="color:{AMBER}">{body}</span>')
        else:
            self.lbl_status.setText("Ready")
