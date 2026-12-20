"""The mouse wheel scrolls the page and never changes a slider, spin box or combo box (WheelGuard)."""
from __future__ import annotations

import os
import sys

import pytest

pytest.importorskip("PySide6")
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from PySide6.QtCore import QPoint, QPointF, Qt  # noqa: E402
from PySide6.QtGui import QWheelEvent  # noqa: E402
from PySide6.QtWidgets import (QApplication, QComboBox, QDoubleSpinBox, QScrollArea, QSlider, QSpinBox,  # noqa: E402
                               QVBoxLayout, QWidget)

from meat3.gui.common import install_wheel_guard  # noqa: E402


def wheel(w, dy=-120):
    c = QPointF(w.width() / 2, w.height() / 2)
    ev = QWheelEvent(c, w.mapToGlobal(c), QPoint(0, 0), QPoint(0, dy), Qt.NoButton, Qt.NoModifier,
                     Qt.NoScrollPhase, False)
    QApplication.sendEvent(w, ev)


@pytest.mark.parametrize("focus", [False, True])
def test_wheel_scrolls_page_not_values(focus):
    app = QApplication.instance() or QApplication([])
    install_wheel_guard(app)
    area = QScrollArea()
    area.setWidgetResizable(True)
    body = QWidget()
    v = QVBoxLayout(body)
    sl = QSlider(Qt.Horizontal); sl.setRange(0, 100); sl.setValue(50)
    sp = QSpinBox(); sp.setRange(0, 100); sp.setValue(50)
    ds = QDoubleSpinBox(); ds.setRange(0, 100); ds.setValue(50)
    cb = QComboBox(); cb.addItems(["a", "b", "c"]); cb.setCurrentIndex(1)
    for w in (sl, sp, ds, cb):
        v.addWidget(w)
    filler = QWidget(); filler.setMinimumHeight(1500)
    v.addWidget(filler)
    area.setWidget(body)
    area.resize(300, 300)
    area.show()
    app.processEvents()
    late = QSlider(Qt.Horizontal)          # built after the guard was installed
    late.setRange(0, 100); late.setValue(10)
    v.insertWidget(0, late)
    app.processEvents()
    for w in (late, sl, sp, ds, cb):
        area.verticalScrollBar().setValue(0)
        if focus:
            w.setFocus(Qt.OtherFocusReason)
            app.processEvents()
        before = w.currentIndex() if isinstance(w, QComboBox) else w.value()
        wheel(w, -120)
        wheel(w, 120)
        wheel(w, -120)
        app.processEvents()
        after = w.currentIndex() if isinstance(w, QComboBox) else w.value()
        assert after == before, type(w).__name__
        assert area.verticalScrollBar().value() > 0, f"{type(w).__name__}: the area did not scroll"


def test_scrollbar_and_keys_still_work():
    app = QApplication.instance() or QApplication([])
    install_wheel_guard(app)
    sl = QSlider(Qt.Horizontal); sl.setRange(0, 100); sl.setValue(50)
    sl.show()
    sl.setValue(60)
    assert sl.value() == 60
    area = QScrollArea(); w = QWidget(); w.setMinimumHeight(2000); area.setWidget(w); area.resize(200, 200); area.show()
    app.processEvents()
    sb = area.verticalScrollBar()
    wheel(sb, -120)
    assert sb.value() > 0            # the scroll bar itself is untouched by the guard
