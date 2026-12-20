#!/usr/bin/env python3
"""tune_report.py: the tuning harness's reader and judge (scripts/run_tune.sh runs it; Python 3 standard library only).

The harness writes one directory per run:  <out>/runs/<config>/<workload>/rep<N>/  holding env.txt (the knobs of the run, one
NAME=value per line), the layer logs (layer-*.log, absent for the baseline), wdb_smoke's own log (wdb_smoke-*.log) and stdout.txt,
and the file "done" (the exit status) once the run is over. This tool only reads them; it executes nothing.

Subcommands:
  knobs <dir>             the knob names the layer lists in its `config:` lines (one per line), from the layer logs under <dir>
  metrics <repdir>        one run's figures as JSON
  spread <cfgdir/wl>      exit 0 when the reps there agree (frame-rate spread <= --max-spread), 1 when another rep is wanted
  combo <out>             the env line of the best combination of the one-factor winners (empty when no factor beat the default)
  report <out>            writes <out>/TUNE.md and prints its headline table

Scoring (stated in TUNE.md as well): a configuration is ACCEPTABLE on a workload when nothing failed (wdb_smoke passed, no AFR_OFF,
B not degraded, no handover failure) and its cadence unevenness (the on-screen alt_pm when AFR_SCREEN is present, else the image
cadence img_alt_pm, else the release cadence alt_pm, else the application's app_alt_pm) is under --max-alt-pm (default 150 per mille).
A configuration is acceptable overall when it is acceptable on every workload it ran. Among acceptable ones the highest mean frame
rate relative to the baseline wins; configurations within 2% of the best are tied and the tie goes to the lower frame age (AFR_LAT
k2rel p50, the worse of the two devices).
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import statistics
import sys

MAX_ALT_PM = 150
MAX_SPREAD = 0.10
TIE = 0.02

# The sweep (run_tune.sh runs the same list: `configs` prints it). name, factor, knobs. The "afr" row is the centre every
# one-factor row changes one knob of. A knob the layer does not list skips the row.
CENTRE = {"WDB_ENABLE": "1", "WDB_MODE": "afr", "WDB_AFR_EXEC": "owner", "WDB_AFR_PATTERN": "ab"}
SWEEP = [
    ("baseline", "-", {"WDB_ENABLE": "0"}),
    ("afr", "-", {}),
    ("depth0", "WDB_AFR_DEPTH", {"WDB_AFR_DEPTH": "0"}),
    ("depth2", "WDB_AFR_DEPTH", {"WDB_AFR_DEPTH": "2"}),
    ("depth3", "WDB_AFR_DEPTH", {"WDB_AFR_DEPTH": "3"}),
    ("pace_off", "WDB_AFR_PACE", {"WDB_AFR_PACE": "off"}),
    ("pace_auto", "WDB_AFR_PACE", {"WDB_AFR_PACE": "auto"}),
    ("policy_release", "WDB_AFR_PACE_POLICY", {"WDB_AFR_PACE_POLICY": "release"}),
    ("policy_image", "WDB_AFR_PACE_POLICY", {"WDB_AFR_PACE_POLICY": "image"}),
    ("tp_auto", "WDB_AFR_TRANSPORT", {"WDB_AFR_TRANSPORT": "auto"}),
    ("tp_dmabuf", "WDB_AFR_TRANSPORT", {"WDB_AFR_TRANSPORT": "dmabuf"}),
    ("tp_hostptr", "WDB_AFR_TRANSPORT", {"WDB_AFR_TRANSPORT": "hostptr"}),
    ("tp_memcpy", "WDB_AFR_TRANSPORT", {"WDB_AFR_TRANSPORT": "memcpy"}),
    ("pq_app", "WDB_AFR_PRESENT_QUEUE", {"WDB_AFR_PRESENT_QUEUE": "app"}),
    ("pq_own", "WDB_AFR_PRESENT_QUEUE", {"WDB_AFR_PRESENT_QUEUE": "own"}),
    ("lat_off", "WDB_AFR_LATENCY", {"WDB_AFR_LATENCY": "off"}),
    ("lat_low", "WDB_AFR_LATENCY", {"WDB_AFR_LATENCY": "low"}),
    ("lat_ultra", "WDB_AFR_LATENCY", {"WDB_AFR_LATENCY": "ultra"}),
    ("mirror", "-", {"WDB_ENABLE": "1", "WDB_MODE": "mirror"}),  # a reference, not a candidate: last, so a short budget spends on AFR
]
# Reference rows: shown for comparison, never recommended, their cadence not judged (the application's own present-to-present
# cadence under an immediate-mode swapchain is uneven by itself: it is the yardstick, not a candidate).
REFERENCES = ("baseline", "mirror")
# meat3's own setting for a knob (meat3/core/baconator.py); anything else goes through extra=
MEAT3_KEYS = {"WDB_MODE": "mode", "WDB_AFR_PATTERN": "pattern", "WDB_AFR_EXEC": "exec", "WDB_AFR_DEPTH": "depth",
              "WDB_AFR_PACE": "pace", "WDB_AFR_LATENCY": "latency", "WDB_AFR_PRESENT_QUEUE": "present_queue"}

CONFIG_RE = re.compile(r" config: (WDB_[A-Z0-9_]+)=")
KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(\S*)")


def sweep_env(name: str) -> dict:
    for n, _f, k in SWEEP:
        if n == name:
            return dict(k) if n in ("baseline", "mirror") else {**CENTRE, **k}
    raise KeyError(name)


def kv(line: str) -> dict:
    return {k: v for k, v in KV_RE.findall(line)}


def _num(v, default=None):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def _read(path: str) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def layer_logs(d: str) -> list:
    return sorted(glob.glob(os.path.join(d, "layer-*.log")))


def knobs_in(d: str) -> list:
    names = []
    for p in layer_logs(d) + sorted(glob.glob(os.path.join(d, "*", "layer-*.log"))):
        for m in CONFIG_RE.finditer(_read(p)):
            if m.group(1) not in names:
                names.append(m.group(1))
    return names


def _last(lines: list, tag: str) -> dict:
    """The last line carrying the tag (the why=destroy one when present: it closes the run), as key=value pairs."""
    pick = None
    for ln in lines:
        if f" {tag} " in ln:
            if pick is None or "why=destroy" in ln or "why=destroy" not in pick:
                pick = ln
    return kv(pick) if pick else {}


def metrics(rep: str) -> dict:
    """One run's figures. Every field is optional: a layer that does not print it leaves it out."""
    m: dict = {"dir": rep}
    env = {}
    for ln in _read(os.path.join(rep, "env.txt")).splitlines():
        if "=" in ln:
            k, v = ln.split("=", 1)
            env[k.strip()] = v.strip()
    m["env"] = env
    done = _read(os.path.join(rep, "done")).strip()
    m["exit"] = int(done) if done.lstrip("-").isdigit() else None
    # wdb_smoke's own log; its stdout carries the same lines, so it is read only when there is no log
    smoke = "\n".join(_read(p) for p in sorted(glob.glob(os.path.join(rep, "wdb_smoke-*.log")))) or _read(os.path.join(rep, "stdout.txt"))
    failures = []
    gl = [kv(ln) for ln in smoke.splitlines() if "AFR_GPULOAD " in ln or "AFR_GAMELIKE " in ln]
    if gl:
        g = gl[-1]
        avg = _num(g.get("app_ft_us_avg"))
        if avg:
            m["fps"] = 1e6 / avg
        for k in ("app_ft_us_p50", "app_ft_us_p99", "app_alt_pm", "extent", "gpu_load"):
            if k in g:
                m[k] = _num(g[k], g[k]) if k != "extent" else g[k]
    res = [kv(ln) for ln in smoke.splitlines() if "SMOKE scenario=" in ln]
    if res:
        bad = [r for r in res if r.get("result") == "fail"]
        if bad:
            failures.append("wdb_smoke failed: " + ",".join(r.get("scenario", "?") for r in bad))
        if all(r.get("result") == "skip" for r in res):
            failures.append("wdb_smoke skipped the scenario")
    elif m["exit"] is not None:
        failures.append("no wdb_smoke result (exit %s)" % m["exit"])
    if m["exit"] not in (None, 0) and not failures:
        failures.append("exit status %s" % m["exit"])
    lines = []
    for p in layer_logs(rep):
        lines.extend(_read(p).splitlines())
    m["layer"] = bool(lines)
    if lines:
        pace = _last(lines, "AFR_PACE")
        for k in ("alt_pm", "ft_us_p50", "ft_us_p95", "ft_us_p99", "releases", "late"):
            if k in pace and (k == "releases" or _num(pace.get("releases"), 1)):
                m[k] = _num(pace[k])
        if _num(pace.get("img_n"), 0):  # the image cadence only counts when the layer sampled images (img_n > 0)
            for k in ("img_alt_pm", "img_ft_us_p50", "img_ft_us_p99"):
                if k in pace:
                    m[k] = _num(pace[k])
        scr = _last(lines, "AFR_SCREEN")
        for k, v in scr.items():
            if k.endswith("alt_pm") or k.startswith("ft_us") or k in ("frames", "source"):
                m["screen_" + k] = _num(v, v)
        lat = _last(lines, "AFR_LAT")
        ages = [_num(lat.get(k)) for k in ("k2rel_a_us_p50", "k2rel_b_us_p50")]
        ages = [a for a in ages if a]
        if ages:
            m["age_us_p50"] = max(ages)
        ages99 = [_num(lat.get(k)) for k in ("k2rel_a_us_p99", "k2rel_b_us_p99")]
        ages99 = [a for a in ages99 if a]
        if ages99:
            m["age_us_p99"] = max(ages99)
        st = _last(lines, "AFR_STATS")
        for k in ("frames", "frames_a", "frames_b", "handovers", "handover_fail", "handover_us_p50", "handover_us_p99"):
            if k in st:
                m["afr_" + k] = _num(st[k])
        for k in ("transport", "depth", "state", "off_reason"):
            if k in st:
                m["afr_" + k] = st[k]
        xf = _last(lines, "AFR_XFER")
        if "rung" in xf:
            m["xfer_rung"] = xf["rung"]
        # the legs of a handover: waiting for the producer, the copy, the host side of the transport, the present copy-in
        for k in ("handover_wait_us_avg", "handover_copy_us_avg", "xfer_host_us_avg", "own_copyin_us_p50", "pt_wait_b_us_p50",
                  "xfer_fallbacks", "xfer_channel_fail"):
            if k in st:
                m["afr_" + k] = _num(st[k])
        ms = _last(lines, "MIRROR_STATS")
        if ms.get("b_state") and ms["b_state"] != "healthy":
            failures.append("B %s" % ms["b_state"])
        if _num(ms.get("degrade_events"), 0):
            failures.append("degrade_events=%s" % ms["degrade_events"])
        if _num(ms.get("b_failures"), 0):
            failures.append("b_failures=%s" % ms["b_failures"])
        for ln in lines:
            if " AFR_OFF " in ln:
                failures.append("AFR_OFF reason=%s" % kv(ln).get("reason", "?"))
                break
        for ln in lines:
            if " MIRROR_FALLBACK " in ln:
                failures.append("MIRROR_FALLBACK reason=%s" % kv(ln).get("reason", "?"))
                break
        if _num(st.get("handover_fail"), 0):
            failures.append("handover_fail=%s" % st["handover_fail"])
        if st.get("state") not in (None, "on") and env.get("WDB_MODE") == "afr":
            failures.append("AFR state=%s off_reason=%s" % (st.get("state"), st.get("off_reason")))
    elif env.get("WDB_ENABLE") == "1" and m["exit"] is not None:
        failures.append("no layer log (the layer did not load)")
    m["failures"] = failures
    m["uneven_pm"], m["uneven_src"] = unevenness(m)
    return m


