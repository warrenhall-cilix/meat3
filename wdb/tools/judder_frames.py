#!/usr/bin/env python3
"""judder_frames.py <wdb.log> [first last]: the per-frame judder of a DEBUG run (ruling 59; docs/AFR.md 19.5).

Reads the layer's AFR_SCREEN_FRAME lines (WDB_AFR_SCREEN=1 WDB_LOG_LEVEL=debug) and prints, for each of the three candidate start
times (start = the previous present's return to the application, acq = the frame's first acquire return, kick = its first submit),
the animation error |(screen step) - (start step)| p50/p95/p99 in us, the start-to-screen latency p50 per device and the start
alternation per mille; then a time line of frames first..last (default 100..115) relative to the first one's start.
Python 3 standard library only; reads text, executes nothing.
"""
import re
import sys

KV = re.compile(r"(\w+)=(\S*)")
STARTS = (("start", "t_start_us"), ("acq", "t_acq_us"), ("kick", "t_kick_us"))


def frames(text):
    """The AFR_SCREEN_FRAME records of the log (dicts of ints, owner as 'a'/'b'), in the order written (release order)."""
    out = []
    for ln in text.splitlines():
        i = ln.find("AFR_SCREEN_FRAME ")
        if i < 0:
            continue
        f = dict(KV.findall(ln[i:]))
        try:
            r = {k: int(v) for k, v in f.items() if k not in ("dev", "owner")}
        except ValueError:
            continue
        r["owner"] = f.get("owner", "a")
        out.append(r)
    return out


def pct(vals, p):
    """Nearest-rank percentile (rank ceil(n p / 100)); None when empty."""
    if not vals:
        return None
    v = sorted(vals)
    k = max(1, -(-len(v) * p // 100))
    return v[k - 1]


def stats(fr, key):
    """Animation error, latency per device and start alternation with `key` as the start time (consecutive ids only)."""
    err, lat, ds = [], {"a": [], "b": []}, []
    prev = None
    for r in fr:
        s, t = r.get(key, 0), r.get("t_screen_us", 0)
        if s and t >= s:
            lat[r["owner"]].append(t - s)
        if prev and r.get("id") == prev.get("id", -2) + 1 and s and prev.get(key) and s >= prev[key]:
            err.append(abs((t - prev["t_screen_us"]) - (s - prev[key])))
            ds.append(s - prev[key])
        else:
            ds.append(None)
        prev = r
    num = den = 0
    for a, b in zip(ds, ds[1:]):
        if a is not None and b is not None:
            num += abs(b - a)
            den += b
    return {"n": len(err), "anim_p50": pct(err, 50), "anim_p95": pct(err, 95), "anim_p99": pct(err, 99),
            "lat_a_p50": pct(lat["a"], 50), "lat_b_p50": pct(lat["b"], 50), "start_alt_pm": (1000 * num // den) if den else None}


def render(text, first=100, last=115):
    fr = frames(text)
    out = ["frames: %d" % len(fr), "", "| start = | frames | anim p50/p95/p99 us | lat A / B p50 us | start alt pm |", "|---|---|---|---|---|"]
    for name, key in STARTS:
        s = stats(fr, key)
        f = lambda v: "-" if v is None else str(v)
        out.append("| %s | %d | %s/%s/%s | %s / %s | %s |" % (name, s["n"], f(s["anim_p50"]), f(s["anim_p95"]), f(s["anim_p99"]),
                                                             f(s["lat_a_p50"]), f(s["lat_b_p50"]), f(s["start_alt_pm"])))
    sel = [r for r in fr if first <= r.get("frame", -1) <= last]
    if sel:
        t0 = sel[0].get("t_start_us") or sel[0].get("t_acq_us") or 0
        out += ["", "time line (us from frame %d's start): frame owner start acq kick release screen lat" % sel[0]["frame"]]
        for r in sel:
            rel = lambda k: str(r[k] - t0) if r.get(k) else "-"
            out.append("%d %s %s %s %s %s %s %s" % (r["frame"], r["owner"], rel("t_start_us"), rel("t_acq_us"), rel("t_kick_us"),
                                                    rel("t_release_us"), rel("t_screen_us"), r.get("lat_us", -1)))
    return "\n".join(out) + "\n"


def main(argv):
    if len(argv) not in (2, 4):
        print("usage: judder_frames.py <wdb.log> [first last]", file=sys.stderr)
        return 2
    with open(argv[1], encoding="utf-8", errors="replace") as f:
        text = f.read()
    a, b = (int(argv[2]), int(argv[3])) if len(argv) == 4 else (100, 115)
    sys.stdout.write(render(text, a, b))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
