"""EDID parser (VESA E-EDID 1.4 base block, CTA-861 extension): name, size, timings, refresh range, HDR, VRR hints.
Read from /sys/class/drm/*/edid; never raises."""
from __future__ import annotations

import math
from typing import Optional

BIT_DEPTH = {1: 6, 2: 8, 3: 10, 4: 12, 5: 14, 6: 16}
EOTF = {0: "SDR gamma", 1: "HDR gamma", 2: "PQ (SMPTE ST 2084)", 3: "HLG"}
COLORIM = {0: "xvYCC601", 1: "xvYCC709", 2: "sYCC601", 3: "opYCC601", 4: "opRGB", 5: "BT.2020 cYCC", 6: "BT.2020 YCC", 7: "BT.2020 RGB"}
OUI = {(0x03, 0x0C, 0x00): "hdmi", (0xD8, 0x5D, 0xC4): "hdmi-forum", (0x1A, 0x00, 0x00): "amd"}


def _dtd(d: bytes) -> Optional[dict]:
    pc = d[0] | d[1] << 8
    if pc == 0 or len(d) < 18:
        return None
    ha, hb = d[2] | (d[4] & 0xF0) << 4, d[3] | (d[4] & 0x0F) << 8
    va, vb = d[5] | (d[7] & 0xF0) << 4, d[6] | (d[7] & 0x0F) << 8
    ht, vt = ha + hb, va + vb
    fl = d[17]
    out = {"pclk_mhz": pc / 100, "hactive": ha, "vactive": va, "htotal": ht, "vtotal": vt,
           "hso": d[8] | (d[11] & 0xC0) << 2, "hsw": d[9] | (d[11] & 0x30) << 4,
           "vso": (d[10] >> 4) | (d[11] & 0x0C) << 2, "vsw": (d[10] & 0xF) | (d[11] & 0x03) << 4,
           "w_mm": d[12] | (d[14] & 0xF0) << 4, "h_mm": d[13] | (d[14] & 0x0F) << 8, "interlaced": bool(fl & 0x80),
           "hz": (pc * 10000) / (ht * vt) if ht and vt else None}
    if (fl >> 3) & 3 == 3:
        out["sync"] = f"hsync {'+' if fl & 2 else '-'}, vsync {'+' if fl & 4 else '-'}"
    return out


def fmt_dtd(t: dict) -> str:
    return (f"{t['hactive']}x{t['vactive']}{'i' if t['interlaced'] else ''} @ {t['hz']:.2f} Hz  pixel clock {t['pclk_mhz']:.2f} MHz  "
            f"h {t['hactive']}+{t['hso']}+{t['hsw']}+{t['htotal'] - t['hactive'] - t['hso'] - t['hsw']} (total {t['htotal']})  "
            f"v {t['vactive']}+{t['vso']}+{t['vsw']}+{t['vtotal'] - t['vactive'] - t['vso'] - t['vsw']} (total {t['vtotal']})"
            + (f"  {t['sync']}" if t.get("sync") else "")) if t.get("hz") else "invalid timing"


def parse(b: bytes) -> Optional[dict]:
    try:
        return _parse(b)
    except (IndexError, ValueError, ZeroDivisionError):
        return None


def _parse(b: bytes) -> Optional[dict]:
    if len(b) < 128 or b[:8] != bytes([0, 255, 255, 255, 255, 255, 255, 0]):
        return None
    m = (b[8] << 8) | b[9]
    e: dict = {"pnp": "".join(chr(((m >> s) & 31) + 64) for s in (10, 5, 0)), "product": b[10] | b[11] << 8,
               "serial_bin": int.from_bytes(b[12:16], "little"), "week": b[16], "year": 1990 + b[17],
               "version": f"{b[18]}.{b[19]}", "digital": bool(b[20] & 0x80), "w_cm": b[21], "h_cm": b[22],
               "name": "", "serial_text": "", "range": None, "dtds": [], "vics": [], "hdr": None, "colorimetry": [],
               "freesync": None, "hdmi_vrr": None, "hdmi_tmds_mhz": None, "ext": b[126], "audio": False}
    if e["digital"]:
        e["bits"] = BIT_DEPTH.get((b[20] >> 4) & 7)
    if e["w_cm"] and e["h_cm"]:
        e["diag_in"] = math.hypot(e["w_cm"], e["h_cm"]) / 2.54
    for i in range(4):
        d = b[54 + 18 * i:72 + 18 * i]
        if d[0] or d[1]:
            t = _dtd(d)
            if t:
                e["dtds"].append(t)
            continue
        tag, txt = d[3], d[5:18].split(b"\n")[0].decode("ascii", "replace").strip()
        if tag == 0xFC:
            e["name"] = txt
        elif tag == 0xFF:
            e["serial_text"] = txt
        elif tag == 0xFD:
            f = d[4]
            vmin, vmax, hmin, hmax = d[5], d[6], d[7], d[8]
            if f & 3 == 3:
                vmin, vmax = vmin + 255, vmax + 255
            elif f & 3 == 2:
                vmax += 255
            if (f >> 2) & 3 == 3:
                hmin, hmax = hmin + 255, hmax + 255
            elif (f >> 2) & 3 == 2:
                hmax += 255
            e["range"] = {"vmin": vmin, "vmax": vmax, "hmin": hmin, "hmax": hmax, "pclk_max": d[9] * 10}
    for n in range(min(b[126], (len(b) // 128) - 1)):
        x = b[128 * (n + 1):128 * (n + 2)]
        if len(x) < 128 or x[0] != 0x02:
            continue
        end = x[2]
        e["audio"] = e["audio"] or bool(x[3] & 0x40)
        pos = 4
        while pos < end and pos < 127:
            tag, ln = x[pos] >> 5, x[pos] & 0x1F
            d = x[pos + 1:pos + 1 + ln]
            if tag == 2:
                e["vics"] += [v & 0x7F if (v & 0x7F) <= 64 else v for v in d]
            elif tag == 3 and ln >= 3:
                kind = OUI.get((d[0], d[1], d[2]))
                if kind == "amd" and ln >= 7:
                    e["freesync"] = {"min": d[5], "max": d[6]}
                elif kind == "hdmi-forum" and ln >= 6:
                    e["hdmi_tmds_mhz"] = d[4] * 5
                    if ln >= 9:
                        lo, hi = d[7] & 0x3F, ((d[7] & 0xC0) << 2) | d[8]
                        if lo or hi:
                            e["hdmi_vrr"] = {"min": lo, "max": hi}
            elif tag == 7 and ln >= 2:
                ex = d[0]
                if ex == 5:
                    e["colorimetry"] = [COLORIM[i] for i in range(8) if d[1] & (1 << i)]
                elif ex == 6 and ln >= 3:
                    h = {"eotf": [EOTF[i] for i in range(4) if d[1] & (1 << i)]}
                    if ln >= 4 and d[3]:
                        h["max_nits"] = 50 * 2 ** (d[3] / 32)
                    if ln >= 5 and d[4]:
                        h["avg_nits"] = 50 * 2 ** (d[4] / 32)
                    if ln >= 6 and d[5] and h.get("max_nits"):
                        h["min_nits"] = h["max_nits"] * (d[5] / 255) ** 2 / 100
                    e["hdr"] = h
            pos += 1 + ln
        p = end
        while p + 18 <= 127 and (x[p] or x[p + 1]):
            t = _dtd(x[p:p + 18])
            if t:
                e["dtds"].append(t)
            p += 18
    return e