# --cadence: which cadence judges. auto = the closest to the screen the layer reports (screen, then image, then release); a
# named source starts the search there (the release cadence is the one a same-device rehearsal can judge: on one card A's and
# B's images complete on the same queue, so the image cadence comes in pairs whatever the knobs do).
CADENCES = (("screen_alt_pm", "screen"), ("img_alt_pm", "image"), ("alt_pm", "release"), ("app_alt_pm", "app"))
CADENCE = "auto"


def unevenness(m: dict):
    order = CADENCES
    if CADENCE != "auto":
        order = tuple(c for c in CADENCES if c[1] == CADENCE) + tuple(c for c in CADENCES[2:] if c[1] != CADENCE)
    for k, src in order:
        v = m.get(k)
        if isinstance(v, (int, float)):
            return v, src
    return None, "-"


def _reps(wdir: str) -> list:
    return [metrics(r) for r in sorted(glob.glob(os.path.join(wdir, "rep*"))) if os.path.exists(os.path.join(r, "done"))]


def agg(reps: list) -> dict:
    """Median of the reps; spread = (max - min) / median of the frame rate."""
    a: dict = {"reps": len(reps), "failures": sorted({f for r in reps for f in r["failures"]})}
    if not reps:
        return a
    for k in ("fps", "uneven_pm", "age_us_p50", "age_us_p99", "afr_handover_us_p50", "afr_handover_us_p99", "ft_us_p99", "img_ft_us_p99",
              "alt_pm", "img_alt_pm", "screen_alt_pm", "app_alt_pm", "afr_handover_us_p99", "afr_handover_wait_us_avg",
              "afr_handover_copy_us_avg", "afr_xfer_host_us_avg", "afr_own_copyin_us_p50", "afr_xfer_fallbacks"):
        vals = [r[k] for r in reps if isinstance(r.get(k), (int, float))]
        if vals:
            a[k] = statistics.median(vals)
            if k == "fps" and a[k]:
                a["spread"] = (max(vals) - min(vals)) / a[k]
    srcs = [r["uneven_src"] for r in reps if r["uneven_src"] != "-"]
    a["uneven_src"] = srcs[-1] if srcs else "-"
    for k in ("xfer_rung", "afr_transport"):
        vals = [r[k] for r in reps if r.get(k)]
        if vals:
            a[k] = vals[-1]
    return a


