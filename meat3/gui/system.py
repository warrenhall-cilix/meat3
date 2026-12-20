"""System tab: HWiNFO-style hardware information. A tree on the left (Summary, CPU, Memory, Motherboard and BIOS,
PCI tree, Storage, GPUs, Displays, USB, Network, Audio, Input, System) and the details of the selected entry on the
right.

Read-only. Nothing is read while the tab has not been opened, and then only the section that is shown (static
facts are cached by the daemon). All reads run in a worker thread with their own socket, never on the GUI thread
or on the daemon link that carries the sensor polls. If the daemon is too old (no `hwinfo_get`) or not running,
the GUI reads the same data itself as the current user: what only root can read then says "not available".
Serial numbers, UUIDs, MAC addresses and other identifiers are hidden unless the switch is on (meat3/hwinfo/report.py).
"""
from __future__ import annotations

import getpass
import html
from typing import Optional

from PySide6.QtCore import QThread, Qt, Signal
from PySide6.QtGui import QBrush, QColor, QGuiApplication, QKeySequence, QShortcut
from PySide6.QtWidgets import (QAbstractItemView, QCheckBox, QFileDialog, QHBoxLayout, QHeaderView, QLabel, QLineEdit,
                               QMenu, QMessageBox, QPlainTextEdit, QPushButton, QSplitter, QTableWidget,
                               QTableWidgetItem, QTreeWidget, QTreeWidgetItem, QVBoxLayout, QWidget)

from meat3 import hwinfo
from meat3.gui.client import DaemonClient, DaemonError
from meat3.gui.common import mono_font, settings, setting_bool, theme
from meat3.hwinfo import report

TITLE = "System"
NODE_ROLE = Qt.UserRole + 1
SID_ROLE = Qt.UserRole + 2


class LoadThread(QThread):
    """Reads sections one after the other, off the GUI thread. Asks the daemon first; falls back to reading here."""
    got = Signal(str, dict, str)         # section id, tree, where it came from ("daemon" / "local" / "")
    failed = Signal(str, str)

    def __init__(self, socket_path: str, sids: list[str], refresh: bool, parent=None):
        super().__init__(parent)
        self.socket_path, self.sids, self.refresh_ = socket_path, list(sids), refresh
        self.cancel = False

    def run(self):
        client = DaemonClient(self.socket_path, timeout=90)
        use_daemon = True
        ctx = None
        for sid in self.sids:
            if self.cancel:
                break
            tree, where = None, ""
            if use_daemon:
                try:
                    r = client.call({"cmd": "hwinfo_get", "section": sid, "refresh": bool(self.refresh_)})
                    if r.get("ok") and isinstance(r.get("tree"), dict):
                        tree, where = r["tree"], "daemon" if r.get("root") else "daemon (not root)"
                    else:
                        use_daemon = False           # an older daemon: unknown cmd
                except DaemonError:
                    use_daemon = False
            if tree is None:
                try:
                    if ctx is None:
                        from meat3.hwinfo import readers
                        ctx = readers.live_ctx()
                    tree, where = hwinfo.collect(sid, ctx), "local"
                except Exception as e:
                    self.failed.emit(sid, f"{type(e).__name__}: {e}")
                    continue
            self.got.emit(sid, tree, where)
        client.close()


