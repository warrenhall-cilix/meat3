"""meat³ GUI entry point:  python3 -m meat3.gui [--socket PATH] [--light] [--hidden]"""
from __future__ import annotations

import argparse
import os
import signal
import sys
import time
from typing import Optional

from PySide6.QtCore import QByteArray, QProcess, QTimer
from PySide6.QtGui import QActionGroup, QKeySequence, QPainter
from PySide6.QtWidgets import (QApplication, QFrame, QHBoxLayout, QLabel, QMainWindow, QMenu,
                               QMessageBox, QPushButton, QStatusBar, QSystemTrayIcon, QTabWidget,
                               QVBoxLayout, QWidget)

from meat3.gui.baconator import BaconatorPage, TITLE as BACONATOR_TITLE
from meat3.gui.framegen import FrameGenPage, TITLE as FRAMEGEN_TITLE
from meat3.gui.client import DaemonLink, default_socket_path
from meat3.gui.cores import CoresPage
from meat3.gui.experimental import ExperimentalPage
from meat3.gui.graphs import GraphsPage
from meat3.gui.common import (THEMES, KdeSchemeWatcher, SensorStore, app_icon, apply_theme,
                              install_none_refcount_guard, install_wheel_guard, paint_backdrop, setting_bool, settings, theme,
                              theme_name)
from meat3.gui.osd import OsdPage, OsdStyle, OverlayWindow
from meat3.gui.overlay_proc import OverlayProxy, want_separate_process
from meat3.gui.overclock import OverclockPage
from meat3.gui.sensors import SensorsPage
from meat3.gui.system import SystemPage, TITLE as SYSTEM_TITLE
from meat3.gui.update import UpdateDialog

APP_TITLE = "meat³"


def installed_version() -> Optional[str]:
    """The VERSION the installer wrote next to the package this GUI was started from (None in a dev tree)."""
    import meat3
    try:
        with open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(meat3.__file__))), "VERSION")) as f:
            return f.read().strip() or None
    except OSError:
        return None


class Banner(QFrame):
    def __init__(self, on_retry, parent=None):
        super().__init__(parent)
        self.setObjectName("banner")
        h = QHBoxLayout(self)
        h.setContentsMargins(12, 8, 8, 8)
        self.text = QLabel()
        self.text.setObjectName("bannerText")
        self.text.setWordWrap(True)
        h.addWidget(self.text, 1)
        self.retry = QPushButton("Retry now")
        self.retry.clicked.connect(on_retry)
        h.addWidget(self.retry)

    def show_error(self, path: str, why: str):
        self.text.setText(f"<b>Daemon not running</b> — cannot reach <code>{path}</code>: {why}.<br>"
                          f"Start it with <code>sudo systemctl start meat3d</code> "
                          f"(or <code>python3 -m meat3.core.mockd --socket {path}</code> for the mock). "
                          f"Retrying every 2 s…")
        self.show()