def collect(out: str) -> dict:
    """{config: {workload: agg}}"""
    res: dict = {}
    for cdir in sorted(glob.glob(os.path.join(out, "runs", "*"))):
        cfg = os.path.basename(cdir)
        for wdir in sorted(glob.glob(os.path.join(cdir, "*"))):
            if os.path.isdir(wdir):
                res.setdefault(cfg, {})[os.path.basename(wdir)] = agg(_reps(wdir))
    return res


def score(res: dict, max_alt_pm: float = MAX_ALT_PM) -> dict:
    """{config: {"acceptable", "why", "speedup", "age", "fps"}}; speed-up is the mean over workloads of fps / baseline fps."""
    base = res.get("baseline", {})
    out = {}
    for cfg, wls in res.items():
        why, sp, ages = [], [], []
        for wl, a in sorted(wls.items()):
            if not a.get("reps"):
                continue
            why.extend("%s: %s" % (wl, f) for f in a["failures"])
            u = a.get("uneven_pm")
            if cfg not in REFERENCES and isinstance(u, (int, float)) and u >= max_alt_pm:
                why.append("%s: uneven %d pm (%s)" % (wl, u, a.get("uneven_src")))
            b = base.get(wl, {}).get("fps")
            if a.get("fps") and b:
                sp.append(a["fps"] / b)
            if a.get("age_us_p50"):
                ages.append(a["age_us_p50"])
        ran = any(a.get("reps") for a in wls.values())
        out[cfg] = {"acceptable": ran and not why, "why": why, "ran": ran,
                    "speedup": statistics.mean(sp) if sp else None, "age": max(ages) if ages else None}
    return out


