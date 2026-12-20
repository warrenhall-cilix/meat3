#!/usr/bin/env python3
"""SMOOTH.md from a run_smooth_pair.sh directory (python 3 standard library only; reads text, executes nothing).

Layout read: <dir>/setup.txt (key=value words), <dir>/runs/<config>/r<n>/{stdout.txt,wdb.log,rc.txt}.
Per run: AFR_GPULOAD (stdout: the application's frame rate and loads), and the last AFR_SCREEN, AFR_PACE, AFR_LAT and AFR_STATS
line of the layer's log (the destroy-time totals). Per configuration: the median over its runs of every figure.
"""
import os
import re
import statistics
import sys

KV = re.compile(r"(\w+)=(\S*)")


def kv(line):
    return dict(KV.findall(line))


def last_line(text, tag, pred=None):
    """The last line that starts (after any log prefix) with `tag `; with pred, the last whose fields satisfy it."""
    found = None
    for ln in text.splitlines():
        i = ln.find(tag + " ")
        if i < 0 or (i > 0 and ln[i - 1] not in " :]\t"):
            continue
        f = kv(ln[i:])
        if pred is None or pred(f):
            found = f
    return found


def num(d, k):
    if not d or k not in d:
        return None
    try:
        return float(d[k])
    except ValueError:
        return None