class MainWindow(QMainWindow):
    def __init__(self, socket_path: str, dark="dark"):
        super().__init__()
        self.setWindowTitle(APP_TITLE)
        self.setWindowIcon(app_icon())
        self.quitting = False
        self.started_version = installed_version()
        self.socket_path = socket_path
        self.store = SensorStore(self)
        self.osd_style = OsdStyle()
        self.link = DaemonLink(socket_path, interval=min(1.0, self.osd_style.rate_ms / 1000), parent=self)
        if want_separate_process(QApplication.platformName()):    # Wayland: corner placement needs X11
            self.overlay = OverlayProxy(self.store, self.osd_style, socket_path, self)
        else:
            self.overlay = OverlayWindow(self.store, self.osd_style)

        central = QWidget()
        v = QVBoxLayout(central)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(0)
        self.banner = Banner(self.link.retry)
        self.banner.hide()
        bw = QWidget()
        bl = QVBoxLayout(bw)
        bl.setContentsMargins(8, 8, 8, 0)
        bl.addWidget(self.banner)
        v.addWidget(bw)
        self.banner_wrap = bw
        bw.hide()

        self.tabs = QTabWidget()
        self.tabs.setDocumentMode(True)
        self.sensors = SensorsPage(self.store, self.link)
        self.graphs = GraphsPage(self.store)
        self.cores = CoresPage(self.store)
        self.overclock = OverclockPage(self.store, self.link)
        self.osd = OsdPage(self.store, self.link, self.sensors.model, self.overlay, self.osd_style)
        self.tabs.addTab(self.sensors, "Sensors")
        self.tabs.addTab(self.graphs, "Graphs")
        self.tabs.addTab(self.cores, "Cores")
        self.tabs.addTab(self.overclock, "Overclock")
        self.tabs.addTab(self.osd, "OSD")
        # Wendy's Double Baconator sits under Experimental: one top-level tab, two pages inside it.
        self.baconator = BaconatorPage(self.link)
        self.experimental = ExperimentalPage(self.link)
        self.exp_tabs = QTabWidget()
        self.exp_tabs.setDocumentMode(True)
        self.exp_tabs.addTab(self.experimental, "Hardware")
        self.exp_tabs.addTab(self.baconator, BACONATOR_TITLE)
        self.framegen = FrameGenPage(gated=True)
        self.framegen.osd_rows_changed.connect(self.osd.regenerate_if_present)
        self.exp_tabs.addTab(self.framegen, FRAMEGEN_TITLE)
        self.experimental.accepted_changed.connect(self.framegen.set_experimental)
        self.framegen.open_experimental.connect(lambda: self.show_page(self.experimental))
        self.framegen.install_requested.connect(self.install_framegen)
        self.tabs.addTab(self.exp_tabs, "Experimental")
        self.system = SystemPage(self.link)
        self.tabs.addTab(self.system, SYSTEM_TITLE)
        self.experimental.accepted_changed.connect(self.overclock.set_experimental)
        self.experimental.accepted_changed.connect(self.baconator.set_experimental)
        self.baconator.open_experimental.connect(lambda: self.show_page(self.experimental))
        v.addWidget(self.tabs, 1)
        self.setCentralWidget(central)

        sb = QStatusBar()
        self.setStatusBar(sb)
        self.conn_lbl = QLabel("connecting…")
        self.poll_lbl = QLabel("")
        self.log_lbl = QLabel("")
        self.guard_btn = QPushButton("")
        self.guard_btn.setFlat(True)
        self.guard_btn.setObjectName("guardAlert")
        self.guard_btn.setStyleSheet("#guardAlert { color: #ff5c5c; font-weight: bold; }")
        self.guard_btn.setToolTip("A safety guard changed a setting; click for details, restore or dismiss")
        self.guard_btn.hide()
        self.guard_btn.clicked.connect(self.show_guards)
        sb.addPermanentWidget(self.guard_btn)
        self.upd_btn = QPushButton("")
        self.upd_btn.setFlat(True)
        self.upd_btn.hide()
        self.upd_btn.clicked.connect(self.show_updates)
        sb.addPermanentWidget(self.upd_btn)
        self.restart_btn = QPushButton("⟳ Restart meat³ to finish the update")
        self.restart_btn.setFlat(True)
        self.restart_btn.hide()
        self.restart_btn.clicked.connect(self.restart)
        sb.addPermanentWidget(self.restart_btn)
        sb.addPermanentWidget(self.log_lbl)
        sb.addPermanentWidget(self.poll_lbl)
        sb.addPermanentWidget(self.conn_lbl)

        for page in (self.sensors, self.graphs, self.cores, self.overclock, self.osd, self.system, self.baconator):
            page.status.connect(lambda m: self.statusBar().showMessage(m, 6000))
        self.sensors.osd_toggle_requested.connect(self._osd_toggle_item)
        self.sensors.graph_ids = self.graphs.ids
        self.sensors.graph_toggle_requested.connect(
            lambda sid, add: self.graphs.add_sensor(sid) if add else self.graphs.remove_sensor(sid))
        self.cores.osd_toggle_requested.connect(self._osd_toggle_item)
        self.osd.style_changed.connect(self._style_changed)
        self.link.connected.connect(self._on_connected)
        self.link.disconnected.connect(self._on_disconnected)
        self._alerts = []
        self.link.snapshot.connect(self._on_snapshot)
        self.link.osd_state.connect(self._on_osd_state)
        self.store.logging_changed.connect(self._on_logging)

        self._build_menu(dark)
        self._build_tray()
        # "System" theme: follow Plasma colour scheme / accent / widget style changes live
        self.kde_watch = KdeSchemeWatcher(self)
        self.kde_watch.changed.connect(lambda: self.set_theme("system") if theme().native else None)
        self.resize(1180, 820)
        st = settings()
        geo = st.value("window/geometry")
        if isinstance(geo, QByteArray):
            self.restoreGeometry(geo)
        self.tabs.setCurrentIndex(int(st.value("window/tab", 0)))

    # ---------------------------------------------------------------- UI chrome
    def _build_menu(self, dark: bool):
        mb = self.menuBar()
        m = mb.addMenu("&File")
        m.addAction("Hide to tray", self.hide).setShortcut(QKeySequence("Ctrl+W"))
        a = m.addAction("&Quit", self.quit)
        a.setShortcut(QKeySequence.Quit)
        m = mb.addMenu("&View")
        tm = m.addMenu("Theme")
        grp = QActionGroup(self)
        self.theme_actions = {}
        for key, label in THEMES.items():
            a = tm.addAction(label, lambda k=key: self.set_theme(k))
            a.setCheckable(True)
            a.setChecked(key == theme_name(dark))
            grp.addAction(a)
            self.theme_actions[key] = a
        m.addSeparator()
        for i, name in enumerate(("Sensors", "Graphs", "Cores", "Overclock", "OSD", "Experimental")):
            a = m.addAction(name, lambda i=i: self.tabs.setCurrentIndex(i))
            a.setShortcut(QKeySequence(f"Ctrl+{i + 1}"))
        a = m.addAction(BACONATOR_TITLE, lambda: self.show_page(self.baconator))
        a.setShortcut(QKeySequence("Ctrl+7"))
        a = m.addAction(SYSTEM_TITLE, lambda: self.show_page(self.system))
        a.setShortcut(QKeySequence("Ctrl+8"))
        m = mb.addMenu("&OSD")
        self.act_osd = m.addAction("OSD enabled", self.toggle_osd)
        self.act_osd.setCheckable(True)
        m = mb.addMenu("&Help")
        m.addAction("Check for updates…", self.show_updates)
        m.addAction("About meat³", self._about)

    def show_page(self, page) -> None:
        """Bring a page to the front, whether it is a top-level tab or one of the pages under Experimental."""
        i = self.exp_tabs.indexOf(page)
        if i >= 0:
            self.exp_tabs.setCurrentIndex(i)
            page = self.exp_tabs
        self.tabs.setCurrentIndex(self.tabs.indexOf(page))

    def _tray_bcn_open(self) -> None:
        """Tray: bring the window up on the Baconator page (Experimental > Wendy's Double Baconator, the switch at
        its top)."""
        self.showNormal()
        self.raise_()
        self.activateWindow()
        self.show_page(self.baconator)

    def _tray_bcn_show(self, on: bool) -> None:
        if getattr(self, "tray_bcn", None) is None:
            return
        self.tray_bcn.blockSignals(True)
        self.tray_bcn.setChecked(bool(on))
        self.tray_bcn.blockSignals(False)
        self.tray_bcn.setText("Wendy's Double Baconator: " + ("On" if on else "Off"))

    def _tray_bcn_refresh(self) -> None:
        def done(r: dict) -> None:
            ok = bool(r.get("ok")) and isinstance(r.get("switch"), dict)
            self.tray_bcn.setEnabled(ok and bool(r.get("can_write", True)))
            if ok:
                self._tray_bcn_show(bool(r["switch"].get("on")))
        if getattr(self.link, "is_connected", True):
            self.link.request({"cmd": "baconator_get"}, done)

    def _tray_bcn_toggled(self) -> None:
        self.baconator.set_switch(self.tray_bcn.isChecked())

    def _build_tray(self):
        self.tray: Optional[QSystemTrayIcon] = None
        if not QSystemTrayIcon.isSystemTrayAvailable():
            return
        self.tray = QSystemTrayIcon(app_icon(), self)
        self.tray.setToolTip(APP_TITLE)
        menu = QMenu()
        self.tray_show = menu.addAction("Hide window", self.toggle_window)
        self.tray_osd = menu.addAction("OSD enabled", self.toggle_osd)
        self.tray_osd.setCheckable(True)
        # the Baconator's master switch (docs/baconator.md "The switch"); its state is asked for when the menu opens
        self.tray_bcn = menu.addAction("Wendy's Double Baconator", self._tray_bcn_toggled)
        self.tray_bcn.setCheckable(True)
        self.tray_bcn.setEnabled(False)
        menu.aboutToShow.connect(self._tray_bcn_refresh)
        self.baconator.switch_changed.connect(self._tray_bcn_show)
        # ... and the page itself, under Experimental (show_page)
        self.tray_bcn_open = menu.addAction(BACONATOR_TITLE + "…", self._tray_bcn_open)
        menu.addSeparator()
        menu.addAction("Quit", self.quit)
        self.tray.setContextMenu(menu)
        self.tray_menu = menu
        self.tray.activated.connect(lambda r: self.toggle_window() if r == QSystemTrayIcon.Trigger else None)
        self.tray.show()

    def toggle_window(self):
        if self.isVisible() and not self.isMinimized():
            self.hide()
        else:
            self.showNormal()
            self.raise_()
            self.activateWindow()

    def showEvent(self, e):
        super().showEvent(e)
        if self.tray:
            self.tray_show.setText("Hide window")

    def hideEvent(self, e):
        super().hideEvent(e)
        if self.tray:
            self.tray_show.setText("Show window")

    def set_dark(self, dark: bool):          # legacy entry point
        self.set_theme("dark" if dark else "light")

    def set_theme(self, name: str):
        name = theme_name(name)
        apply_theme(name)
        st = settings()
        st.setValue("theme/name", name)
        st.setValue("theme/dark", name != "light")
        if name in getattr(self, "theme_actions", {}):
            self.theme_actions[name].setChecked(True)
        self.update()
        self.sensors.model.repaint_all()      # colours are computed in data(); keep expansion
        self.overclock.signature = ()       # rebuild rows so danger colours follow the theme
        self.overclock.refresh()
        self.baconator.retheme()

    def paintEvent(self, e):
        if theme().glass:
            p = QPainter(self)
            paint_backdrop(p, self.rect())
            p.end()
        else:
            super().paintEvent(e)

    def show_guards(self):
        from meat3.gui.guards import GuardDialog
        dlg = getattr(self, "_guard_dlg", None)
        if dlg is None or not dlg.isVisible():
            self._guard_dlg = dlg = GuardDialog(self.link, self)
        dlg.load(self._alerts)
        dlg.show()
        dlg.raise_()

    def _on_alerts(self, alerts: list):
        seen = getattr(self, "_alert_ids", set())
        new = [e for e in alerts if e.get("id") not in seen]
        self._alert_ids = seen | {e.get("id") for e in alerts}
        self._alerts = alerts
        if alerts:
            e = alerts[-1]
            self.guard_btn.setText(f"⚠ Guard tripped: {e.get('guard', '')} ({len(alerts)})")
        self.guard_btn.setVisible(bool(alerts))
        dlg = getattr(self, "_guard_dlg", None)
        if dlg is not None and dlg.isVisible():
            dlg.load(alerts)
        if new and seen:                      # not the backlog at connect time: say it out loud
            from meat3.gui.guards import alert_text
            self.statusBar().showMessage("⚠ " + alert_text(new[-1]), 15000)

    def install_framegen(self):
        """The Framenator tab's "Install missing parts": meat3's update installs them (packaging/framegen.sh)."""
        def done(r):
            self.statusBar().showMessage(("Installing frame generation: " + str(r.get("msg", ""))) if r.get("ok")
                                         else f"Could not start the install: {r.get('msg', '')}", 15000)
            if r.get("ok"):
                self.show_updates()
        self.link.request({"cmd": "update_start"}, done)

    def show_updates(self):
        dlg = getattr(self, "_upd_dlg", None)
        if dlg is None or not dlg.isVisible():
            self._upd_dlg = dlg = UpdateDialog(self.link, self)
        dlg.show()
        dlg.raise_()

    def _poll_updates(self):
        def done(u):
            inst = u.get("installed") if u.get("ok") else None
            self.restart_btn.setVisible(bool(self.started_version and inst and inst != "unknown"
                                             and inst != self.started_version and not u.get("running")))
            n = u.get("behind") if u.get("ok") else None
            busy = u.get("ok") and u.get("running")
            rel = (u.get("releases") or [None])[0] if u.get("ok") else None
            self.upd_btn.setText("⬆ updating…" if busy else f"⬆ {rel} available" if rel else
                                 f"⬆ {n} update{'s' * (n != 1)} available" if n else "")
            self.upd_btn.setVisible(bool(busy or n))
        if self.link.is_connected:
            self.link.request({"cmd": "update_status"}, done)

    def restart(self):
        """Start a fresh GUI from the installed copy, then quit this (older) one."""
        launcher = "/usr/local/bin/meat3"
        if os.path.exists(launcher):
            ok = QProcess.startDetached(launcher, ["--socket", self.socket_path])
        else:
            ok = QProcess.startDetached(sys.executable, ["-m", "meat3.gui", "--socket", self.socket_path])
        ok = ok[0] if isinstance(ok, tuple) else ok
        if ok:
            self.quit()
        else:
            self.statusBar().showMessage("Couldn't start a new meat³ window; close and reopen it", 8000)

    def _about(self):
        QMessageBox.about(self, "About meat³",
                          "<h3>meat³</h3><p>Linux hardware monitor &amp; overclocking tool.</p>"
                          f"<p>Daemon socket: <code>{self.socket_path}</code><br>"
                          f"Daemon: {self.link.hello.get('version', '?')} on {self.link.hello.get('host', '?')}</p>")

    # ---------------------------------------------------------------- daemon events
    def _on_connected(self, hello: dict):
        self.banner_wrap.hide()
        self.banner.hide()
        kinds = {b.get("name", ""): b.get("kind", "") for b in hello.get("backends", [])}
        # device badge colours: tree device names are matched against backend names
        self.sensors.model.device_kinds = {}
        self._backend_kinds = kinds
        self.conn_lbl.setText(f"● {hello.get('host', '?')} · v{hello.get('version', '?')} · "
                              f"{len(hello.get('backends', []))} devices")
        self.conn_lbl.setStyleSheet(f"color:{theme().green.name()}")
        self.statusBar().showMessage("Connected to daemon", 4000)
        QTimer.singleShot(1500, self._poll_updates)
        QTimer.singleShot(500, self.experimental.poll_once)

    def _on_disconnected(self, why: str):
        self.banner.show_error(self.socket_path, why)
        self.banner_wrap.show()
        self.conn_lbl.setText("● daemon not running")
        self.conn_lbl.setStyleSheet(f"color:{theme().red.name()}")
        self.poll_lbl.setText("")
        self.store.mark_stale()
        self._update_overlay_visibility()

    def _on_snapshot(self, snap: dict):
        kinds = getattr(self, "_backend_kinds", {})
        if kinds:
            for path, node in self.sensors.model.groups.items():
                if node.kind == "device" and node.name not in self.sensors.model.device_kinds:
                    for bname, kind in kinds.items():
                        if bname and bname.lower() in node.name.lower():
                            self.sensors.model.device_kinds[node.name] = kind
        self.store.ingest(snap)
        self._on_alerts(snap.get("alerts") or [])
        self.poll_lbl.setText(f"{len(self.store.sensors)} sensors · {time.strftime('%H:%M:%S', time.localtime(self.store.t))}")

    def _on_osd_state(self, osd: dict):
        en = bool(osd.get("enabled"))
        self.act_osd.setChecked(en)
        if self.tray:
            self.tray_osd.setChecked(en)
            self.tray.setIcon(app_icon())
        self.sensors.model.set_osd_items(osd.get("items") or [])
        self.cores.set_osd_items(osd.get("items") or [])
        self._update_overlay_visibility()

    def _update_overlay_visibility(self):
        want = (self.link.is_connected and bool(self.link.osd.get("enabled"))
                and self.osd_style.desktop)
        if want and not self.overlay.isVisible():
            self.overlay.refresh()
            self.overlay.show()
        elif not want and self.overlay.isVisible():
            self.overlay.hide()

    def _style_changed(self):
        self.link.set_interval(min(1.0, self.osd_style.rate_ms / 1000))
        self._update_overlay_visibility()

    def _on_logging(self, on: bool, path: str):
        self.log_lbl.setText(f"● logging to {path}" if on else "")
        self.log_lbl.setStyleSheet(f"color:{theme().accent.name()}")

    def _osd_toggle_item(self, sid: str, add: bool):
        (self.osd.add_ids if add else self.osd.remove_ids)([sid])
        self.sensors.model.set_osd_items(self.osd.items)
        self.cores.set_osd_items(self.osd.items)

    def toggle_osd(self):
        def done(r):
            if r.get("ok"):
                self.link.osd = dict(self.link.osd, enabled=bool(r.get("enabled")))
                self._on_osd_state(self.link.osd)
                self.osd.on_osd_state(self.link.osd)
                self.statusBar().showMessage("OSD " + ("enabled" if r.get("enabled") else "disabled"), 3000)
            else:
                self.statusBar().showMessage(f"osd_toggle failed: {r.get('msg')}", 6000)
        self.link.request({"cmd": "osd_toggle"}, done)

    # ---------------------------------------------------------------- lifecycle
    def start(self):
        self.link.start()
        self._upd_timer = QTimer(self)
        self._upd_timer.timeout.connect(self._poll_updates)
        self._upd_timer.start(60_000)

    def closeEvent(self, e):
        if self.tray is not None and self.tray.isVisible() and not self.quitting:
            e.ignore()
            self.hide()
            st = settings()
            if not setting_bool(st, "tray/hinted", False):
                self.tray.showMessage(APP_TITLE, "meat³ keeps running in the tray. Use Quit to exit.",
                                      app_icon(), 4000)
                st.setValue("tray/hinted", True)
            return
        self.shutdown()
        e.accept()

    def shutdown(self):
        st = settings()
        st.setValue("window/geometry", self.saveGeometry())
        st.setValue("window/tab", self.tabs.currentIndex())
        st.sync()
        self.store.stop_log()
        self.system.stop()
        self.overlay.hide()
        self.overlay.close()
        self.link.stop()

    def quit(self):
        self.quitting = True
        self.shutdown()
        QApplication.quit()