def ranking(sc: dict) -> list:
    """Acceptable AFR configurations, best first (the baseline and mirror are references, not candidates)."""
    cand = [(c, s) for c, s in sc.items() if s["acceptable"] and c not in REFERENCES and s["speedup"] is not None]
    if not cand:
        return []
    best = max(s["speedup"] for _, s in cand)
    tied = [(c, s) for c, s in cand if s["speedup"] >= best * (1 - TIE)]
    rest = [(c, s) for c, s in cand if s["speedup"] < best * (1 - TIE)]
    tied.sort(key=lambda cs: (cs[1]["age"] if cs[1]["age"] is not None else 1e18, -cs[1]["speedup"]))
    rest.sort(key=lambda cs: -cs[1]["speedup"])
    return [c for c, _ in tied + rest]


def env_of(cfg: str, out: str) -> dict:
    """A configuration's knobs: from the sweep list, else (the combination) from its env.txt."""
    try:
        return sweep_env(cfg)
    except KeyError:
        p = os.path.join(out, "runs", cfg, "env.txt")
        env = {}
        for ln in _read(p).splitlines():
            if "=" in ln:
                k, v = ln.split("=", 1)
                env[k] = v
        return env


def combo(out: str, max_alt_pm: float = MAX_ALT_PM) -> dict:
    """The winning value of each factor (when it is acceptable and beats the centre "afr"), merged onto the centre."""
    sc = score(collect(out), max_alt_pm)
    centre = sc.get("afr")
    if not centre or not centre["acceptable"] or centre["speedup"] is None:
        return {}
    picks = {}
    for factor in sorted({f for _, f, _ in SWEEP if f != "-"}):
        best = None
        for n, f, k in SWEEP:
            s = sc.get(n)
            if f != factor or not s or not s["acceptable"] or s["speedup"] is None:
                continue
            if s["speedup"] > centre["speedup"] * (1 + TIE) and (best is None or s["speedup"] > best[1]):
                best = (k, s["speedup"])
        if best:
            picks.update(best[0])
    return {**CENTRE, **picks} if picks else {}


