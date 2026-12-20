"""Offscreen GUI smoke test against the mock daemon.

    QT_QPA_PLATFORM=offscreen python3 tests/test_gui_smoke.py      (or: pytest tests/)

Starts meat3.core.mockd on a temp socket, opens the main window offscreen, waits for polls,
checks the sensor tree, applies controls through the Overclock tab code path, exercises
profiles, OSD toggling/items, MangoHud generation, CSV logging, the daemon-absent banner,
and saves screenshots to docs/screenshots/.
"""
from __future__ import annotations

import csv
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHOTS = Path(os.environ.get("MEAT3_SCREENSHOTS", ROOT / "docs" / "screenshots"))
sys.path.insert(0, str(ROOT))
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")


def _wait(app, cond, timeout=10.0, what="condition"):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        app.processEvents()
        if cond():
            return
        time.sleep(0.02)
    raise AssertionError(f"timeout waiting for {what}")


def _pump(app, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        app.processEvents()
        time.sleep(0.02)


def test_gui_smoke():
    tmp = Path(tempfile.mkdtemp(prefix="meat3-gui-"))
    os.environ["XDG_CONFIG_HOME"] = str(tmp / "config")   # keep the user's ~/.config clean
    sock = str(tmp / "mock.sock")
    osd_file = str(tmp / "osd.txt")
    mock = subprocess.Popen([sys.executable, "-m", "meat3.core.mockd", "--socket", sock,
                             "--osd-file", osd_file, "--rate", "0.5"], cwd=str(ROOT))
    try:
        _run(tmp, sock, osd_file, mock)
    finally:
        if mock.poll() is None:
            mock.terminate()
            mock.wait(5)
        shutil.rmtree(tmp, ignore_errors=True)


def _run(tmp: Path, sock: str, osd_file: str, mock):
    from PySide6.QtWidgets import QPushButton, QApplication

    from meat3.gui.app import MainWindow
    from meat3.gui.common import apply_theme, theme

    from meat3.gui.common import install_none_refcount_guard

    app = QApplication.instance() or QApplication(["meat3-test"])
    install_none_refcount_guard()
    apply_theme(True)
    t0 = time.monotonic()
    while not os.path.exists(sock):
        assert time.monotonic() - t0 < 10, "mockd did not start"
        time.sleep(0.05)

    w = MainWindow(sock, dark=True)
    w.resize(1280, 860)
    w.start()
    w.show()
    try:
        _exercise(app, w, tmp, sock, osd_file, mock)
    finally:
        w.quit()


def _exercise(app, w, tmp, sock, osd_file, mock):
    from PySide6.QtCore import QPointF
    from PySide6.QtGui import QColor, QLinearGradient, QPainter, QPixmap
    from PySide6.QtWidgets import QAbstractItemView, QToolButton

    from meat3.gui.sensors import SENSOR_ID_ROLE
    SHOTS.mkdir(parents=True, exist_ok=True)

    # --- sensors tree populated and updating in place
    _wait(app, lambda: w.store.polls >= 3, 15, "3 polls")
    model = w.sensors.model
    devices = [n.name for n in model.root.children]
    assert len(devices) == 4, devices
    assert any("RTX 5080" in d for d in devices) and any("9070 XT" in d for d in devices)
    assert len(model.leaves) == len(w.store.sensors) > 100
    leaf = model.leaves["nv0.clk.gpc"]
    idx = model.createIndex(leaf.row, 1, leaf)
    first_text = model.data(idx)
    assert first_text.endswith("MHz"), first_text
    none_leaf = model.leaves["nv0.volt.msvdd_limit"]
    assert model.data(model.createIndex(none_leaf.row, 1, none_leaf)) == "—"

    # collapse one device; it must stay collapsed and rows must stay stable across polls
    dev0 = w.sensors.proxy.index(0, 0)
    w.sensors.tree.collapse(dev0)
    rows_before = model.rowCount()
    polls = w.store.polls
    hist_len = len(w.store.history["nv0.clk.gpc"])
    _wait(app, lambda: w.store.polls >= polls + 3, 10, "more polls")
    assert not w.sensors.tree.isExpanded(w.sensors.proxy.index(0, 0)), "expansion state lost"
    assert model.rowCount() == rows_before
    assert len(w.store.history["nv0.clk.gpc"]) > hist_len
    changed = sum(1 for sid in ("nv0.pwr.raw", "nv0.conn.pin1.a", "cpu.pwr.package", "nv0.volt.nvvdd")
                  if len({v for _, v in w.store.history[sid]}) > 1)
    assert changed >= 2, "values are not updating"
    w.sensors.tree.expand(w.sensors.proxy.index(0, 0))

    # filter
    w.sensors.search.setText("pin 3")
    _pump(app, 0.1)
    assert w.sensors.proxy.rowCount() >= 1
    w.sensors.search.setText("")
    w.store.set_favourite("nv0.clk.gpc", True)
    w.store.set_favourite("nv0.conn.pin3.a", True)
    w.sensors.act_fav.setChecked(True)
    _pump(app, 0.1)
    fav_rows = []

    def walk(parent):
        for r in range(w.sensors.proxy.rowCount(parent)):
            i = w.sensors.proxy.index(r, 0, parent)
            sid = w.sensors.proxy.data(i, SENSOR_ID_ROLE)
            if sid:
                fav_rows.append(sid)
            walk(i)
    walk(w.sensors.proxy.index(-1, -1))
    assert sorted(fav_rows) == ["nv0.clk.gpc", "nv0.conn.pin3.a"], fav_rows
    w.sensors.act_fav.setChecked(False)

    # right-click menu: build it for a sensor row and trigger "Add to OSD" / favourites
    tgt = model.leaves["nv0.temp.hotspot"]
    w.sensors.tree.scrollTo(w.sensors.proxy.mapFromSource(model.createIndex(tgt.row, 0, tgt)))
    _pump(app, 0.1)
    rect = w.sensors.tree.visualRect(w.sensors.proxy.mapFromSource(model.createIndex(tgt.row, 0, tgt)))
    menu = w.sensors.build_menu(rect.center())
    seen = {"actions": {x.text(): x for x in menu.actions()}}
    acts = seen["actions"]
    assert {"Add to OSD", "Add to favourites", "Copy value", "Show graph…"} <= set(acts), list(acts)
    acts["Add to favourites"].trigger()
    assert "nv0.temp.hotspot" in w.store.favourites
    acts["Copy value"].trigger()
    assert app.clipboard().text().endswith("°C")

    # reset stats round trip
    got = {}
    w.link.request({"cmd": "reset_stats"}, lambda r: got.setdefault("r", r))
    _wait(app, lambda: "r" in got, 5, "reset_stats reply")
    assert got["r"]["ok"]

    # CSV logging
    csv_path = tmp / "log.csv"
    w.sensors.start_logging(str(csv_path))
    p = w.store.polls
    _wait(app, lambda: w.store.polls >= p + 2, 10, "log polls")
    w.sensors.act_log.setChecked(False)
    rows = list(csv.reader(open(csv_path, encoding="utf-8")))
    assert rows[0][2:] == w.store.log_ids and len(rows) >= 5, len(rows)

    # screenshot: sensors (scroll so the GPU connector + throttle section is visible too)
    w.tabs.setCurrentIndex(0)
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "sensors-dark.png"))
    pin = model.leaves["nv0.conn.pin3.a"]
    w.sensors.tree.scrollTo(w.sensors.proxy.mapFromSource(model.createIndex(pin.row, 0, pin)),
                            QAbstractItemView.PositionAtCenter)
    _pump(app, 0.2)
    w.grab().save(str(SHOTS / "sensors-dark-gpu.png"))

    # sparkline popup
    _pump(app, 1.0)
    g = w.sensors.show_graph("nv0.pwr.real")
    _wait(app, lambda: len(w.store.history["nv0.pwr.real"]) > 8, 10, "history")
    g.update()
    _pump(app, 0.2)
    g.grab().save(str(SHOTS / "sparkline.png"))
    g.close()

    # --- graphs tab: Overview preset on first run, presets, merge, shared hover, persistence
    from meat3.gui.graphs import preset_ids
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.graphs))
    gp = w.graphs
    _wait(app, lambda: len(gp.cards) >= 4, 5, "overview graphs")
    first = [c.ids[0] for c in gp.cards]
    assert set(first) == set(preset_ids("Overview", w.store.sensors)), first
    n0 = len(gp.cards)
    assert any(i.endswith(".core0.stall_be") for i in preset_ids("CPU stalls", w.store.sensors))
    gp.add_preset("CPU cores")
    assert len(gp.cards) == n0 + 8, len(gp.cards)
    temps = [c for c in gp.cards if c.unit() == "°C"]
    assert len(temps) >= 2, [c.ids for c in gp.cards]
    assert gp.merge(temps[1], temps[0]) and len(temps[0].ids) == 2
    watts = next(c for c in gp.cards if c.unit() == "W")
    assert not gp.merge(watts, temps[0])                       # different units stay apart
    sid = next(i for i, s_ in w.store.sensors.items() if s_.get("unit") == "V")
    w.sensors.graph_toggle_requested.emit(sid, True)
    assert sid in gp.ids() and sid in w.sensors.graph_ids()
    w.sensors.graph_toggle_requested.emit(sid, False)
    assert sid not in gp.ids()
    for k in range(8):                                          # drop the per-core cards again
        gp.remove_card(gp.cards[-1])
    gp.split(temps[0])
    gp.merge(gp.cards[gp.cards.index(temps[0]) + 1], temps[0])
    _wait(app, lambda: all(len(w.store.history.get(i, ())) > 6 for i in gp.ids()), 10, "graph history")
    gp.set_hover(w.store.t - 3)
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "graphs-dark.png"))
    gp.set_hover(None)
    # a preset from the menu replaces the graphs; "Restore previous graphs" brings the old layout back
    before = [list(c.ids) for c in gp.cards]
    gp.add_preset("Temperatures", replace=True)
    assert gp.cards and all(c.unit() == "°C" for c in gp.cards), [c.ids for c in gp.cards]
    assert len(gp.cards) == len(preset_ids("Temperatures", w.store.sensors))
    assert gp.act_restore.isEnabled()
    gp.add_preset("Power", replace=True)
    assert all(c.unit() == "W" for c in gp.cards), [c.unit() for c in gp.cards]
    gp.restore_previous()                                      # one step back: the Temperatures set
    assert all(c.unit() == "°C" for c in gp.cards) and not gp.act_restore.isEnabled()
    from meat3.gui.graphs import GraphCard
    gp.clear()                                                 # put the earlier layout back for the rest
    gp.cards += [GraphCard(gp, ids) for ids in before]
    gp._after_change()
    assert [list(c.ids) for c in gp.cards] == before
    import json as _json
    from meat3.gui.common import settings as _settings
    assert _json.loads(_settings().value("graphs/cards")) == [c.ids for c in gp.cards]
    gp.cmb_window.setCurrentIndex(0)
    assert gp.window_s == 60

    # --- cores tab: one table per CPU, 8 rows, voltage + temp columns present, values filled
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.cores))
    _pump(app, 1.2)
    cp = w.cores
    assert len(cp.tables) == 1, list(cp.tables)
    (pfx, tbl), = cp.tables.items()
    hdrs = [tbl.horizontalHeaderItem(i).text() for i in range(tbl.columnCount())]
    assert tbl.rowCount() == 8 and {"Eff clock", "Volt", "Temp", "Power", "Usage"} <= set(hdrs), hdrs
    assert {"IPC", "Back-end", "Front-end", "SMT"} <= set(hdrs), hdrs
    assert tbl.item(0, hdrs.index("Back-end")).text().endswith("%"), tbl.item(0, hdrs.index("Back-end")).text()
    assert tbl.item(0, hdrs.index("Volt")).text().endswith(" V"), tbl.item(0, hdrs.index("Volt")).text()
    assert tbl.item(7, hdrs.index("Temp")).text().endswith("°C")
    vid = cp.layout_ids[pfx][0][2]
    cp.osd_toggle_requested.emit(vid, True)
    _pump(app, 0.3)
    assert vid in w.osd.items
    cp.osd_toggle_requested.emit(vid, False)
    _pump(app, 1.2)
    at = cp.app_table
    assert at is not None and at.rowCount() == 3, at and at.rowCount()
    assert at.item(0, 0).text() == "Cyberpunk2077.exe", at.item(0, 0).text()
    ah = [at.horizontalHeaderItem(i).text() for i in range(at.columnCount())]
    assert at.item(0, ah.index("IPC")).text() not in ("", "—"), at.item(0, ah.index("IPC")).text()
    assert at.item(0, ah.index("Back-end")).text().endswith("%")
    assert "Game" in cp.app_title.text() and "Cyberpunk2077.exe" in cp.app_title.text()
    assert "L3 reserved" in cp.app_title.text() and "everything else 12 MB" in cp.app_title.text(), cp.app_title.text()
    w.grab().save(str(SHOTS / "cores-dark.png"))

    # --- overclock tab: apply through the row code path
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.overclock))
    oc = w.overclock
    _wait(app, lambda: "nv0.oc.core_offset" in oc.rows, 5, "OC rows")
    assert set(oc.boxes) == {"GPU 0: NVIDIA GeForce RTX 5080", "GPU 1: AMD Radeon RX 9070 XT",
                             "CPU: AMD Ryzen 7 9800X3D", "Board: ASUS ROG STRIX X870E-E"}
    # experimental controls stay hidden until the notice is accepted; fan controls sit in their own section
    assert "nv0.oc.msvdd_offset" not in oc.rows and "nv0.oc.fan_speed" in oc.rows
    assert ("GPU 0: NVIDIA GeForce RTX 5080", "Fans") in oc.sections and ("GPU 0: NVIDIA GeForce RTX 5080", "") in oc.sections
    fans_body = oc.sections[("GPU 0: NVIDIA GeForce RTX 5080", "Fans")]
    assert fans_body.isVisibleTo(oc)
    fold_btn = next(b for b in fans_body.parent().findChildren(QToolButton) if b.text() == "Fans")
    fold_btn.click()
    assert not fans_body.isVisibleTo(oc)
    fold_btn.click()
    assert fans_body.isVisibleTo(oc)
    row = oc.rows["nv0.oc.core_offset"]
    row.set_value(150)
    assert row.dirty() and oc.btn_apply_all.isEnabled()
    assert oc.apply_rows([row])
    ctrl = lambda cid: next(c for c in w.store.controls if c["id"] == cid)
    _wait(app, lambda: ctrl("nv0.oc.core_offset")["value"] == 150, 5, "core offset applied")
    _wait(app, lambda: not oc.rows["nv0.oc.core_offset"].dirty(), 5, "row clean")
    assert "150 MHz" in oc.rows["nv0.oc.core_offset"].current.text()

    # --- stress test dialog from the CPU card: a fake tool stands in; the result lands in the Results log
    dlg = oc.open_stress()
    dlg.command_override = ["sh", "-c", "echo 'stress-ng: info: [1] failed: 0'; sleep 1.2"]
    dlg._preset_changed()
    assert dlg.preset_key == "quick" and dlg.seconds.value() == 180 and dlg.btn_start.isEnabled()
    dlg.start()
    assert dlg.run is not None and dlg.run.running and dlg.btn_stop.isEnabled() and not dlg.btn_start.isEnabled()
    assert dlg.ids == {"clock": "cpu.clk_eff_avg", "Tctl": "cpu.temp.tctl", "power": "cpu.pwr.package",
                       "current": "cpu.pwr.tdc", "vcore": "cpu.volt.vcore"}, dlg.ids
    _wait(app, lambda: dlg.run.ok is not None and not dlg.timer.isActive(), 10, "stress result")
    assert dlg.run.ok, dlg.run.why
    assert dlg.run.samples and dlg.run.peaks.get("clock"), dlg.run.samples
    assert "MHz" in dlg.rows["clock"][2].text() and "°C" in dlg.rows["Tctl"][1].text()
    assert "PASS" in dlg.result.text() and "stress quick PASS" in oc.log.toPlainText()
    assert dlg.btn_start.isEnabled() and not dlg.btn_stop.isEnabled()
    dlg.grab().save(str(SHOTS / "stress-dark.png"))
    dlg.close()
    assert oc.open_stress() is dlg                 # one dialog per page
    dlg.close()

    # V/F curve editor: select the 1200 mV point, drop it to 3000 MHz, flatten above, apply
    vf = oc.rows["nv0.oc.vf_curve"]
    plot = vf.curve.plot
    assert len(plot.points) == 127 and plot.mode == "delta" and not vf.dirty(), (len(plot.points), plot.mode, vf.dirty(), plot.touched, vf.c.get("available"), vf.c.get("value", {}).get("points", [])[:1])
    p1200 = next(i for i, p in enumerate(plot.points) if p["mv"] == 1200)
    plot.sel = p1200
    plot.set_selected(3000)
    plot.flatten_above()
    assert vf.dirty() and all(y <= 3000 for y in plot.edit[p1200:])
    v = vf.value()
    assert "deltas" in v and v["deltas"][str(plot.points[p1200]["i"])] == 3000 - plot.points[p1200]["base"]
    assert oc.apply_rows([vf])
    _wait(app, lambda: ctrl("nv0.oc.vf_curve")["value"]["points"][p1200]["mhz"] == 3000, 5, "curve applied")
    _wait(app, lambda: not oc.rows["nv0.oc.vf_curve"].dirty(), 5, "curve row clean")
    assert "top 3000" in oc.rows["nv0.oc.vf_curve"].current.text()
    oc.rows["nv0.oc.vf_curve"].curve.plot.stock()
    assert oc.rows["nv0.oc.vf_curve"].dirty()
    oc.rows["nv0.oc.vf_curve"].curve.plot.reset()
    assert not oc.rows["nv0.oc.vf_curve"].dirty()

    # measured (read-only) AMD curve: browsable, not editable, never dirty
    mv = oc.rows["amd1.oc.vf_measured"]
    assert mv.curve.plot.readonly and mv.editor.isEnabled() and not mv.apply_btn.isVisibleTo(oc)
    assert len(mv.curve.plot.points) >= 30 and "bins" in mv.current.text()
    mv.curve.plot.sel = 3
    mv.curve.plot.set_selected(100)
    mv.curve.plot.offset_all(50)
    assert not mv.dirty() and mv.curve.plot.edit[3] == float(mv.curve.plot.points[3]["mhz"])
    assert not mv.curve.sel_spin.isVisibleTo(oc) and not mv.curve.btn_flat.isVisibleTo(oc)

    # unavailable control is disabled, says so in its label, and explains why in the tooltip (never inline)
    fan = oc.rows["nv0.oc.fan_speed"]
    assert not fan.editor.isEnabled() and not fan.hint.isVisibleTo(oc)
    assert "not available" in fan.label.text() and "manual" in fan.label.toolTip() and "manual" in fan.editor.toolTip()
    # a control whose hardware value the editor cannot show is not a pending change (fan curve of zeros)
    assert not any(r.dirty() for r in oc.rows.values()), [r.id for r in oc.rows.values() if r.dirty()]

    # danger=2 needs confirmation
    asked = []
    oc.confirm = lambda title, text: (asked.append(title), False)[1]
    oc.rows["nv0.oc.nvvdd_max"].set_value(1.05)
    assert not oc.apply_all()
    assert asked == ["Dangerous setting"]
    oc.confirm = lambda title, text: True
    oc.rows["amd1.oc.power_cap"].set_value(320)
    oc.rows["nv0.oc.fan_mode"].set_value("manual")
    assert oc.apply_all()
    _wait(app, lambda: ctrl("nv0.oc.nvvdd_max")["value"] == 1.05 and ctrl("amd1.oc.power_cap")["value"] == 320
          and ctrl("nv0.oc.fan_mode")["value"] == "manual", 5, "apply all")
    _wait(app, lambda: oc.rows["nv0.oc.fan_speed"].editor.isEnabled(), 5, "fan speed enabled")
    assert "OK" in oc.log.toPlainText()

    # an out-of-range apply is refused by the daemon and logged as FAIL
    assert not oc.apply_values([(ctrl("cpu.oc.boost_override"), 100)])   # unavailable: not sent
    oc.apply_values([(ctrl("amd1.oc.power_cap"), 5000)])                   # daemon must refuse
    _wait(app, lambda: "FAIL" in oc.log.toPlainText(), 5, "refusal logged")

    # profiles
    pth = oc.save_profile("smoke test")
    assert pth and json.loads(pth.read_text())["nv0.oc.core_offset"] == 150
    oc.rows["nv0.oc.core_offset"].set_value(0)
    oc.load_profile("smoke test")   # fills editors only (returns pending-change count)
    assert oc.rows["nv0.oc.core_offset"].value() == 150
    oc.revert_all()
    # profile application path
    data = json.loads(pth.read_text())
    data["nv0.oc.mem_offset"] = 500
    pth.write_text(json.dumps(data))
    assert oc.apply_profile("smoke test")
    _wait(app, lambda: ctrl("nv0.oc.mem_offset")["value"] == 500, 5, "profile applied")

    # leave a pending (unapplied) edit visible for the screenshot
    oc.rows["cpu.oc.co_all"].set_value(-20)
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "overclock-dark.png"))

    # reset to stock
    assert oc.reset_device("GPU 0: NVIDIA GeForce RTX 5080")
    _wait(app, lambda: ctrl("nv0.oc.core_offset")["value"] == 0 and ctrl("nv0.oc.nvvdd_max")["value"] == 1.095,
          5, "reset to stock")
    oc.revert_all()

    # --- OSD
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.osd))
    _wait(app, lambda: w.link.osd.get("items"), 5, "osd_get")
    assert w.link.osd["hotkey"] == "KEY_RIGHTCTRL+KEY_F12"
    assert w.overlay.isVisible(), "overlay should follow daemon enabled=True"
    w.osd.add_ids(["nv0.conn.pin3.a", "nv0.throttle.power"])
    _wait(app, lambda: "nv0.conn.pin3.a" in (w.link.osd.get("items") or []), 5, "osd items set")
    assert w.osd.list.count() == len(w.osd.items)
    # reorder like a drag would: move last item to the top
    w.osd.list.setCurrentRow(w.osd.list.count() - 1)
    w.osd.list.item(w.osd.list.count() - 1).setSelected(True)
    for _ in range(w.osd.list.count() - 1):
        w.osd.move_selected(-1)
    _wait(app, lambda: (w.link.osd.get("items") or [None])[0] == "nv0.throttle.power", 5, "reorder")
    w.osd.move_selected(1)
    _pump(app, 0.8)
    lines = Path(osd_file).read_text(encoding="utf-8").splitlines()
    assert len(lines) == len(w.osd.items) and ": " in lines[0], lines

    # MangoHud config + run its exec lines in /bin/sh against the mock's osd.txt
    w.osd.mh_path.setText(str(tmp / "MangoHud.conf"))
    out = w.osd.generate_mangohud()
    conf = Path(out).read_text(encoding="utf-8")
    assert "legacy_layout=0" in conf and "toggle_hud=Control_R+F12" in conf
    execs = [l[5:] for l in conf.splitlines() if l.startswith("exec=")]
    assert len(execs) == len(w.osd.items)
    for l in conf.splitlines():
        if not l.startswith("#"):
            assert "#" not in l, l
    res = subprocess.run(["/bin/sh"], input="\n".join(execs) + "\n", capture_output=True, text=True, timeout=5)
    vals = res.stdout.splitlines()
    assert len(vals) == len(execs) and all(v.strip() for v in vals), vals

    w.osd.avail.expandAll()
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "osd-dark.png"))

    # overlay screenshot composited over a fake game frame
    w.overlay.refresh()
    _pump(app, 0.2)
    ov = w.overlay.grab()
    bg = QPixmap(ov.width() + 260, ov.height() + 120)
    p = QPainter(bg)
    grad = QLinearGradient(QPointF(0, 0), QPointF(bg.width(), bg.height()))
    grad.setColorAt(0, QColor("#6f8fb5"))
    grad.setColorAt(0.55, QColor("#c9b48a"))
    grad.setColorAt(1, QColor("#3b4a2f"))
    p.fillRect(bg.rect(), grad)
    p.drawPixmap(18, 18, ov)
    p.end()
    bg.save(str(SHOTS / "overlay.png"))

    # toggle OSD -> overlay hides; toggle again -> shows
    w.toggle_osd()
    _wait(app, lambda: w.link.osd.get("enabled") is False, 5, "osd disabled")
    _wait(app, lambda: not w.overlay.isVisible(), 5, "overlay hidden")
    assert Path(osd_file).read_text() == ""
    w.toggle_osd()
    _wait(app, lambda: w.link.osd.get("enabled") is True and w.overlay.isVisible(), 5, "osd re-enabled")

    # light theme screenshot
    w.theme_actions["light"].trigger()
    w.tabs.setCurrentIndex(0)
    _pump(app, 1.2)
    w.grab().save(str(SHOTS / "sensors-light.png"))
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.graphs))
    _pump(app, 0.5)
    w.grab().save(str(SHOTS / "graphs-light.png"))
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.overclock))
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "overclock-light.png"))
    # Liquid Ass theme screenshots (every tab)
    from meat3.gui.common import theme
    w.theme_actions["liquid"].trigger()
    assert theme().glass and w.theme_actions["liquid"].isChecked()
    for page, nm in ((w.sensors, "sensors"), (w.graphs, "graphs"), (w.cores, "cores"),
                     (w.overclock, "overclock"), (w.osd, "osd")):
        w.tabs.setCurrentIndex(w.tabs.indexOf(page))
        _pump(app, 0.6)
        w.grab().save(str(SHOTS / f"{nm}-liquid.png"))
    w.theme_actions["dark"].trigger()
    assert not theme().glass

    # --- "System (follow KDE)": colours and style from kdeglobals, live when Plasma changes them
    from meat3.gui.common import kdeglobals_path, read_kde_scheme
    from PySide6.QtGui import QPalette
    kg = kdeglobals_path()                                  # XDG_CONFIG_HOME is the test's temp dir
    kg.parent.mkdir(parents=True, exist_ok=True)
    light = ("[Colors:Window]\nBackgroundNormal=239,240,241\nForegroundNormal=35,38,41\n"
             "[Colors:View]\nBackgroundNormal=255,255,255\nBackgroundAlternate=247,247,247\n"
             "ForegroundNormal=35,38,41\nForegroundInactive=112,125,138\nForegroundNegative=218,68,83\n"
             "ForegroundNeutral=246,116,0\nForegroundPositive=39,174,96\n"
             "[Colors:Selection]\nBackgroundNormal=61,174,233\nForegroundNormal=255,255,255\n"
             "[General]\nAccentColor=233,61,140\n[KDE]\nwidgetStyle=Fusion\n")
    kg.write_text(light)
    sc = read_kde_scheme()
    assert sc["window"].name() == "#eff0f1" and sc["accent"].name() == "#e93d8c" and sc["style"] == "Fusion"
    w.theme_actions["system"].trigger()
    t = theme()
    assert t.native and not t.dark and w.theme_actions["system"].isChecked()
    assert app.palette().color(QPalette.Window).name() == "#eff0f1"
    assert app.palette().color(QPalette.Highlight).name() == "#3daee9"
    assert t.accent.name() == "#e93d8c" and t.red.name() == "#da4453"
    assert t.style == "Fusion"                                 # kdeglobals [KDE] widgetStyle
    assert "QPushButton {" not in app.styleSheet()        # standard widgets left to the desktop style
    w.tabs.setCurrentIndex(w.tabs.indexOf(w.sensors))
    _pump(app, 0.4)
    w.grab().save(str(SHOTS / "sensors-system-light.png"))
    # a dark scheme without a [Colors:Button] section: missing colours must follow the scheme
    kg.write_text(light.replace("239,240,241", "32,35,38").replace("255,255,255\nBackgroundAlternate",
                                                                     "20,22,24\nBackgroundAlternate")
                  .replace("247,247,247", "29,31,34").replace("ForegroundNormal=35,38,41", "ForegroundNormal=252,252,252"))
    t0 = time.monotonic()
    while theme().window.name() != "#202326":                # Plasma switched to a dark scheme
        assert time.monotonic() - t0 < 8, "System theme did not follow the kdeglobals change"
        _pump(app, 0.1)
    assert theme().dark and app.palette().color(QPalette.Window).name() == "#202326"
    assert app.palette().color(QPalette.Button).lightness() < 128      # derived from the dark window
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "sensors-system-dark.png"))
    w.theme_actions["dark"].trigger()
    assert not theme().native and theme().style == "Fusion"
    kg.unlink()
    w.tabs.setCurrentIndex(0)

    # --- hotkey picker: typed combo -> daemon -> label
    from meat3.gui.osd import HotkeyDialog, pretty_hotkey
    hd = HotkeyDialog("KEY_RIGHTCTRL+KEY_F12")
    hd._typed("leftalt+o")
    assert hd.keys == ["KEY_LEFTALT", "KEY_O"] and hd.ok.isEnabled()
    assert "Alt_L+o" in hd.err.text()
    hd._typed("leftalt")
    assert not hd.ok.isEnabled()
    assert pretty_hotkey("KEY_RIGHTCTRL+KEY_F12") == "Right Ctrl + F12"
    assert w.osd.mh_global.text() == "In every game"
    got = {}
    w.link.request({"cmd": "osd_set", "hotkey": ["KEY_LEFTALT", "KEY_O"]}, lambda r: got.setdefault("r", r))
    _wait(app, lambda: "r" in got, 5, "osd_set hotkey")
    assert got["r"]["ok"], got
    _wait(app, lambda: "Left Alt + O" in w.osd.hotkey_lbl.text(), 5, "hotkey label follows daemon")

    # --- guard trip: status-bar warning, dialog with restore and dismiss
    assert not w.guard_btn.isVisible()
    got = {}
    w.link.request({"cmd": "mock_trip"}, lambda r: got.setdefault("r", r))
    _wait(app, lambda: "r" in got and got["r"]["ok"], 5, "mock trip")
    _wait(app, lambda: w.guard_btn.isVisible() and "pin overcurrent" in w.guard_btn.text(), 8, "guard button")
    _wait(app, lambda: ctrl("nv0.oc.power_limit")["value"] == 300, 5, "guard lowered the limit")
    w.show_guards()
    dlg = w._guard_dlg
    _wait(app, lambda: dlg.isVisible() and len(dlg.entries) == 1, 5, "guard dialog")
    from PySide6.QtWidgets import QPushButton
    restore = [b for b in dlg.body.findChildren(QPushButton) if b.text() == "Restore previous"]
    assert len(restore) == 1
    restore[0].click()
    _wait(app, lambda: ctrl("nv0.oc.power_limit")["value"] == 360, 8, "restore put the limit back")
    _wait(app, lambda: not w.guard_btn.isVisible(), 8, "guard button cleared after restore")
    _wait(app, lambda: "ok" in dlg.result_lbl.text(), 5, "restore result shown")
    dlg.close()
    w.link.request({"cmd": "mock_trip"}, lambda r: None)
    _wait(app, lambda: w.guard_btn.isVisible(), 8, "second trip")
    _wait(app, lambda: "pin overcurrent" in w.statusBar().currentMessage(), 8, "status-bar flash for a new trip")
    w.show_guards()
    dlg = w._guard_dlg
    _wait(app, lambda: dlg.isVisible() and len(dlg.entries) == 1, 5, "guard dialog again")
    dlg.btn_all.click()
    _wait(app, lambda: not w.guard_btn.isVisible(), 8, "dismiss all")
    dlg.close()
    assert ctrl("nv0.oc.power_limit")["value"] == 300                  # dismiss keeps the guard's value
    w.link.request({"cmd": "apply", "id": "nv0.oc.power_limit", "value": 360}, lambda r: None)
    _wait(app, lambda: ctrl("nv0.oc.power_limit")["value"] == 360, 5, "limit back for the rest of the test")

    # --- updates: status-bar button and dialog (mockd reports 2 new commits)
    w.started_version = "0ld0ld0"                      # this window predates the installed "mock" version
    w._poll_updates()
    _wait(app, lambda: w.upd_btn.isVisible(), 5, "update button")
    _wait(app, lambda: w.restart_btn.isVisible(), 5, "restart button for an older window")
    w.started_version = None
    w._poll_updates()
    _wait(app, lambda: not w.restart_btn.isVisible(), 5, "restart button hidden in a dev tree")

    # --- in-game config follows the desktop overlay's opacity and colours
    w.osd.mh_path.setText(str(tmp / "mh.conf"))
    w.osd.generate_mangohud(quiet=True)
    w.osd.opacity.setValue(80)
    _wait(app, lambda: "background_alpha=0.8" in (tmp / "mh.conf").read_text(), 5, "MangoHud follows opacity")
    txt = (tmp / "mh.conf").read_text()
    assert "background_color=" in txt and f"font_size={w.osd.mh_size.value()}" in txt
    assert w.upd_btn.text() == "⬆ v9.9.9 available", w.upd_btn.text()      # mockd reports a release tag
    w.show_updates()
    dlg = w._upd_dlg
    _wait(app, lambda: "Release v9.9.9 available" in dlg.head.text(), 5, "update dialog names the release")
    assert "mock change one" in dlg.text.toPlainText()
    assert dlg.btn_update.isEnabled()
    dlg.btn_update.click()
    _wait(app, lambda: "failed" in dlg.head.text().lower(), 5, "mock refuses update")
    dlg.close()

    # --- Experimental tab: notice gate, settings round-trip through mockd, firmware pin run with its log
    x = w.experimental
    w.show_page(x)
    _wait(app, lambda: x.stack.currentIndex() == 0, 5, "experimental notice shown first")
    b = w.baconator
    # Wendy's Double Baconator sits under Experimental: no top-level tab of its own, a page next to Hardware
    assert w.tabs.indexOf(b) == -1 and w.tabs.indexOf(x) == -1
    assert w.tabs.tabText(w.tabs.indexOf(w.exp_tabs)) == "Experimental"
    assert w.tabs.indexOf(w.osd) + 1 == w.tabs.indexOf(w.exp_tabs) == w.tabs.count() - 2     # the System tab comes last
    assert w.tabs.tabText(w.tabs.count() - 1) == "System" and w.tabs.widget(w.tabs.count() - 1) is w.system
    assert [w.exp_tabs.tabText(i) for i in range(w.exp_tabs.count())] == ["Hardware", "Wendy's Double Baconator", "Framenator"]
    assert w.tabs.currentWidget() is w.exp_tabs and w.exp_tabs.currentWidget() is x
    _wait(app, lambda: b.stack.currentIndex() == 0, 5, "baconator gate shown before the notice is accepted")
    assert not x.btn_enable.isEnabled()
    x.chk_understand.setChecked(True)
    assert x.btn_enable.isEnabled()
    x.btn_enable.click()
    _wait(app, lambda: x.stack.currentIndex() == 1, 5, "experimental page unlocked")

    # --- Wendy's Double Baconator tab: gate, settings round trip, launch options, session file, running games
    # the tray's entry opens the page under Experimental (show_page), whatever page was in front
    w.show_page(x)
    w._tray_bcn_open()
    assert w.tabs.currentWidget() is w.exp_tabs and w.exp_tabs.currentWidget() is b
    w.show_page(b)
    assert w.tabs.currentWidget() is w.exp_tabs and w.exp_tabs.currentWidget() is b
    _wait(app, lambda: b.stack.currentIndex() == 1 and b.state.get("ok"), 5, "baconator page shown after acceptance")
    assert "installed" in b.layer_lbl.text() and "Two RX 9070 XT" in b.pair_lbl.text()
    assert "card A" in b.gpus_lbl.text() and "card B" in b.gpus_lbl.text(), b.gpus_lbl.text()   # two cards, one name: roles shown
    assert b.cmb_gpu_a.count() >= 3 and b.cmb_gpu_a.itemData(0) == ""            # Automatic + the two cards
    _wait(app, lambda: b.table.isVisible() and b.table.rowCount() >= 1, 5, "running games table filled from the mock")
    assert not b.empty_lbl.isVisible() and b.table.item(0, 0).text() and b.table.item(0, 4).text() != "—"
    assert b.launch_lbl.text() == "WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%", b.launch_lbl.text()
    # the master switch (docs/baconator.md "The switch"): On in the mock; Off is reflected in the line and the table
    _wait(app, lambda: b.btn_switch.isChecked() and b.btn_switch.text().endswith(": On"), 5, "switch shown On")
    assert b.switch_lbl.text() == "On: 1 game running with it", b.switch_lbl.text()
    assert b.table.item(0, 3).text() == "with it", b.table.item(0, 3).text()
    b.switch_box.grab().save(str(SHOTS / "baconator-switch-on-dark.png"))
    b.btn_switch.click()
    _wait(app, lambda: b.switch_lbl.text() == "Off" and not b.btn_switch.isChecked(), 5, "switch turned Off")
    assert b.table.item(0, 3).text() == "without it: off by the switch", b.table.item(0, 3).text()
    if getattr(w, "tray", None) is not None:
        assert not w.tray_bcn.isChecked() and w.tray_bcn.text().endswith(": Off")
    b.switch_box.grab().save(str(SHOTS / "baconator-switch-off-dark.png"))
    b.btn_switch.click()
    _wait(app, lambda: b.btn_switch.isChecked() and b.switch_lbl.text().startswith("On"), 5, "switch back On")
    # Hold GPU clocks while active (ruling 52): off by default; on, the mock holds both cards and the rows say so
    assert not b.chk_hold.isChecked() and b.clocks_lbl.text().startswith("Off:"), b.clocks_lbl.text()
    assert "fan noise" in b.hold_lbl.text() and "restores on switch-off" in b.hold_lbl.text()
    b.chk_hold.setChecked(True)
    _wait(app, lambda: b.clocks_lbl.text().startswith("Holding 2 cards") and
          b.clocks_lbl.text().count("held by meat3, 3050 MHz, 69% busy") == 2, 5, "clock hold shown per card")
    b.switch_box.grab().save(str(SHOTS / "baconator-hold-clocks-dark.png"))
    b.chk_hold.setChecked(False)
    _wait(app, lambda: b.clocks_lbl.text().startswith("Off:") and "not held, 2540 MHz" in b.clocks_lbl.text(), 5,
          "clock hold off")
    # an older meat3d (no "clocks" in baconator_get): the option is not offered at all
    b._show_clocks({"ok": True, "settings": {}})
    assert b.chk_hold.isHidden() and b.hold_lbl.isHidden() and b.clocks_lbl.isHidden()
    b._show_clocks({"ok": True, "settings": {"hold_clocks": False}, "clocks": {"line": "Off: x", "cards": []}})
    assert not b.chk_hold.isHidden() and not b.hold_lbl.isHidden() and not b.chk_hold.isChecked()

    def bget():
        box = {}
        w.link.request({"cmd": "baconator_get"}, lambda r: box.setdefault("r", r))
        _wait(app, lambda: "r" in box, 5, "baconator_get")
        return box["r"]
    from meat3.core import baconator as core_bcn
    core_defaults = {k: core_bcn.DEFAULTS[k] for k in ("depth", "pace", "pace_policy", "latency", "latency_site",
                                                       "present_queue", "report", "depsync", "audit", "extra")}
    mi = b.cmb_mode.findData("mirror")
    b.cmb_mode.setCurrentIndex(mi)
    b.cmb_mode.activated.emit(mi)                                  # what a click on the entry does
    _wait(app, lambda: bget()["settings"]["mode"] == "mirror", 5, "mode saved through the daemon")
    _wait(app, lambda: b.cmb_mode.currentData() == "mirror" and "saved" in b.msg.text(), 5, "field follows the daemon")
    b.chk_same.setChecked(True)
    _wait(app, lambda: bget()["settings"]["same_device"] is True, 5, "same_device saved")
    b.ed_pattern.setText("abc")                                    # not a valid frame pattern
    b.ed_pattern.editingFinished.emit()
    _wait(app, lambda: "Not saved" in b.msg.text(), 5, "rejected value reported")
    _wait(app, lambda: b.ed_pattern.text() == "ab", 5, "rejected value restored the field")
    assert bget()["settings"]["pattern"] == "ab"
    # the session file needs a games list, and lives under the (redirected) XDG_CONFIG_HOME
    from meat3.osd import baconator as bcn
    envf = tmp / "config" / "environment.d" / "90-meat3-baconator.conf"
    assert bcn.env_file() == envf and not envf.exists() and not b.chk_every.isChecked()
    b.chk_every.setChecked(True)
    assert not b.chk_every.isChecked() and not envf.exists(), "session file must be refused with no games listed"
    assert "Couldn't change it" in b.msg.text()
    b.ed_games.setText("Darktide.exe, eurotrucks2")
    b.ed_games.editingFinished.emit()
    _wait(app, lambda: bget()["settings"]["games"] == ["Darktide.exe", "eurotrucks2"], 5, "games saved")
    b.chk_every.setChecked(True)
    assert envf.read_text().splitlines()[1:] == ["WDB_ENABLE=1", "WDB_CONFIG=/tmp/meat3/wdb.conf"], envf.read_text()
    b.ed_games.setText("")                                         # emptying the list withdraws the session file
    b.ed_games.editingFinished.emit()
    _wait(app, lambda: not envf.exists() and not b.chk_every.isChecked(), 5, "session file withdrawn with the list")
    b.chk_same.setChecked(False)
    _wait(app, lambda: bget()["settings"]["same_device"] is False, 5, "same_device cleared")
    # Vsync (ruling 55): a combo of the main settings, Game decides by default; the daemon writes WDB_VSYNC only off it
    assert b.cmb_vsync.isVisible() and b.vsync_lbl.text() == "Vsync"
    assert [b.cmb_vsync.itemText(i) for i in range(b.cmb_vsync.count())] == ["Game decides", "Off", "On"]
    assert b.cmb_vsync.currentData() == "app" == core_bcn.DEFAULTS["vsync"] and "tear" in b.cmb_vsync.toolTip()
    for val in ("off", "on", "app"):
        i = b.cmb_vsync.findData(val)
        b.cmb_vsync.setCurrentIndex(i)
        b.cmb_vsync.activated.emit(i)
        _wait(app, lambda v=val: bget()["settings"]["vsync"] == v, 5, f"vsync {val} saved through the daemon")
    # an older meat3d (no "vsync" in its settings): the combo is not offered; it comes back with a daemon that has it
    old_settings = {k: v for k, v in bget()["settings"].items() if k != "vsync"}
    b._fill_settings({"ok": True, "settings": old_settings})
    assert b.cmb_vsync.isHidden() and b.vsync_lbl.isHidden()
    b._fill_settings(bget())
    assert not b.cmb_vsync.isHidden() and b.cmb_vsync.currentData() == "app"
    # History images (ruling 66): next to Vsync, copied between the cards by default; the daemon writes WDB_AFR_HISTORY only off it
    assert b.cmb_history.isVisible() and b.history_lbl.text() == "History images"
    assert [b.cmb_history.itemData(i) for i in range(b.cmb_history.count())] == ["sync", "own", "own_pairs"]
    assert b.cmb_history.currentData() == "sync" == core_bcn.DEFAULTS["history"] and "shimmer" in b.cmb_history.toolTip()
    for val in ("own", "own_pairs", "sync"):
        i = b.cmb_history.findData(val)
        b.cmb_history.setCurrentIndex(i)
        b.cmb_history.activated.emit(i)
        _wait(app, lambda v=val: bget()["settings"]["history"] == v, 5, f"history {val} saved through the daemon")
    old_settings = {k: v for k, v in bget()["settings"].items() if k != "history"}
    b._fill_settings({"ok": True, "settings": old_settings})
    assert b.cmb_history.isHidden() and b.history_lbl.isHidden() and not b.cmb_vsync.isHidden()
    b._fill_settings(bget())
    assert not b.cmb_history.isHidden() and b.cmb_history.currentData() == "sync"
    # Advanced group: collapsed until opened; each knob is a combo the daemon validates; "other knobs" is the extra list
    assert not b.advanced.isVisible() and b.btn_adv.text().startswith("Advanced")
    b.btn_adv.setChecked(True)
    assert b.advanced.isVisible()
    assert b.cmb_gpu_a.isVisible() and b.cmb_gpu_b.isVisible(), "the GPU dropdowns are in the Advanced group"
    assert b.cmb_latency_site.findData("token") >= 0 and b.cmb_pace_policy.count() == 2 and b.cmb_depsync.count() == 2
    for cmb, key, val in ((b.cmb_depth, "depth", "2"), (b.cmb_pace, "pace", "off"), (b.cmb_latency, "latency", "low"),
                          (b.cmb_latency_site, "latency_site", "token"), (b.cmb_present_queue, "present_queue", "own"),
                          (b.cmb_report, "report", "1"), (b.cmb_pace_policy, "pace_policy", "image"),
                          (b.cmb_depsync, "depsync", "off")):  # auto is the default (ruling 54)
        assert cmb.findData(core_defaults[key]) >= 0 and cmb.currentData() == core_defaults[key], key
        i = cmb.findData(val)
        cmb.setCurrentIndex(i)
        cmb.activated.emit(i)
        _wait(app, lambda k=key, v=val: bget()["settings"][k] == v, 5, f"{key} saved through the daemon")
    b.ed_audit.setText("25")
    b.ed_audit.editingFinished.emit()
    _wait(app, lambda: bget()["settings"]["audit"] == "25", 5, "audit saved through the daemon")
    b.ed_audit.setText("often")                                    # not a number
    b.ed_audit.editingFinished.emit()
    _wait(app, lambda: "Not saved" in b.msg.text(), 5, "a bad audit count is refused")
    _wait(app, lambda: b.ed_audit.text() == "25", 5, "audit field restored")
    b.ed_extra.setText("WDB_AFR_TRANSPORT=hostptr, WDB_AFR_XFER=off")
    b.ed_extra.editingFinished.emit()
    _wait(app, lambda: bget()["settings"]["extra"] == ["WDB_AFR_TRANSPORT=hostptr", "WDB_AFR_XFER=off"], 5, "extra saved")
    b.ed_extra.setText("WDB_LOG_DIR=x")                            # not on the allowlist
    b.ed_extra.editingFinished.emit()
    _wait(app, lambda: "Not saved" in b.msg.text(), 5, "a knob off the list is refused")
    _wait(app, lambda: b.ed_extra.text() == "WDB_AFR_TRANSPORT=hostptr, WDB_AFR_XFER=off", 5, "field restored")
    _pump(app, 2.5)                                                # a poll with the group open
    w.grab().save(str(SHOTS / "baconator-advanced-dark.png"))
    for key in core_defaults:
        b._send({key: core_defaults[key]})
    _wait(app, lambda: all(bget()["settings"][k] == core_defaults[k] for k in core_defaults), 5, "advanced back to defaults")
    b.btn_adv.setChecked(False)
    assert not b.advanced.isVisible()
    mi = b.cmb_mode.findData("afr")
    b.cmb_mode.setCurrentIndex(mi)
    b.cmb_mode.activated.emit(mi)
    _wait(app, lambda: bget()["settings"]["mode"] == "afr", 5, "mode back to afr")
    # an old daemon answers ok=false: a plain sentence, no traceback, and the tab recovers
    b.on_state({"ok": False, "msg": "unknown command"})
    assert b.stack.currentIndex() == 2 and "update meat3d" in b.unavailable.text()
    _wait(app, lambda: b.stack.currentIndex() == 1, 6, "page back after the next poll")
    # --- "Pick from Steam": a fake library under a redirected HOME, scanned off the GUI thread
    from PySide6.QtCore import Qt
    home = tmp / "home"
    lib = home / ".local" / "share" / "Steam" / "steamapps"
    for appid, name, inst, exes in (("1001", "Space Game", "SpaceGame", {"SpaceGame.exe": 9000, "Tools/Editor.exe": 500}),
                                    ("1002", "Truck Sim", "TruckSim", {"bin/truck": 700}),
                                    ("1003", "Odd Name", "Odd", {"B\u00e4d Name.exe": 100}),
                                    ("228980", "Steamworks Common Redistributables", "Steamworks Shared", {"x.exe": 1})):
        lib.mkdir(parents=True, exist_ok=True)
        (lib / f"appmanifest_{appid}.acf").write_text('"AppState"\n{\n"appid" "%s"\n"name" "%s"\n"installdir" "%s"\n'
                                                      '"SizeOnDisk" "123456"\n}\n' % (appid, name, inst))
        for rel, size in exes.items():
            f = lib / "common" / inst / rel
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_bytes((b"\x7fELF" if not rel.endswith(".exe") else b"MZ") + b"\0" * size)
            if not rel.endswith(".exe"):
                f.chmod(0o755)
    old_home = os.environ.get("HOME")
    try:
        os.environ["HOME"] = str(tmp / "nohome")                       # first: no Steam at all -> the empty state
        dlg = b.pick_from_steam()
        _wait(app, lambda: dlg.scan is not None and dlg.empty.isVisibleTo(dlg), 5, "steam picker empty state")
        assert "No Steam library" in dlg.empty.text() and not dlg.btn_add.isEnabled()
        dlg.reject()
        os.environ["HOME"] = str(home)
        dlg = b.pick_from_steam()
        _wait(app, lambda: dlg.scan is not None and dlg.table.rowCount() == 3, 5, "steam picker lists the games (no tools)")
        assert [dlg.table.item(i, 0).text() for i in range(3)] == ["Odd Name", "Space Game", "Truck Sim"]
        assert dlg.table.cellWidget(1, 2).count() == 2 and dlg.exe_of(1) == "SpaceGame.exe"       # largest first, combo
        assert dlg.exe_of(2) == "truck" and not (dlg.table.item(0, 0).flags() & Qt.ItemIsSelectable)  # refused name is greyed
        dlg.table.selectRow(1)
        assert dlg.btn_add.isEnabled() and dlg.chosen() == ["SpaceGame.exe"]
        dlg.table.selectRow(0)                                         # a greyed row cannot be chosen
        assert not dlg.btn_add.isEnabled() and dlg.chosen() == []
        dlg.table.selectRow(1)
        _pump(app, 0.3)
        dlg.grab().save(str(SHOTS / "baconator-steam-dark.png"))
        dlg.filter.setText("space")
        assert dlg.table.isRowHidden(0) and not dlg.table.isRowHidden(1) and dlg.table.isRowHidden(2)
        dlg.table.selectRow(1)
        dlg.btn_add.click()
        _wait(app, lambda: bget()["settings"]["games"] == ["SpaceGame.exe"], 5, "picked game saved through the daemon")
        assert b.ed_games.text() == "SpaceGame.exe"
        # --- Games list and per-game profiles (baconator_profile_set / _del through the mock daemon)
        b._steam_games, b._scan_thread = None, None
        b.scan_steam()
        _wait(app, lambda: b._steam_games is not None and b.games_table.rowCount() == 3, 5, "games list from Steam")
        keys = [r[0] for r in b._game_rows]
        row = keys.index("1001")
        b.games_table.selectRow(row)
        assert b.btn_profile.isEnabled() and not b.btn_profile_rm.isEnabled()
        pd = b.edit_profile(row)
        assert pd.cmb_exe.currentText() == "SpaceGame.exe" and pd.cmb_exe.count() == 2
        pd.combos["mode"].setCurrentIndex(pd.combos["mode"].findData("mirror"))
        pd.ed_pattern.setText("aab")
        pd.combos["pace"].setCurrentIndex(pd.combos["pace"].findData("off"))
        pd.combos["pace_policy"].setCurrentIndex(pd.combos["pace_policy"].findData("image"))
        pd.combos["latency_site"].setCurrentIndex(pd.combos["latency_site"].findData("token"))
        pd.combos["depsync"].setCurrentIndex(pd.combos["depsync"].findData("auto"))
        pd.combos["vsync"].setCurrentIndex(pd.combos["vsync"].findData("off"))
        pd.ed_audit.setText("40")
        pd.ed_dep.setPlainText("version 1\nimage name=history policy=transfer\ndefault policy=tolerate\n")
        _pump(app, 0.2)
        pd.grab().save(str(SHOTS / "baconator-profile-dark.png"))
        pd.btn_save.click()
        _wait(app, lambda: (bget().get("profiles") or {}).get("1001", {}).get("mode") == "mirror", 5, "profile saved")
        assert bget()["profiles"]["1001"] == {"name": "Space Game", "processes": ["SpaceGame.exe"], "enabled": True,
                                              "mode": "mirror", "pattern": "aab", "pace": "off", "pace_policy": "image",
                                              "latency_site": "token", "depsync": "auto", "audit": "40",
                                              "vsync": "off", "dep_profile": "version 1\nimage name=history policy=transfer\n"
                                                             "default policy=tolerate\n"}
        _wait(app, lambda: b._game_rows and b._game_rows[0][0] == "1001", 5, "a game with a profile is listed first")
        assert b.games_table.item(0, 3).text() == ("mode=mirror, pattern=aab, pace=off, pace_policy=image, latency_site=token, "
                                                           "depsync=auto, audit=40, vsync=off, dependency profile (3 lines)")
        # an older meat3d (no vsync in its settings): the profile dialog does not offer vsync either (review F14)
        full_state = b.state
        b.state = {**full_state, "settings": {k: v for k, v in full_state["settings"].items() if k != "vsync"}}
        pd = b.edit_profile(0)
        assert "vsync" not in pd.combos and "vsync" not in pd.profile() and "depsync" in pd.combos
        pd.reject()
        # ... and one older than ruling 66 (no history) does not get the history combo
        b.state = {**full_state, "settings": {k: v for k, v in full_state["settings"].items() if k != "history"}}
        pd = b.edit_profile(0)
        assert "history" not in pd.combos and "history" not in pd.profile() and "vsync" in pd.combos
        pd.reject()
        b.state = full_state
        _pump(app, 0.1)
        pd = b.edit_profile(0)                                          # a bad pattern keeps the dialog open
        pd.ed_pattern.setText("xyz")
        pd.btn_save.click()
        assert pd.isVisible() and "pattern" in pd.problem.text()
        pd.ed_pattern.setText("aab")
        pd.ed_dep.setPlainText("version 1\nimage name=a")           # a rule with no policy: the line is named
        pd.btn_save.click()
        assert pd.isVisible() and "dep_profile line 2" in pd.problem.text()
        pd.reject()
        b.ed_new_game.setText("vkcube")                                 # a game outside Steam, by program name
        b.ed_new_game.returnPressed.emit()
        pd = b.profile_dialog
        assert pd.cmb_exe.currentText() == "vkcube"
        pd.chk_on.setChecked(False)
        pd.btn_save.click()
        _wait(app, lambda: (bget().get("profiles") or {}).get("vkcube", {}).get("enabled") is False, 5, "vkcube profile")
        _pump(app, 0.4)
        b.games_table.parentWidget().grab().save(str(SHOTS / "baconator-games-dark.png"))
        b.games_table.selectRow([r[0] for r in b._game_rows].index("vkcube"))
        assert b.btn_profile_rm.isEnabled()
        b.btn_profile_rm.click()
        _wait(app, lambda: "vkcube" not in (bget().get("profiles") or {}), 5, "vkcube profile removed")
        b.remove_profile([r[0] for r in b._game_rows].index("1001"))
        _wait(app, lambda: not bget().get("profiles"), 5, "profiles removed")
    finally:
        if old_home is None:
            os.environ.pop("HOME", None)
        else:
            os.environ["HOME"] = old_home
    b.ed_games.setText("")
    b.ed_games.editingFinished.emit()
    _wait(app, lambda: bget()["settings"]["games"] == [], 5, "games cleared again")
    b.ed_games.setText("")
    _pump(app, 0.5)
    w.grab().save(str(SHOTS / "baconator-dark.png"))
    w.theme_actions["liquid"].trigger()
    _pump(app, 0.6)
    w.grab().save(str(SHOTS / "baconator-liquid.png"))
    w.theme_actions["dark"].trigger()
    w.show_page(x)
    _wait(app, lambda: "nv0.oc.msvdd_offset" in w.overclock.rows, 5, "experimental control shown once accepted")
    _wait(app, lambda: x.guards.rowCount() >= 9, 5, "guard table filled")
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "experimental-dark.png"))
    x.spin_tbp.setValue(1.5)
    x.chk_allow.setChecked(True)
    x.btn_limits_apply.click()
    _wait(app, lambda: "limits saved" in x.msg.text(), 5, "limits saved")
    x.btn_vrm_apply.click()
    _wait(app, lambda: "regulator settings saved" in x.msg.text(), 5, "vrm settings saved")
    got = {}
    w.link.request({"cmd": "experimental_get"}, lambda r: got.setdefault("r", r))
    _wait(app, lambda: "r" in got, 5, "experimental_get")
    assert got["r"]["amdgpu_vrm"]["max_tbp_scale"] == 1.5 and got["r"]["amdgpu_vrm"]["allow_writes"] is True, got["r"]["amdgpu_vrm"]
    row = next(i for i in range(x.guards.rowCount()) if "scaled limits" in x.guards.item(i, 0).text() and "real power" in x.guards.item(i, 0).text())
    x.guards.item(row, 2).setText("550 W")
    x.btn_guards_apply.click()
    _wait(app, lambda: "guard changes saved" in x.msg.text(), 5, "guards saved")
    got.clear()
    w.link.request({"cmd": "experimental_get"}, lambda r: got.setdefault("r", r))
    _wait(app, lambda: "r" in got, 5, "experimental_get after guards")
    assert next(g for g in got["r"]["guards"] if g["name"] == x.guards.item(row, 0).text())["above"] == 550.0
    x.confirm = lambda title, text: True                  # no modal dialogs offscreen
    assert x.btn_pin.isEnabled()
    x.btn_pin.click()
    _wait(app, lambda: x.fw_log.isVisible() and "mock pin" in x.fw_log.toPlainText(), 5, "pin log streaming")
    _wait(app, lambda: "Reboot" in x.msg.text(), 8, "pin finished")
    assert "known-good" in x.fw_status.text()
    x.btn_disable.click()
    _wait(app, lambda: x.stack.currentIndex() == 0, 5, "notice back after disabling")
    _wait(app, lambda: "nv0.oc.msvdd_offset" not in w.overclock.rows, 5, "experimental control hidden again")

    # --- single instance: a second launch asks the first window to show itself and gets None back
    from meat3.gui.app import single_instance
    srv = single_instance(sock)
    assert srv is not None and srv.isListening()
    raised = []
    srv.newConnection.connect(lambda: raised.append(1))
    assert single_instance(sock) is None
    _wait(app, lambda: raised, 5, "existing window asked to raise")
    srv.close()
    w.tabs.setCurrentIndex(0)

    # --- daemon goes away: banner, '—'-safe, and recovery
    mock.terminate()
    mock.wait(5)
    _wait(app, lambda: w.banner_wrap.isVisible(), 10, "daemon-not-running banner")
    assert not w.overlay.isVisible()
    failed = {}
    w.link.request({"cmd": "apply", "id": "nv0.oc.core_offset", "value": 5}, lambda r: failed.setdefault("r", r))
    _wait(app, lambda: "r" in failed, 5, "failed request callback")
    assert failed["r"]["ok"] is False
    _pump(app, 0.3)
    w.grab().save(str(SHOTS / "daemon-absent.png"))

    mock2 = subprocess.Popen([sys.executable, "-m", "meat3.core.mockd", "--socket", sock,
                              "--osd-file", osd_file, "--rate", "0.5"], cwd=str(ROOT))
    try:
        w.link.retry()
        _wait(app, lambda: w.link.is_connected and not w.banner_wrap.isVisible(), 15, "reconnect")
        p = w.store.polls
        _wait(app, lambda: w.store.polls > p, 5, "poll after reconnect")
    finally:
        w.quit()
        mock2.terminate()
        mock2.wait(5)
    print(f"GUI smoke test OK; screenshots in {SHOTS}")


if __name__ == "__main__":
    test_gui_smoke()