def single_instance(socket_path: str):
    """One window per user and daemon socket. A second launch asks the first to show itself and exits.
    Returns the listening QLocalServer, or None when an existing window took the request."""
    from PySide6.QtNetwork import QLocalServer, QLocalSocket
    import hashlib
    name = f"meat3-gui-{os.getuid()}-{hashlib.sha1(socket_path.encode()).hexdigest()[:8]}"   # str hash is per-process
    probe = QLocalSocket()
    probe.connectToServer(name)
    if probe.waitForConnected(300):
        probe.write(b"show\n")
        probe.waitForBytesWritten(300)
        probe.disconnectFromServer()
        return None
    QLocalServer.removeServer(name)       # a stale socket from a crashed window
    srv = QLocalServer()
    if not srv.listen(name):
        return srv                        # cannot listen (odd platform): run anyway, just without the guard
    return srv


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="meat3.gui", description="meat³ GUI")
    ap.add_argument("--socket", default=default_socket_path(),
                    help="daemon socket (default $MEAT3_SOCKET or /run/meat3/meat3.sock)")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--light", action="store_true", help="start with the light theme")
    g.add_argument("--dark", action="store_true", help="start with the dark theme")
    g.add_argument("--theme", choices=list(THEMES), help="dark, light, liquid (Liquid Ass) or system (follow KDE)")
    ap.add_argument("--hidden", action="store_true", help="start minimised to the tray")
    args, qt_args = ap.parse_known_args(argv)
    QApplication.setApplicationName("meat3")
    QApplication.setApplicationDisplayName(APP_TITLE)
    QApplication.setDesktopFileName("meat3")
    app = QApplication.instance() or QApplication([sys.argv[0]] + qt_args)
    install_none_refcount_guard()
    install_wheel_guard(app)
    server = single_instance(args.socket)
    if server is None:
        return 0                          # an earlier window took the request and raised itself
    app.setWindowIcon(app_icon())
    app.setQuitOnLastWindowClosed(False)
    st = settings()
    if args.theme or args.dark or args.light:
        name = args.theme or ("dark" if args.dark else "light")
    else:
        name = st.value("theme/name") or ("dark" if setting_bool(st, "theme/dark", True) else "light")
    name = theme_name(name)
    apply_theme(name)
    w = MainWindow(args.socket, name)
    w.start()
    if server is not None:
        def _raise_existing():
            conn = server.nextPendingConnection()
            if conn is not None:
                conn.close()
            w.showNormal()
            w.raise_()
            w.activateWindow()
        server.newConnection.connect(_raise_existing)
    if not (args.hidden and w.tray is not None):
        w.show()
    if w.tray is None:
        app.setQuitOnLastWindowClosed(True)
    signal.signal(signal.SIGINT, lambda *a: w.quit())
    pump = QTimer()
    pump.start(250)                       # let Python handle SIGINT while Qt runs
    pump.timeout.connect(lambda: None)
    app.aboutToQuit.connect(lambda: w.link.stop() if w.link.thread.isRunning() else None)
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