def meat3_command(env: dict) -> str:
    words, extra = [], []
    for k, v in env.items():
        if k in ("WDB_ENABLE",):
            continue
        if k in MEAT3_KEYS:
            words.append("%s=%s" % (MEAT3_KEYS[k], v))
        elif k.startswith("WDB_TEST_"):
            continue  # test knobs are not settings (meat3 refuses them in extra=); same_device is its own setting
        else:
            extra.append("%s=%s" % (k, v))
    if env.get("WDB_TEST_SAME_DEVICE") == "1":
        words.append("same_device=true")
    if extra:
        words.append("extra=" + ",".join(extra))
    return "meat3-baconator set " + " ".join(words)


def res_unev(wls: dict):
    vals = [a["uneven_pm"] for a in wls.values() if isinstance(a.get("uneven_pm"), (int, float))]
    return max(vals) if vals else None


def _f(v, fmt="%.1f"):
    return fmt % v if isinstance(v, (int, float)) else "-"


def report(out: str, max_alt_pm: float = MAX_ALT_PM) -> str:
    res = collect(out)
    sc = score(res, max_alt_pm)
    meta = {}
    for ln in _read(os.path.join(out, "meta.txt")).splitlines():
        if "=" in ln:
            k, v = ln.split("=", 1)
            meta[k] = v
    mode = meta.get("pair_mode", "unknown")
    order = [n for n, _, _ in SWEEP] + sorted(c for c in res if c not in {n for n, _, _ in SWEEP})
    wls = sorted({wl for c in res.values() for wl in c}, key=lambda w: (re.sub(r"\d+$", "", w), int(re.search(r"(\d*)$", w).group(1) or 0)))
    L = ["# WDB tuning report", ""]
    L.append("Pair: **%s** (%s). GPUs: %s. Resolution: %s. Budget: %s s, used %s s. Layer: %s." % (
        mode, meta.get("pair_label", "-"), meta.get("gpus", "-"), meta.get("resolution", "-"), meta.get("budget_s", "-"),
        meta.get("used_s", "-"), meta.get("layer", "-")))
    L.append("")
    L.append("Cadence judged on: %s (%s)." % (CADENCE, "the closest to the screen the layer reports" if CADENCE == "auto" else "chosen with --cadence"))
    L.append("")
    if mode == "rehearsal":
        L += ["> **WARNING: same-device rehearsal (one card plays both devices).** The speed-up figures mean NOTHING here: both",
              "> \"devices\" share one GPU. This run proves the harness and the knobs work; rerun on two cards for the real numbers.", ""]
    elif mode == "mismatched":
        L += ["> **WARNING: mismatched pair (chaos mode).** Only cadence and correctness mean anything: the two GPUs differ in speed,",
              "> so the frame rate and the speed-up say nothing about two matched cards.", ""]
    rk = ranking(sc)
    L.append("## Recommendation")
    L.append("")
    if rk:
        best = rk[0]
        env = env_of(best, out)
        if mode == "rehearsal":
            env = {**env, "WDB_TEST_SAME_DEVICE": "1", "WDB_TEST_B_EXEC": "full"}
        line = " ".join("%s=%s" % kv_ for kv_ in env.items())
        L += ["Recommended configuration: **%s** (speed-up %s x, frame age p50 %s us)." % (
            best, _f(sc[best]["speedup"], "%.2f"), _f(sc[best]["age"], "%.0f")), "",
              "Environment line (Steam launch options: put `%command%` after it):", "", "```", line, "```", "",
              "meat3 (sets it for every listed game, from the next game start):", "", "```", meat3_command(env), "```", "",
              "(meat3 takes in `extra=` only the knobs on its allowlist; if it refuses one, use the environment line instead.)", ""]
    else:
        L += ["No AFR configuration was acceptable: keep AFR off (meat3-baconator set mode=mirror, or session off) and see the warnings.", ""]
        clean = [(res_unev(res[c]), c) for c, s in sc.items() if c not in REFERENCES and s["ran"]
                 and not any("uneven" not in w for w in s["why"]) and res_unev(res[c]) is not None]
        if clean:
            u, c = min(clean)
            L += ["Closest: **%s** (nothing failed; worst cadence unevenness %d per mille, the threshold is %d)." % (c, u, max_alt_pm), ""]
    L.append("## Table")
    L.append("")
    L.append("Median of the reps; fps = frames per second of the application; x = speed-up against the baseline on that workload; "
             "uneven = cadence unevenness in per mille (source in brackets: screen, image, release, app); age = frame age p50 "
             "(AFR_LAT, us); handover = handover p50 (us); spread = (max - min) / median of the fps.")
    L.append("")
    L.append("| config | ok | mean x | " + " | ".join("%s fps / x / uneven / age / spread" % w for w in wls) + " | why not |")
    L.append("|---|---|---|" + "---|" * len(wls) + "---|")
    for c in order:
        if c not in res:
            continue
        s = sc[c]
        cells = []
        for w in wls:
            a = res[c].get(w, {})
            b = res.get("baseline", {}).get(w, {}).get("fps")
            x = a["fps"] / b if a.get("fps") and b else None
            cells.append("%s / %s / %s%s / %s / %s" % (_f(a.get("fps")), _f(x, "%.2f"), _f(a.get("uneven_pm"), "%.0f"),
                                                     " (%s)" % a.get("uneven_src") if a.get("uneven_pm") is not None else "",
                                                     _f(a.get("age_us_p50"), "%.0f"), _f(a.get("spread"), "%.2f")) if a.get("reps") else "-")
        ok = "ref" if c in REFERENCES and s["acceptable"] else "yes" if s["acceptable"] else ("-" if not s["ran"] else "no")
        L.append("| %s | %s | %s | %s | %s |" % (c, ok, _f(s["speedup"], "%.2f"), " | ".join(cells), "; ".join(s["why"])[:300] or ""))
    L.append("")
    L.append("## Details")
    L.append("")
    L.append("Per run (median of the reps): release cadence alt_pm and image cadence img_alt_pm (per mille), on-screen alt_pm when "
             "the layer prints AFR_SCREEN, the frame-time p99 (us, release / image), frame age p50 / p99 (us), handover p50 / p99 (us), "
             "the transfer rung; legs (us): handover wait / copy / transport host side / present copy-in p50; fallbacks: transport "
             "fallbacks (AFR_STATS xfer_fallbacks).")
    L.append("")
    L.append("| config | workload | reps | alt_pm | img_alt_pm | screen alt_pm | ft p99 | img ft p99 | age p50 / p99 | handover p50 / p99 "
             "| rung | legs | fallbacks |")
    L.append("|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for c in order:
        for w in wls:
            a = res.get(c, {}).get(w)
            if not a or not a.get("reps"):
                continue
            L.append("| %s | %s | %d | %s | %s | %s | %s | %s | %s / %s | %s / %s | %s | %s | %s |" % (
                c, w, a["reps"], _f(a.get("alt_pm"), "%.0f"), _f(a.get("img_alt_pm"), "%.0f"), _f(a.get("screen_alt_pm"), "%.0f"),
                _f(a.get("ft_us_p99"), "%.0f"), _f(a.get("img_ft_us_p99"), "%.0f"), _f(a.get("age_us_p50"), "%.0f"),
                _f(a.get("age_us_p99"), "%.0f"), _f(a.get("afr_handover_us_p50"), "%.0f"), _f(a.get("afr_handover_us_p99"), "%.0f"),
                a.get("xfer_rung") or a.get("afr_transport") or "-",
                " / ".join(_f(a.get(k), "%.0f") for k in ("afr_handover_wait_us_avg", "afr_handover_copy_us_avg", "afr_xfer_host_us_avg",
                                                          "afr_own_copyin_us_p50")),
                _f(a.get("afr_xfer_fallbacks"), "%.0f")))
    L.append("")
    L.append("## Rule")
    L.append("")
    L.append("ACCEPTABLE = nothing failed (wdb_smoke passed, no AFR_OFF, no MIRROR_FALLBACK, B healthy, no handover failure) and "
             "cadence unevenness under %d per mille on every workload. Among acceptable AFR configurations the highest mean "
             "speed-up wins; within %d%% of the best, the lower frame age wins. The combination row (`combo`) merges each factor's "
             "winner when it beat the plain `afr` row by more than %d%%." % (max_alt_pm, TIE * 100, TIE * 100))
    L.append("")
    L.append("## Not measured")
    L.append("")
    nm = [ln for ln in _read(os.path.join(out, "skipped.txt")).splitlines() if ln.strip()]
    for n, _f2, _k in SWEEP:
        if n not in res and not any(ln.startswith(n + ":") for ln in nm):
            nm.append("%s: not run (budget or interrupted)" % n)
    L += ["- " + ln for ln in nm] or ["- nothing"]
    L.append("- input latency, compositor and scan-out (AFR_LAT excludes them); real games (the workloads are wdb_smoke scenarios)")
    if not any("screen_alt_pm" in str(a) for c in res.values() for a in c.values()):
        L.append("- on-screen cadence: this layer prints no AFR_SCREEN line (the image / release cadence stands in)")
    L.append("")
    L.append("## Warnings")
    L.append("")
    warn = [ln for ln in _read(os.path.join(out, "warnings.txt")).splitlines() if ln.strip()]
    for c, wl in res.items():
        for w, a in wl.items():
            if a.get("spread") is not None and a["spread"] > MAX_SPREAD:
                warn.append("%s / %s: fps spread %.0f%% after %d reps (noisy)" % (c, w, a["spread"] * 100, a["reps"]))
    L += ["- " + w for w in warn] or ["- none"]
    L.append("")
    txt = "\n".join(L)
    with open(os.path.join(out, "TUNE.md"), "w", encoding="utf-8") as f:
        f.write(txt)
    return txt


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("cmd", choices=["knobs", "metrics", "spread", "combo", "report", "configs", "env"])
    ap.add_argument("path", nargs="?", default=".")
    ap.add_argument("--max-alt-pm", type=float, default=MAX_ALT_PM)
    ap.add_argument("--max-spread", type=float, default=MAX_SPREAD)
    ap.add_argument("--cadence", choices=["auto", "screen", "image", "release"], default="auto")
    a = ap.parse_args(argv)
    global CADENCE
    CADENCE = a.cadence
    if a.cmd == "knobs":
        print("\n".join(knobs_in(a.path)))
    elif a.cmd == "configs":
        for n, f, k in SWEEP:
            print(n, f, " ".join("%s=%s" % x for x in sweep_env(n).items()))
    elif a.cmd == "env":
        print(" ".join("%s=%s" % x for x in sweep_env(a.path).items()))
    elif a.cmd == "metrics":
        print(json.dumps(metrics(a.path), sort_keys=True))
    elif a.cmd == "spread":
        ag = agg(_reps(a.path))
        if not ag.get("reps"):
            return 1
        return 1 if ag.get("spread", 0) > a.max_spread else 0
    elif a.cmd == "combo":
        print(" ".join("%s=%s" % x for x in combo(a.path, a.max_alt_pm).items()))
    elif a.cmd == "report":
        txt = report(a.path, a.max_alt_pm)
        head = txt.split("## Details")[0]  # the headline: the recommendation and the main table
        print("\n".join(ln for ln in head.splitlines() if ln.startswith(("|", "Recommended", "Closest", "No AFR"))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
