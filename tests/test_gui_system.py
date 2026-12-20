"""System tab against the mock daemon serving the made-up PC (skipped without PySide6)."""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time

import pytest

pytest.importorskip("PySide6")
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
sys.path.insert(0, HERE)

import hwinfo_fixture as fx  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402


def pump(app, cond, timeout=15.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        app.processEvents()
        if cond():
            return True
        time.sleep(0.02)
    return False


def pick(page, *names):
    it = next(page.tree.topLevelItem(i) for i in range(page.tree.topLevelItemCount()) if page.tree.topLevelItem(i).text(0) == names[0])
    for n in names[1:]:
        it = next(it.child(i) for i in range(it.childCount()) if it.child(i).text(0).startswith(n))
    page.tree.setCurrentItem(it)
    return it


def table(page):
    return {page.table.item(r, 0).text(): page.table.item(r, 1).text() for r in range(page.table.rowCount())}


@pytest.fixture()
def env(tmp_path):
    fxd = str(tmp_path / "pc")
    fx.build(fxd)
    os.environ["XDG_CONFIG_HOME"] = str(tmp_path / "cfg")
    os.environ["MEAT3_HWINFO_ROOT"] = fxd
    sock = str(tmp_path / "m.sock")
    mock = subprocess.Popen([sys.executable, "-m", "meat3.core.mockd", "--socket", sock, "--rate", "0.5"], cwd=ROOT,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        if os.path.exists(sock):
            break
        time.sleep(0.05)
    yield sock
    mock.terminate()
    mock.wait(5)
    os.environ.pop("MEAT3_HWINFO_ROOT", None)


def test_system_page(env):
    from meat3.gui.client import DaemonLink
    from meat3.gui.common import apply_theme
    from meat3.gui.system import SystemPage
    app = QApplication.instance() or QApplication([])
    apply_theme("dark")
    link = DaemonLink(env)
    page = SystemPage(link)
    try:
        # nothing is read until the page is shown
        assert page.data == {} and page.threads == []
        page.resize(1100, 700)
        page.show()
        assert pump(app, lambda: "summary" in page.data), "summary not loaded"
        assert set(page.data) == {"summary"}                       # only the shown section was read
        assert table(page)["Computer"] == "Fake Systems Meat Box"
        assert page.source.text().startswith("Read by the daemon")

        # identifiers hidden, then shown
        pick(page, "Storage")
        assert pump(app, lambda: "storage" in page.data)
        it = pick(page, "Storage", "NVMe 0")
        pump(app, lambda: False, 0.2)
        assert table(page)["Serial number"] == "hidden (identifier)"
        page.chk_ids.setChecked(True)
        assert table(page)["Serial number"] == fx.SERIALS["nvme0"]
        page.chk_ids.setChecked(False)
        assert table(page)["Serial number"] == "hidden (identifier)"

        # warnings are coloured and the PCI link is marked
        pick(page, "PCI tree")
        assert pump(app, lambda: "pci" in page.data)
        gpu = pick(page, "PCI tree", "Root complex", "0000:00:01.1", "0000:01:00.0", "0000:02:00.0", "0000:03:00.0")
        pump(app, lambda: False, 0.2)
        assert "below maximum" in table(page)["Link now"]

        # Copy of the entry, and of one row
        page.copy_node()
        clip = QApplication.clipboard().text()
        assert "Link now" in clip and fx.SERIALS["nvme0"] not in clip
        page.table.selectRow(0)
        page.copy_rows()
        assert QApplication.clipboard().text().startswith("Name: ")

        # search reads every section once, then narrows the tree to what matches
        page.search.setText("Samsung")
        assert pump(app, lambda: len(page.data) == len(__import__("meat3.hwinfo", fromlist=["x"]).SECTION_IDS), 30)
        visible = [page.tree.topLevelItem(i).text(0) for i in range(page.tree.topLevelItemCount()) if not page.tree.topLevelItem(i).isHidden()]
        assert "PCI tree" in visible and "GPUs" in visible and "Memory" not in visible and "CPU" not in visible
        page.search.setText(fx.SERIALS["nvme0"])                   # hidden identifiers cannot be searched for
        pump(app, lambda: False, 0.2)
        assert all(page.tree.topLevelItem(i).isHidden() for i in range(page.tree.topLevelItemCount()))
        page.search.setText("")

        # save a report: text without identifiers, HTML with the switch on
        import meat3.gui.system as gs
        out = os.path.join(os.path.dirname(env), "r.txt")
        gs.QFileDialog.getSaveFileName = staticmethod(lambda *a, **k: (out, "Text (*.txt)"))
        page.save_report()
        assert pump(app, lambda: os.path.exists(out))
        txt = open(out, encoding="utf-8").read()
        assert "Fake Systems Meat Box" in txt and fx.SERIALS["nvme0"] not in txt and fx.SERIALS["sys_uuid"] not in txt
        page.chk_ids.setChecked(True)
        out2 = os.path.join(os.path.dirname(env), "r.html")
        gs.QFileDialog.getSaveFileName = staticmethod(lambda *a, **k: (out2, "HTML (*.html)"))
        page.save_report()
        assert pump(app, lambda: os.path.exists(out2))
        html_ = open(out2, encoding="utf-8").read()
        assert html_.startswith("<!DOCTYPE html>") and fx.SERIALS["nvme0"] in html_
    finally:
        page.stop()


def test_falls_back_to_reading_locally_when_the_daemon_is_absent(tmp_path):
    from meat3.gui.system import LoadThread
    app = QApplication.instance() or QApplication([])
    got = {}
    t = LoadThread(str(tmp_path / "nope.sock"), ["summary", "pci"], False)
    t.got.connect(lambda sid, tree, where: got.__setitem__(sid, (tree, where)))
    t.start()
    assert pump(app, lambda: len(got) == 2, 30)
    t.wait(5000)
    assert all(w == "local" for _, w in got.values())
    assert got["summary"][0]["id"] == "summary"                     # rows say "not available" where the machine has no data, never an error


def test_old_daemon_without_hwinfo_get_falls_back(tmp_path):
    """A daemon that answers 'unknown cmd' makes the page read locally instead of showing an error."""
    import json
    import socket
    import threading
    from meat3.gui.system import LoadThread
    app = QApplication.instance() or QApplication([])
    path = str(tmp_path / "old.sock")
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(2)

    def serve():
        c, _ = srv.accept()
        f = c.makefile("rwb")
        for line in f:
            f.write((json.dumps({"ok": False, "msg": "unknown cmd hwinfo_get"}) + "\n").encode())
            f.flush()
    threading.Thread(target=serve, daemon=True).start()
    got = {}
    t = LoadThread(path, ["cpu"], False)
    t.got.connect(lambda sid, tree, where: got.__setitem__(sid, where))
    t.start()
    assert pump(app, lambda: "cpu" in got, 30)
    t.wait(5000)
    assert got["cpu"] == "local"
    srv.close()