def read(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def parse_run(rdir):
    """The figures of one run (None where a line or field is missing)."""
    out = read(os.path.join(rdir, "stdout.txt"))
    log = read(os.path.join(rdir, "wdb.log"))
    rc = read(os.path.join(rdir, "rc.txt")).strip()
    g = last_line(out, "AFR_GPULOAD")
    # The measured swapchain: the AFR_SCREEN line with the most reported frames among the last per swapchain.
    scr = None
    for ln in log.splitlines():
        i = ln.find("AFR_SCREEN ")
        if i < 0:
            continue
        f = kv(ln[i:])
        if scr is None or (num(f, "reported") or 0) >= (num(scr, "reported") or 0):
            scr = f
    pace = last_line(log, "AFR_PACE")
    lat = last_line(log, "AFR_LAT")
    st = last_line(log, "AFR_STATS")
    r = {"rc": rc, "ok": rc == "0" and g is not None}
    avg = num(g, "app_ft_us_avg")
    r["fps"] = 1e6 / avg if avg else None
    r["load_a"], r["load_b"] = num(g, "load_a"), num(g, "load_b")
    r["present_mode"] = (g or {}).get("present_mode")
    r["scr_src"] = (scr or {}).get("src")
    r["scr_present_mode"] = (scr or {}).get("present_mode")
    for k in ("int_us_p50", "int_us_p95", "int_us_p99", "alt_pm", "age_a_us_p50", "age_a_us_p99", "age_b_us_p50", "age_b_us_p99",
              "dropped", "missed", "reported"):
        r["scr_" + k] = num(scr, k)
    if scr is not None and not num(scr, "reported"):
        # The screen measurement saw no frame (2026-11-18, FIFO on the tester's pair: released=1-3 reported=0 in 13 of 39 runs): no
        # on-screen figures for this run, not intervals of 0 that a median would take for perfectly even.
        for k in ("int_us_p50", "int_us_p95", "int_us_p99", "alt_pm", "age_a_us_p50", "age_a_us_p99", "age_b_us_p50", "age_b_us_p99"):
            r["scr_" + k] = None
        r["scr_empty"] = 1
    # Ruling 59 (judder; docs/AFR.md 19.5): appended to AFR_SCREEN. None when the layer has no such fields or nothing was measured.
    for k in JUDDER_KEYS:
        r["scr_" + k] = num(scr, k) if num(scr, "anim_n") or k in ("lat_a_us_p50", "lat_a_us_p95", "lat_b_us_p50", "lat_b_us_p95") else None
    # The same error with the first acquire's return as the frame's start (anim_acq_*, acq_alt_pm): what an application sees that reads
    # its clock after its own frame-in-flight wait; TWO_CARD_DAY rows 14 and 17 read it beside anim_err_*.
    for k in ACQ_KEYS:
        r["scr_" + k] = num(scr, k) if num(scr, "anim_acq_n") else None
    for o in ("a", "b"):  # no latency measured on that device: not a zero latency
        if not num(scr, f"lat_{o}_n"):
            r[f"scr_lat_{o}_us_p50"] = r[f"scr_lat_{o}_us_p95"] = None
    if r.get("scr_empty"):
        for k in JUDDER_KEYS + ACQ_KEYS:
            r["scr_" + k] = None
    for o in ("a", "b"):  # no age measured (mirror, or no kick): not a zero age
        if not num(scr, f"age_{o}_n"):
            r[f"scr_age_{o}_us_p50"] = r[f"scr_age_{o}_us_p99"] = None
    for k in ("ft_us_p50", "ft_us_p99", "alt_pm", "img_ft_us_p50", "img_ft_us_p99", "img_alt_pm", "late", "hr_svc_a_us", "hr_svc_b_us",
              "svc_a_us", "svc_b_us"):
        r["pace_" + k] = num(pace, k)
    for k in ("k2rel_a_us_p50", "k2rel_b_us_p50", "k2rel_a_us_p99", "k2rel_b_us_p99"):
        r["lat_" + k] = num(lat, k)
    r["stats_state"] = (st or {}).get("state")
    r["stats_off_reason"] = (st or {}).get("off_reason")
    r["present_queue"] = (st or {}).get("present_queue")
    r["app_alt_pm"] = num(g, "app_alt_pm")
    # Ruling 51 (WDB_AFR_PHASE; run_smooth_pair.sh --phase): the knob and mode (AFR_PACE_INIT) and the phase statistics appended to
    # AFR_PACE. A layer without them, or the knob off, leaves them None.
    pinit = last_line(log, "AFR_PACE_INIT")
    # What the layer chose (the afr_default row prints these: the configuration that sets none of the pacing or queue knobs).
    ainit = last_line(log, "AFR_INIT", lambda f: f.get("dev", "D0") == "D0") or last_line(log, "AFR_INIT")
    for k in ("depth", "transport", "present_queue", "present_queue_why", "latency"):
        r["init_" + k] = (ainit or {}).get(k)
    for k in ("mode", "policy"):
        r["pinit_" + k] = (pinit or {}).get(k)
    # Alternate frames must have stayed on for the whole run: a later AFR_OFF or MIRROR_B_DEGRADED, or the script's own invalid.txt
    # (run_smooth_pair.sh: rejected twice), makes the run invalid. Only the AFR configurations are checked (afr_*).
    bad = None
    inv = read(os.path.join(rdir, "invalid.txt")).strip()
    if inv:
        bad = inv.splitlines()[0]
    else:
        for ln in log.splitlines():
            if "AFR_OFF " in ln:
                bad = "AFR_OFF " + " ".join(x for x in ln[ln.find("AFR_OFF ") + 8:].split() if x.startswith("reason="))
                break
            if "MIRROR_B_DEGRADED " in ln:
                bad = "MIRROR_B_DEGRADED " + " ".join(x for x in ln[ln.find("MIRROR_B_DEGRADED ") + 18:].split() if x.startswith("reason="))
                break
        if bad is None and ainit is not None and ainit.get("state") == "off":
            bad = "AFR_INIT state=off reason=" + ainit.get("reason", "?")
        # As run_smooth_pair.sh afr_on: AFR_INIT state=on must be there (the layer loaded and turned alternate frames on), and the
        # last MIRROR_TOPOLOGY must say b_exec=full (B executing, not record-only). This also covers runs the script did not
        # check (rc != 0, --report-only on an older output directory).
        if bad is None and ainit is None:
            bad = "no AFR_INIT"
        if bad is None:
            topo = last_line(log, "MIRROR_TOPOLOGY")
            b_exec = (topo or {}).get("b_exec")
            if b_exec != "full":
                bad = "MIRROR_TOPOLOGY b_exec=" + (b_exec or "missing")
    r["bad"] = bad.strip() if bad else None
    r["phase"] = (pinit or {}).get("phase") or (pace or {}).get("phase")
    r["phase_mode"] = (pinit or {}).get("phase_mode") if r["phase"] not in (None, "off") else None
    for k in ("phase_pm_p50", "phase_holds", "phase_held_us"):
        r[k] = num(pace, k)
    # WDB_AFR_TRUE_DONE (docs/AFR.md 19.4): the true completion times appended to AFR_PACE (td=1). Absent or td=0: None.
    r["td"] = num(pace, "td")
    for k in ("td_alt_pm", "td_reorder", "td_n", "td_img_alt_pm", "td_c2d_a_us_p50", "td_c2d_a_us_p99", "td_svc_a_us_avg", "td_svc_b_us_avg"):
        r[k] = num(pace, k) if r["td"] else None
    return r


# AFR_SCREEN's judder fields (ruling 59), as parsed into scr_<key>.
JUDDER_KEYS = ("anim_n", "anim_err_us_p50", "anim_err_us_p95", "anim_err_us_p99", "anim_pm_p50", "anim_pm_p95", "lat_a_us_p50", "lat_a_us_p95",
               "lat_b_us_p50", "lat_b_us_p95", "lat_ab_diff_us", "start_alt_pm")
# The acquire-start variant of the same error (AFR_SCREEN anim_acq_*, acq_alt_pm; docs/AFR.md 19.5).
ACQ_KEYS = ("anim_acq_n", "anim_acq_us_p50", "anim_acq_us_p95", "anim_acq_pm_p95", "acq_alt_pm")

# Ruling 59 (c): a configuration qualifies against the default when its frame rate is within FPS_MARGIN below the default's and its
# on-screen interval p99 within P99_MARGIN above it; among those (the default included) the lowest anim_err p95 wins.
FPS_MARGIN = 0.02
P99_MARGIN = 0.15


def judder_ok(r, dflt):
    """Ruling 59 (c)'s two conditions against the default: (ok, why-not text)."""
    f, fd = r.get("fps"), dflt.get("fps")
    if f is None or fd is None or f < fd * (1.0 - FPS_MARGIN):
        return False, f"frame rate {fmt(f, 1)} vs {fmt(fd, 1)} fps"
    p, pd = r.get("scr_int_us_p99"), dflt.get("scr_int_us_p99")
    if p is None or pd is None or p > pd * (1.0 + P99_MARGIN):
        return False, f"on-screen p99 {fmt_ms(p)} vs {fmt_ms(pd)} ms"
    return True, ""


def judder_verdict(rows):
    """Ruling 59 (c) on this sweep: the lowest anim_err p95 among the valid AFR configurations that keep the frame rate within 2 per
    cent and the on-screen p99 within 15 per cent of the default's. None when no run carried the judder fields."""
    afr = [r for r in rows if r["name"].startswith("afr_") and r["good"] and r.get("scr_anim_err_us_p95") is not None and not is_invalid(r)]
    if not afr:
        return None
    dflt = next((r for r in afr if is_default_name(r["name"])), None)
    if dflt is None:
        best = min(afr, key=lambda r: r["scr_anim_err_us_p95"])
        return (f"Lowest animation error p95: **{config_label(best['name'])}** ({fmt(best['scr_anim_err_us_p95'])} us); the default did not run "
                "or was not valid, so ruling 59 (c)'s conditions were not checked.")
    ok, out = [], []
    for r in afr:
        good, why = (True, "") if r is dflt else judder_ok(r, dflt)
        (ok if good else out).append((r, why))
    best = min((r for r, _ in ok), key=lambda r: (r["scr_anim_err_us_p95"], r is not dflt))
    s = (f"Ruling 59 (c) on this sweep: **{config_label(best['name'])}**{' (the default)' if best is dflt else ''} has the lowest animation "
         f"error p95 ({fmt(best['scr_anim_err_us_p95'])} us, {fmt(best.get('scr_anim_pm_p95'))} per mille; default {fmt(dflt['scr_anim_err_us_p95'])} us) "
         f"among the configurations within {FPS_MARGIN * 100:.0f}% of the default's frame rate and {P99_MARGIN * 100:.0f}% of its on-screen p99.")
    if out:
        s += " Not qualified: " + "; ".join(f"{config_label(r['name'])} (anim p95 {fmt(r['scr_anim_err_us_p95'])} us; {why})" for r, why in out) + "."
    return s


def med(runs, k):
    v = [x[k] for x in runs if x.get(k) is not None]
    return statistics.median(v) if v else None


def fmt_ms(us):
    return "-" if us is None else f"{us / 1000:.2f}"


def fmt(v, nd=0):
    if v is None:
        return "-"
    return f"{v:.{nd}f}"


def config_label(name):
    if name == "base_nolayer":
        return "A alone, no layer"
    if name == "base_mirror":
        return "mirror (A presents)"
    if name == "base_alone":
        return "A alone, layer (afr pattern a)"
    return name.replace("afr_", "afr ").replace("_", " ")


# The old application-queue configuration (pace auto, release, depth 2, q-app) was "the default" before ruling 46; it is only labelled.
OLD_QUEUE_NAMES = ("afr_pace-auto_pol-release_d2_q-app", "afr_pace-auto_d2_q-app")
OLD_QUEUE_NOTE = " (the old application queue, the default before ruling 46)"


def is_default(name):
    """The comparison point: afr_default, the run that sets none of the layer's pacing or queue knobs (the layer's own defaults:
    what "with no overrides" means). The application queue (q-app) was the default before ruling 46; it is only one of the overrides."""
    return name == "afr_default"


def is_default_name(name):
    return is_default(name)


TEXT_KEYS = ("scr_src", "scr_present_mode", "present_mode", "present_queue", "stats_state", "stats_off_reason", "phase", "phase_mode",
             "init_depth", "init_transport", "init_present_queue", "init_present_queue_why", "init_latency", "pinit_mode", "pinit_policy")


def summarise(root):
    runs_dir = os.path.join(root, "runs")
    configs = {}
    if os.path.isdir(runs_dir):
        for c in sorted(os.listdir(runs_dir)):
            cdir = os.path.join(runs_dir, c)
            rs = [parse_run(os.path.join(cdir, r)) for r in sorted(os.listdir(cdir)) if os.path.isdir(os.path.join(cdir, r))]
            configs[c] = rs
    rows = []
    for c, rs in configs.items():
        good = [r for r in rs if r["ok"]]
        row = {"name": c, "runs": len(rs), "good": len(good), "scr_empty_n": sum(1 for r in good if r.get("scr_empty"))}
        # Alternate frames off or the run invalid (AFR configurations only): the row is shown but never ranked or named in the verdict.
        bads = [r["bad"] for r in rs if r.get("bad")] if c.startswith("afr_") else []
        row["bad_n"] = len(bads)
        row["bad_why"] = sorted(set(bads))
        for k in (good[0].keys() if good else []):
            if k not in TEXT_KEYS and k not in ("rc", "ok", "scr_empty", "bad"):
                row[k] = med(good, k)
        for k in TEXT_KEYS:
            vals = sorted({r.get(k) for r in good if r.get(k)})
            row[k] = "/".join(vals) if vals else None
        rows.append(row)
    return rows


PAIR_TEXT = {
    "same_device": "SAME DEVICE (one card as both A and B, WDB_TEST_SAME_DEVICE=1): a rehearsal of the tool. The two \"devices\" time-share "
                   "one GPU, so the cadence, alternation and frame-age figures below do NOT represent two cards; frame rate neither.",
    "mismatched": "MISMATCHED PAIR (two physically separate GPUs that are not identical cards, WDB_TEST_CHAOS=1) with per-device loads "
                  "equalised by calibration: on-screen cadence, alternation and frame age are meaningful (both devices take about the same time "
                  "per frame and truly run in parallel); the frame rate is NOT (it reflects the load chosen for the slower device).",
    "identical": "IDENTICAL CARDS: every figure below is meaningful.",
}


# A configuration is not "smoother" than the default when its worst-case on-screen intervals (p95, p99) are worse than the default's by
# more than this margin, however even its alternation is.
TAIL_MARGIN = 0.10


def tail_ok(r, dflt):
    """True when r's on-screen interval p95 and p99 are no worse than the default's by more than TAIL_MARGIN (a figure the default lacks is not compared)."""
    for k in ("scr_int_us_p95", "scr_int_us_p99"):
        d = dflt.get(k)
        if d is None:
            continue
        v = r.get(k)
        if v is None or v > d * (1.0 + TAIL_MARGIN):
            return False
    return True


def state_of(r):
    """The state cell: what the layer's last AFR_STATS said, or off / INVALID when alternate frames went off or the run was rejected."""
    if r.get("bad_n"):
        if any("AFR_OFF" in w or "state=off" in w or "MIRROR_B_DEGRADED" in w for w in r.get("bad_why", [])) or r.get("stats_state") == "off":
            return "OFF (not valid)"
        return "INVALID"
    if r["name"].startswith("afr_") and r.get("stats_state") == "off":
        return "OFF (not valid)"
    return r.get("stats_state") or "-"


def is_invalid(r):
    return r["name"].startswith("afr_") and state_of(r) in ("OFF (not valid)", "INVALID")


def verdict(rows):
    unranked = [r for r in rows if is_invalid(r)]
    note = ""
    if unranked:
        note = (" Not ranked, and not a basis for any verdict, because alternate frames were off or the run invalid (the state column): "
                + ", ".join(config_label(r["name"]) for r in unranked) + ".")
    afr = [r for r in rows if r["name"].startswith("afr_") and r["good"] and r.get("scr_alt_pm") is not None and not is_invalid(r)]
    if not afr:
        valid_ran = [r for r in rows if r["name"].startswith("afr_") and r["good"] and not is_invalid(r)]
        if unranked and not valid_ran:
            return "No verdict: alternate frames were off or the run invalid in every AFR configuration that ran (" + ", ".join(
                config_label(r["name"]) for r in unranked) + "). Nothing here measures alternate frames; fix the cause (see each run's wdb.log) and run again."
        return "No AFR configuration produced an AFR_SCREEN line with intervals: no verdict." + note
    return verdict_valid(rows, afr) + note


def verdict_valid(rows, afr):
    dflt = next((r for r in afr if is_default_name(r["name"])), None)
    key = lambda r: (r["scr_alt_pm"], r.get("scr_int_us_p99") or 0)
    if dflt is None:
        best = min(afr, key=key)
        return (f"Smoothest on screen: **{config_label(best['name'])}** (on-screen alternation {fmt(best['scr_alt_pm'])} per mille, "
                f"interval p99 {fmt_ms(best.get('scr_int_us_p99'))} ms); the default configuration (afr default: none of the layer's pacing or "
                "queue knobs set) did not run or was not valid, so its worst-case intervals were not compared.")
    # rank on alternation among the configurations whose p95 and p99 intervals are no worse than the default's (within the margin)
    ok = [r for r in afr if r is dflt or tail_ok(r, dflt)]
    best = min(ok, key=key)
    if best is dflt:
        others = sorted((r for r in afr if r is not dflt and r["scr_alt_pm"] < dflt["scr_alt_pm"]), key=key)[:3]
        s = (f"No configuration is smoother than the default on this pair: **{config_label(dflt['name'])}** "
             f"(on-screen alternation {fmt(dflt['scr_alt_pm'])} per mille, p95 {fmt_ms(dflt.get('scr_int_us_p95'))} ms, "
             f"p99 {fmt_ms(dflt.get('scr_int_us_p99'))} ms) stays.")
        if others:
            s += " Nearest candidates, each with a lower alternation but a worse worst-case interval (not smoother): " + "; ".join(
                f"{config_label(r['name'])} (alt {fmt(r['scr_alt_pm'])}, p95 {fmt_ms(r.get('scr_int_us_p95'))} ms, p99 {fmt_ms(r.get('scr_int_us_p99'))} ms)"
                for r in others) + "."
        return s
    s = (f"Smoothest on screen: **{config_label(best['name'])}** (on-screen alternation {fmt(best['scr_alt_pm'])} per mille, "
         f"interval p95 {fmt_ms(best.get('scr_int_us_p95'))} ms, p99 {fmt_ms(best.get('scr_int_us_p99'))} ms; ranked among the configurations whose "
         f"p95 and p99 are no worse than the default's by more than {TAIL_MARGIN * 100:.0f}%)")
    def pct(a, b):
        return "-" if a is None or not b else f"{(a - b) * 100.0 / b:+.1f}%"
    def age(r):
        v = [x for x in (r.get("scr_age_a_us_p50"), r.get("scr_age_b_us_p50")) if x is not None]
        return max(v) if v else None
    return (s + f"; against the default ({config_label(dflt['name'])}: {fmt(dflt['scr_alt_pm'])} per mille, p95 "
            f"{fmt_ms(dflt.get('scr_int_us_p95'))} ms, p99 {fmt_ms(dflt.get('scr_int_us_p99'))} ms) it costs {pct(best.get('fps'), dflt.get('fps'))} "
            f"in frame rate ({fmt(best.get('fps'), 1)} vs {fmt(dflt.get('fps'), 1)} fps) and {pct(age(best), age(dflt))} in on-screen frame age "
            f"(worse device's p50 {fmt_ms(age(best))} vs {fmt_ms(age(dflt))} ms).")


def render(root):
    setup = {}
    for ln in read(os.path.join(root, "setup.txt")).splitlines():
        for k, v in KV.findall(ln):
            setup[k] = v
    rows = summarise(root)
    kind = setup.get("pair_kind", "same_device")
    out = ["# SMOOTH: on-screen cadence of AFR on a pair", "", PAIR_TEXT.get(kind, kind), ""]
    out.append(f"Setup: {setup.get('width', '?')}x{setup.get('height', '?')}, present mode asked {setup.get('present_mode', '?')}, "
               f"{setup.get('frames', '?')} frames per run, {setup.get('reps', '?')} runs per configuration, exec=owner pattern ab, "
               f"target {setup.get('target_ms', '?')} ms per device frame, loads a={setup.get('load_a', '?')} b={setup.get('load_b', '?')}, "
               f"policy knob {setup.get('policy_knob', '?')}, present-queue knob {setup.get('present_queue_knob', '?')}.")
    obtained = sorted({r.get("present_mode") for r in rows if r.get("present_mode")})
    srcs = sorted({r.get("scr_src") for r in rows if r.get("scr_src")})
    # What the screen used: the layer's swapchain (AFR_SCREEN present_mode=). It differs from the application's when WDB_VSYNC
    # forces a mode (ruling 55: the application asks fifo, the layer creates A's swapchain with immediate under WDB_VSYNC=off).
    on_screen = sorted({m for r in rows if r.get("scr_present_mode") for m in r["scr_present_mode"].split("/")})
    out.append(f"Present mode obtained (application swapchain): {', '.join(obtained) or '-'}; used on screen (the layer's swapchain, "
               f"AFR_SCREEN present_mode; WDB_VSYNC changes it): {', '.join(on_screen) or '-'}; on-screen source: {', '.join(srcs) or '-'}.")
    out.append("")
    out.append("Per configuration, the median over its good runs. Intervals in ms; alternation (alt) in per mille: |interval k - interval "
               "k-1| summed over the sum of intervals, 0 = perfectly even. scr = on screen (AFR_SCREEN), rel = the pacer's releases "
               "(AFR_PACE ft/alt), img = the image cadence (AFR_PACE img_*). age = on-screen frame age per device (AFR_SCREEN age_a/age_b; "
               "AFR_LAT k2rel when screen age is missing). svc = the pacer's service-time estimates hr_svc_a/b.")
    out.append("")
    hdr = ["config", "runs ok", "fps", "scr p50", "scr p95", "scr p99", "scr alt", "rel p50", "rel p99", "rel alt", "img p50", "img p99",
           "img alt", "age A p50/p99", "age B p50/p99", "svc A/B", "late", "dropped+missed", "pq", "state"]
    # Ruling 51's columns, when any run's AFR_PACE carried phase statistics (run_smooth_pair.sh --phase; a layer with WDB_AFR_PHASE)
    with_phase = any(r.get("phase_pm_p50") is not None or (r.get("phase") or "off") != "off" for r in rows)
    if with_phase:
        hdr += ["phase", "phase_pm_p50", "phase_holds", "phase_held_us"]
    # WDB_AFR_TRUE_DONE's columns, when any run carried them (td=1)
    with_td = any(r.get("td") for r in rows)
    if with_td:
        hdr += ["true alt", "true img alt", "true reorder", "A call->done p50/p99", "true svc A/B"]
    # Ruling 59's columns, when any run's AFR_SCREEN carried the judder fields (a layer from 2026-11-19 on)
    with_judder = any(r.get("scr_anim_err_us_p95") is not None for r in rows)
    if with_judder:
        hdr += ["start alt", "anim p50/p95 us", "anim p50/p95 pm", "lat A p50/p95", "lat B p50/p95", "lat A-B", "acq alt",
                "anim(acq) p50/p95 us"]
    out.append("| " + " | ".join(hdr) + " |")
    out.append("|" + "---|" * len(hdr))
    for r in rows:
        aa = (r.get("scr_age_a_us_p50"), r.get("scr_age_a_us_p99"))
        ab = (r.get("scr_age_b_us_p50"), r.get("scr_age_b_us_p99"))
        if aa[0] is None:
            aa = (r.get("lat_k2rel_a_us_p50"), r.get("lat_k2rel_a_us_p99"))
        if ab[0] is None:
            ab = (r.get("lat_k2rel_b_us_p50"), r.get("lat_k2rel_b_us_p99"))
        dm = None
        if r.get("scr_dropped") is not None or r.get("scr_missed") is not None:
            dm = (r.get("scr_dropped") or 0) + (r.get("scr_missed") or 0)
        cells = [config_label(r["name"]) + (" (default)" if is_default_name(r["name"]) else
                                                   OLD_QUEUE_NOTE if r["name"] in OLD_QUEUE_NAMES else ""), f"{r['good']}/{r['runs']}", fmt(r.get("fps"), 1),
                 fmt_ms(r.get("scr_int_us_p50")), fmt_ms(r.get("scr_int_us_p95")), fmt_ms(r.get("scr_int_us_p99")), fmt(r.get("scr_alt_pm")),
                 fmt_ms(r.get("pace_ft_us_p50")), fmt_ms(r.get("pace_ft_us_p99")), fmt(r.get("pace_alt_pm")),
                 fmt_ms(r.get("pace_img_ft_us_p50")), fmt_ms(r.get("pace_img_ft_us_p99")), fmt(r.get("pace_img_alt_pm")),
                 f"{fmt_ms(aa[0])}/{fmt_ms(aa[1])}", f"{fmt_ms(ab[0])}/{fmt_ms(ab[1])}",
                 f"{fmt_ms(r.get('pace_hr_svc_a_us'))}/{fmt_ms(r.get('pace_hr_svc_b_us'))}", fmt(r.get("pace_late")), fmt(dm),
                 r.get("present_queue") or "-", state_of(r)]
        if with_phase:
            cells += [(r.get("phase") or "-") + (" " + r["phase_mode"] if r.get("phase_mode") else ""), fmt(r.get("phase_pm_p50")),
                      fmt(r.get("phase_holds")), fmt(r.get("phase_held_us"))]
        if with_td:
            td_on = bool(r.get("td"))
            cells += [fmt(r.get("td_alt_pm")) if td_on else "-", fmt(r.get("td_img_alt_pm")) if td_on else "-",
                      (f"{fmt(r.get('td_reorder'))}/{fmt(r.get('td_n'))}") if td_on else "-",
                      f"{fmt_ms(r.get('td_c2d_a_us_p50'))}/{fmt_ms(r.get('td_c2d_a_us_p99'))}" if td_on else "-",
                      f"{fmt_ms(r.get('td_svc_a_us_avg'))}/{fmt_ms(r.get('td_svc_b_us_avg'))}" if td_on else "-"]
        if with_judder:
            cells += [fmt(r.get("scr_start_alt_pm")), f"{fmt(r.get('scr_anim_err_us_p50'))}/{fmt(r.get('scr_anim_err_us_p95'))}",
                      f"{fmt(r.get('scr_anim_pm_p50'))}/{fmt(r.get('scr_anim_pm_p95'))}",
                      f"{fmt_ms(r.get('scr_lat_a_us_p50'))}/{fmt_ms(r.get('scr_lat_a_us_p95'))}",
                      f"{fmt_ms(r.get('scr_lat_b_us_p50'))}/{fmt_ms(r.get('scr_lat_b_us_p95'))}", fmt_ms(r.get("scr_lat_ab_diff_us")),
                      fmt(r.get("scr_acq_alt_pm")), f"{fmt(r.get('scr_anim_acq_us_p50'))}/{fmt(r.get('scr_anim_acq_us_p95'))}"]
        out.append("| " + " | ".join(cells) + " |")
    if with_judder:
        out.append("")
        out.append("Judder columns (ruling 59, AFR_SCREEN): a frame's start is the return of the previous vkQueuePresentKHR to the "
                   "application; start alt = the alternation of the start intervals (per mille, as scr alt); anim = |(screen step) - (start "
                   "step)| per frame, in us and in per mille of the mean on-screen interval (0 = the screen shows each frame as far after the "
                   "previous one as the application advanced); lat = start to screen per device (ms); lat A-B = |mean A - mean B| (ms); acq alt and anim(acq) = "
                   "the same with the frame's first acquire return as its start (what an application sees that reads its clock after its "
                   "own frame-in-flight wait; AFR_SCREEN acq_alt_pm, anim_acq_us_*). The judder verdict uses anim, not anim(acq).")
    if with_phase:
        out.append("")
        out.append("Phase columns (ruling 51: WDB_AFR_PHASE and its mode): phase_pm_p50 = B's image completion after A's in per mille of "
                   "the pair period (500 = evenly spaced), phase_holds = frame starts the offset delayed, phase_held_us = their total delay.")
    dr = next((r for r in rows if is_default_name(r["name"])), None)
    out.append("")
    if dr is None:
        out.append("Default (afr default: none of the layer's pacing or queue knobs set): not in this sweep.")
    else:
        out.append("Default (afr default: none of WDB_AFR_PACE, _PACE_POLICY, _DEPTH, _PRESENT_QUEUE, _LATENCY, _PHASE set); the layer chose "
                   f"(AFR_INIT / AFR_PACE_INIT): depth={dr.get('init_depth') or '-'} present_queue={dr.get('init_present_queue') or '-'} "
                   f"present_queue_why={dr.get('init_present_queue_why') or '-'} transport={dr.get('init_transport') or '-'} "
                   f"latency={dr.get('init_latency') or '-'} pace mode={dr.get('pinit_mode') or '-'} policy={dr.get('pinit_policy') or '-'} "
                   f"phase={dr.get('phase') or '-'}.")
    bad_rows = [r for r in rows if is_invalid(r)]
    if bad_rows:
        out.append("")
        out.append("NOT VALID: alternate frames went off (or a run was rejected) in " + "; ".join(
            f"{config_label(r['name'])}: {int(r['bad_n'])} run(s), {', '.join(r.get('bad_why') or ['-'])}" for r in bad_rows) +
            ". Their figures are not alternate-frame figures; they are not ranked and not in the verdict.")
    if with_td:
        out.append("")
        out.append("True-completion columns (WDB_AFR_TRUE_DONE=1, docs/AFR.md 19.4; '-' where the knob was off): true alt = alternation of "
                   "the frames' true completion times on the device that rendered them, in frame order, next to scr alt; true img alt = the "
                   "same for the image complete on A (A frames at their completion, B frames at their copy-in); true reorder = frames that "
                   "truly completed before the frame ahead of them / frames; A call->done = A's present call to its true completion (the "
                   "AFR_LAT render_a figure without the present thread's in-order look); true svc A/B = completion - max(kick, the device's "
                   "previous completion), averages, next to the pacer's estimates (svc A/B).")
    out.append("")
    out.append("Verdict: " + verdict(rows))
    jv = judder_verdict(rows)
    if jv:
        out.append("")
        out.append("Judder verdict: " + jv)
    if kind == "same_device":
        out.append("")
        out.append("(Same device: the verdict proves the tool end to end, not which configuration is smoothest on two cards.)")
    empty = [f'{r["name"]} ({int(r["scr_empty_n"])})' for r in rows if r.get("scr_empty_n")]
    if empty:
        out.append("")
        out.append("Runs whose AFR_SCREEN saw no frame (reported=0; left out of the on-screen medians): " + ", ".join(empty) + ".")
    short = [r["name"] for r in rows if r["good"] < r["runs"] or r["runs"] == 0]
    if short:
        out.append("")
        out.append("Configurations with failed runs (rc != 0 or no AFR_GPULOAD): " + ", ".join(short) + ".")
    # Rehearsal F8: a run skipped because run_smooth_pair.sh's --budget-s was spent leaves no run directory; name those configurations.
    try:
        reps = int(setup.get("reps", "0"))
    except ValueError:
        reps = 0
    fewer = [f'{r["name"]} ({r["runs"]}/{reps})' for r in rows if reps and r["runs"] < reps]
    if fewer:
        out.append("")
        out.append(f"Configurations with fewer runs than asked ({reps} per configuration; the time budget ran out: run_smooth_pair.sh "
                   "--budget-s, or a step stopped): " + ", ".join(fewer) + ".")
    return "\n".join(out) + "\n"


def main(argv):
    if len(argv) != 2:
        print("usage: smooth_report.py <run_smooth_pair.sh output directory>", file=sys.stderr)
        return 2
    text = render(argv[1])
    with open(os.path.join(argv[1], "SMOOTH.md"), "w", encoding="utf-8") as f:
        f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