class SystemPage(QWidget):
    status = Signal(str)

    def __init__(self, link, parent=None):
        super().__init__(parent)
        self.link = link
        self.data: dict[str, dict] = {}          # section id -> tree
        self.sources: dict[str, str] = {}
        self.pending: set[str] = set()
        self.threads: list[LoadThread] = []
        self.opened = False
        self._want_all = None
        self.show_ids = setting_bool(settings(), "system/show_ids", False)

        v = QVBoxLayout(self)
        v.setContentsMargins(8, 8, 8, 8)
        bar = QHBoxLayout()
        self.search = QLineEdit()
        self.search.setPlaceholderText("Search everything…")
        self.search.setClearButtonEnabled(True)
        self.search.setMaximumWidth(280)
        self.search.textChanged.connect(self._search_changed)
        bar.addWidget(self.search)
        self.btn_refresh = QPushButton("Refresh")
        self.btn_refresh.setToolTip("Read the selected section again (the daemon keeps a short-lived copy)")
        self.btn_refresh.clicked.connect(self.refresh)
        self.btn_copy = QPushButton("Copy")
        self.btn_copy.setToolTip("Copy the selected entry (and what is under it) as text")
        self.btn_copy.clicked.connect(self.copy_node)
        self.btn_save = QPushButton("Save report…")
        self.btn_save.setToolTip("Write every section to a text or HTML file")
        self.btn_save.clicked.connect(self.save_report)
        self.chk_ids = QCheckBox("Show serial numbers, UUIDs, MAC addresses and other identifiers")
        self.chk_ids.setChecked(self.show_ids)
        self.chk_ids.setToolTip("Hidden by default, on screen, in Copy and in the saved report")
        self.chk_ids.toggled.connect(self._ids_toggled)
        for w in (self.btn_refresh, self.btn_copy, self.btn_save):
            bar.addWidget(w)
        bar.addStretch(1)
        bar.addWidget(self.chk_ids)
        v.addLayout(bar)

        self.split = QSplitter(Qt.Horizontal)
        self.tree = QTreeWidget()
        self.tree.setHeaderHidden(True)
        self.tree.setMinimumWidth(240)
        self.tree.currentItemChanged.connect(self._selected)
        for sid, title, *_ in hwinfo.SECTIONS:
            it = QTreeWidgetItem([title])
            it.setData(0, SID_ROLE, sid)
            self.tree.addTopLevelItem(it)
        self.split.addWidget(self.tree)

        right = QWidget()
        rv = QVBoxLayout(right)
        rv.setContentsMargins(0, 0, 0, 0)
        self.head = QLabel("")
        self.head.setStyleSheet("font-size: 15px; font-weight: bold;")
        self.head.setWordWrap(True)
        self.note = QLabel("")
        self.note.setWordWrap(True)
        self.note.setStyleSheet(f"color: {theme().dim.name()};")
        self.table = QTableWidget(0, 2)
        self.table.setHorizontalHeaderLabels(["Item", "Value"])
        self.table.verticalHeader().hide()
        self.table.horizontalHeader().setSectionResizeMode(0, QHeaderView.Interactive)
        self.table.horizontalHeader().setStretchLastSection(True)
        self.table.setColumnWidth(0, 260)
        self.table.setEditTriggers(QAbstractItemView.NoEditTriggers)
        self.table.setSelectionBehavior(QAbstractItemView.SelectRows)
        self.table.setWordWrap(True)
        self.table.setContextMenuPolicy(Qt.CustomContextMenu)
        self.table.customContextMenuRequested.connect(self._row_menu)
        QShortcut(QKeySequence.Copy, self.table, activated=self.copy_rows)
        self.pre = QPlainTextEdit()
        self.pre.setReadOnly(True)
        self.pre.setFont(mono_font())
        self.pre.setLineWrapMode(QPlainTextEdit.NoWrap)
        self.pre.hide()
        self.source = QLabel("")
        self.source.setStyleSheet(f"color: {theme().dim.name()};")
        self.source.setWordWrap(True)
        for w in (self.head, self.note):
            rv.addWidget(w)
        rv.addWidget(self.table, 3)
        rv.addWidget(self.pre, 2)
        rv.addWidget(self.source)
        self.split.addWidget(right)
        self.split.setStretchFactor(1, 1)
        self.split.setSizes([300, 800])
        v.addWidget(self.split, 1)
        self.current: Optional[dict] = None

    # ---------------------------------------------------------------- loading (workers)
    def showEvent(self, e):
        super().showEvent(e)
        if not self.opened:                          # the first time the tab is shown: the Summary, nothing else
            self.opened = True
            self.tree.setCurrentItem(self.tree.topLevelItem(0))

    def hideEvent(self, e):
        super().hideEvent(e)

    def closeEvent(self, e):
        self.stop()
        super().closeEvent(e)

    def stop(self):
        for t in self.threads:
            t.cancel = True
            t.wait(2000)

    def _load(self, sids: list[str], refresh: bool = False):
        sids = [s for s in sids if s not in self.pending]
        if not sids:
            return
        self.pending.update(sids)
        t = LoadThread(self.link.path, sids, refresh, self)
        t.got.connect(self._got)
        t.failed.connect(self._failed)
        t.finished.connect(lambda t=t: self.threads.remove(t) if t in self.threads else None)
        self.threads.append(t)
        t.start()

    def _got(self, sid: str, tree: dict, where: str):
        self.pending.discard(sid)
        self.data[sid] = tree
        self.sources[sid] = where
        top = self._top(sid)
        if top is not None:
            sel = self._selected_path()
            self._fill(top, tree)
            self._reselect(sel, sid)
        if self._want_all and not self.pending:
            cb, self._want_all = self._want_all, None
            cb()
        if self.search.text().strip():
            self._apply_filter()

    def _failed(self, sid: str, why: str):
        self.pending.discard(sid)
        self.data[sid] = {"id": sid, "title": hwinfo.section_title(sid), "rows": [[hwinfo.section_title(sid), "not available: " + why, False, "bad"]], "children": []}
        self._got(sid, self.data[sid], "")

    def _top(self, sid: str) -> Optional[QTreeWidgetItem]:
        for i in range(self.tree.topLevelItemCount()):
            it = self.tree.topLevelItem(i)
            if it.data(0, SID_ROLE) == sid:
                return it
        return None

    def _fill(self, top: QTreeWidgetItem, tree: dict):
        top.takeChildren()
        top.setData(0, NODE_ROLE, tree)
        self._add_children(top, tree)
        top.setExpanded(True)

    def _add_children(self, item: QTreeWidgetItem, node: dict):
        for c in node.get("children", []):
            ci = QTreeWidgetItem([c["title"]])
            ci.setData(0, NODE_ROLE, c)
            if any(r[3] in ("warn", "bad") for r in c["rows"]):
                ci.setForeground(0, QBrush(theme().red if any(r[3] == "bad" for r in c["rows"]) else theme().amber))
            item.addChild(ci)
            self._add_children(ci, c)

    def _selected_path(self) -> list[str]:
        it, out = self.tree.currentItem(), []
        while it is not None:
            out.append(it.text(0))
            it = it.parent()
        return list(reversed(out))

    def _reselect(self, path: list[str], sid: str):
        """After a section is (re)loaded, put the selection back on the same entry if it is still there."""
        top = self._top(sid)
        if not path or path[0] != top.text(0):
            if self.tree.currentItem() is top:
                self._show(top.data(0, NODE_ROLE))
            return
        it = top
        for name in path[1:]:
            nxt = next((it.child(i) for i in range(it.childCount()) if it.child(i).text(0) == name), None)
            if nxt is None:
                break
            it = nxt
        self.tree.blockSignals(True)
        self.tree.setCurrentItem(it)
        self.tree.blockSignals(False)
        self._show(it.data(0, NODE_ROLE))

    # ---------------------------------------------------------------- showing
    def _selected(self, cur, _prev):
        if cur is None:
            return
        node = cur.data(0, NODE_ROLE)
        if node is not None:
            self._show(node)
            return
        sid = cur.data(0, SID_ROLE)
        self.head.setText(hwinfo.section_title(sid))
        self.table.setRowCount(0)
        self.note.setText("Reading…")
        self.pre.hide()
        self._load([sid])

    def _show(self, node: Optional[dict]):
        self.current = node
        if node is None:
            return
        self.head.setText(node["title"])
        self.note.setText(node.get("note", ""))
        self.note.setVisible(bool(node.get("note")))
        self.table.setRowCount(0)
        th = theme()
        needle = self.search.text().strip().lower()
        for r in node["rows"]:
            row = self.table.rowCount()
            self.table.insertRow(row)
            k = QTableWidgetItem(r[0])
            val = QTableWidgetItem(report.shown(r, self.show_ids))
            k.setData(Qt.UserRole, r)
            if r[2] and not self.show_ids and not r[1].startswith("not available"):
                val.setForeground(QBrush(th.dim))
            if r[3] == "warn":
                val.setForeground(QBrush(th.amber)); k.setForeground(QBrush(th.amber))
            elif r[3] == "bad":
                val.setForeground(QBrush(th.red)); k.setForeground(QBrush(th.red))
            elif r[1].startswith("not available"):
                val.setForeground(QBrush(th.dim))
            if needle and (needle in r[0].lower() or needle in report.shown(r, self.show_ids).lower()):
                for c in (k, val):
                    c.setBackground(QBrush(th.select))
            self.table.setItem(row, 0, k)
            self.table.setItem(row, 1, val)
        self.table.resizeRowsToContents()
        pre = node.get("pre", "")
        self.pre.setVisible(bool(pre))
        self.pre.setPlainText(pre)
        sid = self._sid_of_current()
        src = self.sources.get(sid, "")
        self.source.setText({"daemon": "Read by the daemon (as root).",
                             "daemon (not root)": "Read by the daemon, which is not running as root: some values are not available.",
                             "local": f"Read by this window as user '{getpass.getuser()}' (the daemon is not running or too old to serve this page): "
                                      "values that need root say 'not available'. Update and restart meat3d for the full page."}.get(src, ""))

    def _sid_of_current(self) -> str:
        it = self.tree.currentItem()
        while it is not None and it.parent() is not None:
            it = it.parent()
        return it.data(0, SID_ROLE) if it is not None else ""

    # ---------------------------------------------------------------- actions
    def refresh(self):
        sid = self._sid_of_current() or "summary"
        for s in list(self.data):                    # the other sections are stale now: they load again when selected
            if s != sid:
                self.data.pop(s, None)
                top = self._top(s)
                if top is not None:
                    top.takeChildren()
                    top.setData(0, NODE_ROLE, None)
        self.note.setText("Reading…")
        self._load([sid], refresh=True)

    def _ids_toggled(self, on: bool):
        self.show_ids = on
        settings().setValue("system/show_ids", on)
        if self.current is not None:
            self._show(self.current)

    def _subtree(self) -> list[dict]:
        return [self.current] if self.current else []

    def copy_node(self):
        QGuiApplication.clipboard().setText(report.to_text(self._subtree(), self.show_ids))
        self.status.emit("Copied to the clipboard")

    def copy_rows(self):
        rows = sorted({i.row() for i in self.table.selectedItems()})
        if not rows:
            return self.copy_node()
        lines = [f"{self.table.item(r, 0).text()}: {self.table.item(r, 1).text()}" for r in rows]
        QGuiApplication.clipboard().setText("\n".join(lines))
        self.status.emit(f"Copied {len(lines)} row{'s' if len(lines) != 1 else ''}")

    def _row_menu(self, pos):
        row = self.table.rowAt(pos.y())
        if row < 0:
            return
        m = QMenu(self)
        a1 = m.addAction("Copy row")
        a2 = m.addAction("Copy value")
        pick = m.exec(self.table.viewport().mapToGlobal(pos))
        if pick is a1:
            QGuiApplication.clipboard().setText(f"{self.table.item(row, 0).text()}: {self.table.item(row, 1).text()}")
        elif pick is a2:
            QGuiApplication.clipboard().setText(self.table.item(row, 1).text())

    def save_report(self):
        path, flt = QFileDialog.getSaveFileName(self, "Save report", "meat3-report.txt", "Text (*.txt);;HTML (*.html)")
        if not path:
            return
        html_out = path.lower().endswith((".html", ".htm")) or "HTML" in flt
        missing = [s for s in hwinfo.SECTION_IDS if s not in self.data]
        self.status.emit("Reading every section for the report…" if missing else "Saving…")

        def write():
            trees = [self.data[s] for s in hwinfo.SECTION_IDS if s in self.data]
            try:
                with open(path, "w", encoding="utf-8") as f:
                    f.write(report.to_html(trees, self.show_ids) if html_out else report.to_text(trees, self.show_ids))
                self.status.emit(f"Report saved to {path}" + ("" if self.show_ids else " (identifiers hidden)"))
            except OSError as e:
                QMessageBox.warning(self, "Save report", f"Could not write {path}: {e.strerror or e}")
        if missing:
            self._want_all = write
            self._load(missing)
        else:
            write()

    # ---------------------------------------------------------------- search
    def _search_changed(self, text: str):
        if text.strip():
            missing = [s for s in hwinfo.SECTION_IDS if s not in self.data]
            if missing:
                self._load(missing)                  # the whole tree is read once, in the background, on first search
        self._apply_filter()
        if self.current is not None:
            self._show(self.current)

    def _apply_filter(self):
        needle = self.search.text().strip()
        hits = {n["id"] for n, _ in report.search([d for d in self.data.values()], needle, self.show_ids)} if needle else None

        def visit(item: QTreeWidgetItem) -> bool:
            node = item.data(0, NODE_ROLE)
            mine = hits is None or (node is not None and node["id"] in hits)
            kids = False
            for i in range(item.childCount()):
                kids |= visit(item.child(i))
            show = mine or kids
            item.setHidden(not show if hits is not None else False)
            if hits is not None and kids:
                item.setExpanded(True)
            return show
        for i in range(self.tree.topLevelItemCount()):
            top = self.tree.topLevelItem(i)
            visit(top)
            if hits is not None and top.data(0, NODE_ROLE) is None:      # not read yet: stay visible while loading
                top.setHidden(False)
