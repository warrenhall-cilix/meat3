#!/usr/bin/env python3
"""Summarise WDB recon logs (WDB_MODE=recon) as Markdown.

Usage: log2summary.py [-o OUT.md] LOG_OR_DIR [LOG_OR_DIR ...]
A directory is searched (recursively) for layer-*.log. Format: docs/RECON_LOG_FORMAT.md.
Stdlib only; runs on the analyst's machine, not the target.
"""
import argparse
import collections
import glob
import os
import re
import statistics
import sys

# The thread name is matched non-greedily up to a known level word, so names that contain spaces still parse.
LINE_RE = re.compile(r"^(\d+) T(\d+)/(.*?) (INFO|WARN|WARNING|ERROR|DEBUG|TRACE|FATAL) ([A-Z][A-Z0-9_]*)(?: (.*))?$")
# Layer housekeeping lines that may appear without the usual prefix.
META_RE = re.compile(r"^(LOG_TRUNCATED|LOG_DROPPED)(?: (.*))?$")
BAD_SAMPLES = 5
KV_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)=("[^"]*"|\S*)')
SEM_RE = re.compile(r"^(S\d+):(b|t|\?)(?:@(\d+))?(?:/(0x[0-9a-fA-F]+))?$")


class Rec:
    __slots__ = ("ns", "tid", "thread", "level", "tag", "kv", "raw")

    def __init__(self, ns, tid, thread, level, tag, kv, raw):
        self.ns, self.tid, self.thread, self.level, self.tag, self.kv, self.raw = ns, tid, thread, level, tag, kv, raw

    def get(self, key, default=""):
        return self.kv.get(key, default)

    def int(self, key, default=0):
        v = self.kv.get(key)
        try:
            return int(v, 0) if v is not None else default
        except ValueError:
            return default


def parse_line(line):
    m = LINE_RE.match(line.rstrip("\n"))
    if not m:
        return None
    ns, tid, thread, level, tag, rest = m.groups()
    kv = {}
    for k, v in KV_RE.findall(rest or ""):
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = v[1:-1]
        kv[k] = v
    return Rec(int(ns), "T" + tid, thread, level, tag, kv, rest or "")


def parse_log(lines, bad_samples=None):
    """-> (records, unparsable count). The first BAD_SAMPLES unparsable lines are appended to bad_samples."""
    recs, bad = [], 0
    for ln in lines:
        if not ln.strip():
            continue
        r = parse_line(ln)
        if r is None:
            m = META_RE.match(ln.strip())
            if m:
                r = Rec(recs[-1].ns if recs else 0, "T0", "-", "WARN", m.group(1), {}, m.group(2) or "")
                for k, v in KV_RE.findall(r.raw):
                    r.kv[k] = v.strip('"')
        if r is None:
            bad += 1
            if bad_samples is not None and len(bad_samples) < BAD_SAMPLES:
                bad_samples.append(ln.rstrip("\n")[:200])
        else:
            recs.append(r)
    return recs, bad


def dropped_count(r):
    """LOG_DROPPED n: either `n=<count>` or a bare leading number."""
    if "n" in r.kv:
        return r.int("n")
    first = r.raw.split(" ", 1)[0] if r.raw else ""
    try:
        return int(first, 0)
    except ValueError:
        return 0


def split_list(v):
    """Comma list -> items; '-' is empty; a trailing '+N' (more items) is returned separately."""
    if v in ("", "-"):
        return [], 0
    items, more = [], 0
    for it in v.split(","):
        if it.startswith("+") and it[1:].isdigit():
            more = int(it[1:])
        elif it:
            items.append(it)
    return items, more


def parse_sem(tok):
    m = SEM_RE.match(tok)
    if not m:
        return None
    name, kind, val, stage = m.groups()
    return name, kind, (int(val) if val is not None else None), stage


def pct(vals, p):
    if not vals:
        return 0
    s = sorted(vals)
    return s[min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1))))]


def stats_row(vals):
    if not vals:
        return "n=0"
    return "n=%d min=%s p50=%s p95=%s max=%s" % (len(vals), min(vals), pct(vals, 50), pct(vals, 95), max(vals))


def table(headers, rows):
    out = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(c).replace("|", "\\|") for c in r) + " |")
    return "\n".join(out)


class Summary:
    """All derived data of one log."""

    def __init__(self, recs):
        self.recs = recs
        self.by_tag = collections.defaultdict(list)
        for r in recs:
            self.by_tag[r.tag].append(r)
        self.threads = collections.OrderedDict()  # tid -> {name, tags Counter}
        for r in recs:
            t = self.threads.setdefault(r.tid, {"name": r.thread, "tags": collections.Counter()})
            t["tags"][r.tag] += 1
        self._submits()
        self._semgraph()

    # -- submits ----------------------------------------------------------------------------------
    def _submits(self):
        self.submits = {}  # seq -> dict
        self.batches = collections.defaultdict(list)
        for r in self.by_tag.get("SUBMIT", []):
            self.submits[r.get("seq")] = {"q": r.get("q"), "frame": r.int("frame"), "tid": r.tid, "ns": r.ns,
                                          "api": r.get("api"), "rec": r}
        for r in self.by_tag.get("BATCH", []):
            self.batches[r.get("seq")].append(r)
        self.image_reason = {}
        for r in self.by_tag.get("IMAGE_CREATE", []):
            self.image_reason[r.get("name")] = r.get("reason")
        # CMDBUF summaries keyed by (cb, rec).
        self.cmdbuf = {}
        for r in self.by_tag.get("CMDBUF", []):
            self.cmdbuf[(r.get("cb"), r.get("rec"))] = r
        # Per-queue per-frame stats: FRAME_CMDBUFS when present, else counted from SUBMIT.
        self.have_frame_agg = bool(self.by_tag.get("FRAME_CMDBUFS"))
        self.qframes = collections.defaultdict(dict)  # q -> frame -> dict(submits, cmdbufs, draws, ...)
        if self.have_frame_agg:
            for r in self.by_tag["FRAME_CMDBUFS"]:
                self.qframes[r.get("q")][r.int("frame")] = {
                    "submits": r.int("submits"), "cmdbufs": r.int("cmdbufs"), "draws": r.int("draws"),
                    "dispatches": r.int("dispatches"), "copies": r.int("copies"), "blits": r.int("blits"),
                    "barriers": r.int("barriers")}
        else:
            for seq, s in self.submits.items():
                f = self.qframes[s["q"]].setdefault(s["frame"], {"submits": 0, "cmdbufs": 0})
                f["submits"] += 1
                f["cmdbufs"] += sum(b.int("cbs") for b in self.batches.get(seq, []))

    def target_kinds(self, batch):
        """Split a BATCH's targets into swapchain images and swapchain-sized images."""
        sc, sized = [], []
        items, _ = split_list(batch.get("targets", "-"))
        for it in items:
            name, _, kinds = it.partition(":")
            if name.startswith("SC") and "." in name:
                sc.append(it)
            elif self.image_reason.get(name) == "swapchain_extent":
                sized.append(it)
        return sc, sized

    # -- semaphore graph --------------------------------------------------------------------------
    def _semgraph(self):
        last = {}  # sem -> source label
        self.edges = collections.OrderedDict()  # (src, dst) -> info
        events = []
        for r in self.recs:
            if r.tag == "ACQUIRE":
                tok = parse_sem(r.get("sem", "-"))
                if tok:
                    last[tok[0]] = ("ACQUIRE " + r.get("sc"), r.tid, None)
            elif r.tag == "BATCH":
                s = self.submits.get(r.get("seq"))
                q = s["q"] if s else "?"
                dst = "submit " + q
                self._consume(last, r.get("waits", "-"), dst, r.tid)
                items, _ = split_list(r.get("signals", "-"))
                for it in items:
                    tok = parse_sem(it)
                    if tok:
                        last[tok[0]] = ("submit " + q, r.tid, tok[2])
            elif r.tag == "PRESENT":
                self._consume(last, r.get("waits", "-"), "PRESENT " + r.get("q"), r.tid)
            elif r.tag == "SEM_SIGNAL":
                tok = parse_sem(r.get("sem", ""))
                if tok:
                    last[tok[0]] = ("host", r.tid, tok[2])

    def _consume(self, last, waits, dst, tid):
        items, _ = split_list(waits)
        for it in items:
            tok = parse_sem(it)
            if not tok:
                continue
            name, kind, val, _stage = tok
            src = last.get(name, ("unknown (signal not seen)", None, None))[0]
            e = self.edges.setdefault((src, dst), {"count": 0, "sems": collections.OrderedDict(), "kind": set(),
                                                   "values": [], "tids": set()})
            e["count"] += 1
            e["sems"][name] = True
            e["kind"].add(kind)
            e["tids"].add(tid)
            if val is not None:
                e["values"].append(val)


def thread_role(tags):
    roles = []
    if tags.get("PRESENT"):
        roles.append("present")
    if tags.get("ACQUIRE"):
        roles.append("acquire")
    if tags.get("SUBMIT"):
        roles.append("submit")
    if tags.get("CMDBUF") and not tags.get("SUBMIT"):
        roles.append("records command buffers")
    return ", ".join(roles) if roles else "-"


def add_integrity(add, S, bad, bad_samples):
    """Log completeness: truncation, dropped lines, unparsable lines, per-submit lines ending early."""
    notes = []
    for r in S.by_tag.get("LOG_TRUNCATED", [])[:1]:
        notes.append("**LOG_TRUNCATED**: the layer hit its size cap (WDB_LOG_MAX_MB); later activity is missing. `%s`" % r.raw)
    dropped = sum(dropped_count(r) for r in S.by_tag.get("LOG_DROPPED", []))
    if S.by_tag.get("LOG_DROPPED"):
        notes.append("**LOG_DROPPED**: %d lines were dropped by the layer." % dropped)
    sub_frames = [s["frame"] for s in S.submits.values()]
    agg_frames = [f for q in S.qframes.values() for f in q] if S.have_frame_agg else []
    if S.have_frame_agg and sub_frames and agg_frames and max(agg_frames) > max(sub_frames):
        notes.append("Per-submit SUBMIT/BATCH lines stop after frame %d (WDB_RECON_SUBMIT_FRAMES); frames up to %d are "
                     "covered by FRAME_CMDBUFS aggregates only. Per-frame stats use FRAME_CMDBUFS; the thread, queue "
                     "and swapchain-writer tables count only the logged SUBMIT lines." % (max(sub_frames), max(agg_frames)))
    elif S.have_frame_agg and not sub_frames and agg_frames:
        notes.append("No SUBMIT lines at all; per-frame stats come from FRAME_CMDBUFS.")
    if bad:
        notes.append("**%d unparsable line(s)**, first %d:" % (bad, len(bad_samples)))
    if not notes:
        return
    add("### Log integrity")
    for n in notes:
        add("- " + n)
    for ln in bad_samples:
        add("  - `%s`" % ln)
    add("")


MIRROR_TAGS = ("MIRROR_TOPOLOGY", "MIRROR_ICD", "MIRROR_DIRTY", "MIRROR_BUDGET", "MIRROR_STATS", "MIRROR_DROPS", "MIRROR_B_DEGRADED", "MIRROR_B_LOST",
               "MIRROR_B_ABANDONED", "MIRROR_B_DEFERRED_RELEASED", "MIRROR_B_CALL_AFTER_DEGRADE",
               "MIRROR_ASSERT", "MIRROR_LEAK", "MIRROR_UPLOAD_GPU_WRITE", "MIRROR_SHADOW_GPU_WRITE_TOTAL", "MIRROR_SHADOW_STORAGE_BIND",
               "MIRROR_SHADOW_UAV_BIND", "MIRROR_REFLECT", "MIRROR_GPU_WRITE_DETECTOR", "MIRROR_PNEXT_STRIPPED",
               "VERIFY_OK", "VERIFY_MISMATCH", "VERIFY_SKIP", "VERIFY_TEST_B_CORRUPT", "MIRROR_SPARSE")
# MIRROR_STATS keys shown in the table: (key, label). Counters are cumulative, so "final" is the last line; "max" is the largest over all lines.
STATS_KEYS = (("a_submits", "A submits"), ("b_submits", "B submits"), ("drops_total", "drops"),
              ("drops_unexpected", "drops unexpected (not presentation, not after a degrade)"),
              ("drops_after_degrade", "drops: B not active after its degrade (expected)"), ("drop_present_image", "drops: presentation image (by design)"),
              ("drop_present_scope", "drops: inside a presentation render scope (by design)"), ("pnext_stripped", "pNext stripped"),
              ("arena_hwm", "arena high-water (bytes)"), ("b_lag_p50_us", "B lag p50 (us)"), ("b_lag_p99_us", "B lag p99 (us)"),
              ("b_lag_max_us", "B lag max (us)"), ("degrade_events", "degrade events"), ("b_failures", "B failures"),
              ("deferred_destroys", "B destroys deferred (B out of use)"), ("deferred_released", "deferred destroys run (B idle)"),
              ("b_calls_after_degrade", "B calls after degrade (expect 0)"),
              ("dirty_pages_per_submit", "dirty pages / submit"), ("dirty_bytes_per_submit", "diff bytes / submit"),
              ("dirty_pages_total", "dirty pages total"), ("dirty_bytes_total", "diff bytes total"), ("budget_pct", "budget %"),
              ("shadow_gpu_writes", "shadow GPU writes"), ("shadow_storage_binds_ro", "storage binds read-only"),
              ("shadow_storage_binds_rw", "storage binds written"), ("shadow_storage_binds_unknown", "storage binds unknown"),
              ("shadow_uav_binds", "possible GPU writes (UAV binds)"), ("shadow_storage_rw_transitions", "storage rw transitions at bind"),
              ("verify_ok", "verify ok (pages)"), ("verify_twin_bytes", "verify twin bytes"),
              ("verify_mismatch", "verify mismatches"), ("verify_skipped", "verify skipped"),
              ("vsync_present_rewrites", "vsync: per-present mode switches overridden (WDB_VSYNC)"),
              # ruling 61 (appended): what the application bound, on A and on B, and why B did not
              ("sparse_bind_calls", "sparse: vkQueueBindSparse calls"), ("sparse_binds_a", "sparse: binds on A"),
              ("sparse_binds_b", "sparse: binds on B"), ("sparse_skipped_record_only", "sparse: binds skipped on B (record-only B)"),
              ("sparse_refused_shared_memory", "sparse: refused for B, shared memory (expect 0)"),
              ("sparse_missing_on_b", "sparse: no B half (expect 0)"), ("sparse_b_failures", "sparse: B failures (expect 0)"),
              ("sparse_reqs_differ", "sparse: B's requirements differ (expect 0)"))


def num(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def fmt_num(x):
    return "%d" % x if x == int(x) else "%.1f" % x


def add_mirror(add, S):
    """The '### Mirror' section: topology, ICD, dirty backend, budget, MIRROR_STATS (final and max), B failures, verify results, leaks."""
    if not any(S.by_tag.get(t) for t in MIRROR_TAGS):
        return
    add("### Mirror")
    # Which card is A and by which rule (ruling 53: connected_display, then boot_vga, then the lowest address; connectors=)
    for r in S.by_tag.get("MIRROR_GPU_SELECT", [])[:1]:
        add("- Device A: how=%s bdf=%s type=%s candidates=%s connectors=%s%s" % (
            r.get("how") or "-", r.get("bdf") or "-", r.get("type") or "-", r.get("candidates") or "-", r.get("connectors") or "-",
            " (WARN: several discrete GPUs, no WDB_GPU_A)" if r.level == "WARN" else ""))
    for r in S.by_tag.get("MIRROR_MEM_INIT", [])[:1]:  # ruling 48: two devices never take dmabuf (basis dmabuf_serialises)
        add("- Host rung ceiling: %s (basis %s)" % (r.get("host_rung_ceiling") or "-", r.get("host_rung_basis") or "-"))
    # Ruling 61: whether sparse (Direct3D 12 tiled resources, feature level 12_0) is shown to the application, and why.
    for r in [x for x in S.by_tag.get("MIRROR_SPARSE", []) if x.level != "DEBUG"][:1]:
        add("- Sparse: shown=%s reason=%s knob=%s same_physical=%s detail=%s%s" % (
            r.get("shown") or "-", r.get("reason") or "-", r.get("knob") or "-", r.get("same_physical") or "-", r.get("detail") or "-",
            " (hidden: a Direct3D 12 game through vkd3d-proton cannot create its device at feature level 12_0)" if r.get("shown") == "0" else ""))
    for r in S.by_tag.get("MIRROR_TOPOLOGY", [])[:1]:
        add("- Topology: `%s` b_exec=%s (forced: %s) host_rung=%s bda_replay_b=%s vm_isolated=%s app_bda=%s" % (
            r.get("topology"), r.get("b_exec"), r.get("b_exec_forced"), r.get("host_rung"), r.get("bda_replay_b"), r.get("vm_isolated"),
            r.get("app_bda")))
    for r in S.by_tag.get("MIRROR_ICD_DIAG", []):
        if r.get("name") == "bda_replay_x":  # ruling 42's cross-driver probe (WDB_TEST_XREPLAY=probe), one line per process
            add("- Cross-driver replay probe (bda_replay_x): result=%s vk=%s a_addr=%s b_addr=%s b_plain_addr=%s a_driver=%s b_driver=%s%s" % (
                r.get("result") or "-", r.get("vk") or "-", r.get("a_addr") or "-", r.get("b_addr") or "-", r.get("b_plain_addr") or "-",
                r.get("a_driver") or "-", r.get("b_driver") or "-", "; " + r.get("note") if r.get("note") else ""))
    for r in S.by_tag.get("MIRROR_ICD", [])[:1]:
        add("- ICD for B: `%s` selected=%s b_bdf=%s match=%s" % (r.get("path"), r.get("selected"), r.get("b_bdf"), r.get("match")))
    dirty = [r for r in S.by_tag.get("MIRROR_DIRTY", []) if r.get("backend")]
    for r in dirty[:1]:
        add("- Dirty backend: **%s** (requested %s, as_requested=%s, flavour=%s, kernel %s)" % (
            r.get("backend"), r.get("requested"), r.get("as_requested"), r.get("flavour"), r.get("kernel")))
        if r.get("as_requested") == "0":
            add("  - the requested backend was not used: tried `%s`" % r.get("tried"))
    for r in S.by_tag.get("MIRROR_DIRTY", []):
        if r.level in ("WARN", "ERROR"):
            add("- %s `%s`" % (r.level, r.raw[:200]))
    budget = S.by_tag.get("MIRROR_BUDGET", [])
    if budget:
        r = budget[-1]
        add("- Budget (last of %d): src=%s pct=%s same_device=%s hide_rebar=%s rebar_types_hidden=%s heaps=%s" % (
            len(budget), r.get("src"), r.get("pct"), r.get("same_device"), r.get("hide_rebar"), r.get("rebar_types_hidden"), r.get("heaps")))
    # MIRROR_MEM (the last line): the pre-mortem fields by memory class, then (appended by w3-kitrun-fixes) the rung the upload
    # allocations really got. '-' for a field an older layer does not write.
    mem = [r for r in S.by_tag.get("MIRROR_MEM", []) if "shadow_allocs" in r.kv]
    if mem:
        r = mem[-1]
        add("- MIRROR_MEM (last, why=%s): host_rung_used=%s dmabuf_allocs=%s hostptr_allocs=%s shared=%s shadow=%s rung_fallbacks=%s; "
            "rebar shared/shadowed/fallbacks/other %s/%s/%s/%s; host %s/%s/%s/%s; shadows created %s (%s MiB, high water %s MiB)" % tuple(
                r.get(k) or "-" for k in ("why", "host_rung_used", "dmabuf_allocs", "hostptr_allocs", "shared_allocs", "shadow_allocs",
                                          "rung_fallbacks", "rebar_shared", "rebar_shadowed", "rebar_fallbacks", "rebar_other", "host_shared",
                                          "host_shadowed", "host_fallbacks", "host_other", "shadows_created", "shadow_created_mib",
                                          "shadow_mib_hwm")))
    stats = S.by_tag.get("MIRROR_STATS", [])
    if stats:
        last = stats[-1]
        add("- MIRROR_STATS: %d lines; b_state=%s b_exec=%s live=%s (last why=%s)" % (len(stats), last.get("b_state"), last.get("b_exec"),
                                                                                     last.get("live") or "-", last.get("why")))
        if "upload_shadow_allocs" in last.kv:  # ruling 48 (c), appended: upload allocations by what they got
            add("- Upload memory (process): dma-buf %s (%s MiB), host pointer %s (%s MiB, relaxed %s), shadowed %s (%s MiB)" % tuple(
                last.get(k) or "-" for k in ("upload_dmabuf_allocs", "upload_dmabuf_mib", "upload_hostptr_allocs", "upload_hostptr_mib",
                                             "upload_hostptr_relaxed", "upload_shadow_allocs", "upload_shadow_mib")))
        rows = []
        for key, label in STATS_KEYS:
            vals = [num(r.kv.get(key)) for r in stats if num(r.kv.get(key)) is not None]
            if vals:
                rows.append((label, fmt_num(num(last.kv.get(key)) if num(last.kv.get(key)) is not None else vals[-1]), fmt_num(max(vals))))
        # drop_present_* are a subset of the reasons (mirror mode: B has no swapchain), shown in the table, not as reasons
        drops = sorted((k, v) for k, v in last.kv.items() if k.startswith("drop_") and not k.startswith("drop_present_") and num(v))
        add("")
        add(table(["counter", "final", "max"], rows))
        if drops:
            add("")
            add("Drops by reason (final): " + ", ".join("%s=%s" % (k[5:], v) for k, v in drops))
        add("")
    dl = S.by_tag.get("MIRROR_DROPS", [])
    if dl:
        r = dl[-1]
        pairs = re.findall(r"(?:^|\s)(\w+:\w+)=(\d+)", r.raw)  # <command>:<reason>=<n> (KV_RE keys have no ':')
        # present_pairs=<command>:<reason>:<n>,...: how many of a pair's drops are presentation drops (by design in mirror mode)
        present = {}
        for item in (r.get("present_pairs") or "-").split(","):
            parts = item.split(":")
            if len(parts) == 3 and num(parts[2]) is not None:
                present[parts[0] + ":" + parts[1]] = parts[2]
        def mark(k, v):
            p = present.get(k)
            if p is None:
                return "%s=%s" % (k, v)
            return "%s=%s (%s)" % (k, v, "presentation" if p == v else "%s presentation" % p)
        add("- Drops by command (last MIRROR_DROPS, why=%s, total=%s%s): %s" % (
            r.get("why"), r.get("total"), ", %s more pairs not listed" % r.get("more") if num(r.get("more")) else "",
            ", ".join(mark(k, v) for k, v in pairs) or "-"))
    for tag, label in (("MIRROR_B_DEGRADED", "B degraded"), ("MIRROR_B_LOST", "B lost")):
        for r in S.by_tag.get(tag, []):
            add("- **%s**: reason=%s what=%s object=%s vk=%s b_lag_ms=%s" % (label, r.get("reason"), r.get("what"), r.get("object"), r.get("vk"),
                                                                           r.get("b_lag_ms")))
    for r in S.by_tag.get("MIRROR_B_ABANDONED", []) + S.by_tag.get("MIRROR_B_TEARDOWN", []) + S.by_tag.get("MIRROR_B_DEFERRED_RELEASED", []):
        add("- %s `%s`" % (r.tag, r.raw[:160]))
    oks = S.by_tag.get("VERIFY_OK", [])
    mism = S.by_tag.get("VERIFY_MISMATCH", [])
    if oks or mism or S.by_tag.get("VERIFY_SKIP") or S.by_tag.get("VERIFY_TEST_B_CORRUPT"):
        total_n = sum(r.int("n") for r in oks)
        lastok = oks[-1] if oks else None
        add("- Verify: %d VERIFY_OK lines (n=%d)%s, **%d VERIFY_MISMATCH**" % (
            len(oks), total_n, "; total_pages=%s twin_bytes=%s redirects=%s" % (lastok.get("total_pages"), lastok.get("twin_bytes"), lastok.get("redirects"))
            if lastok else "", len(mism)))
        for r in mism[:5]:
            add("  - %s alloc=%s offset=%s a=%s b=%s last_copy_after_submit=%s last_submit=%s" % (
                r.get("kind"), r.get("alloc"), r.get("offset"), r.get("a"), r.get("b"), r.get("last_copy_after_submit"), r.get("last_submit")))
        for r in S.by_tag.get("VERIFY_SKIP", [])[:1] + S.by_tag.get("VERIFY_TEST_B_CORRUPT", [])[:1]:
            add("  - %s `%s`" % (r.tag, r.raw[:160]))
    add_gpu_write_detector(add, S)
    pn = S.by_tag.get("MIRROR_PNEXT_STRIPPED", [])
    if pn:
        add("- pNext structures stripped (%d kinds): %s" % (len(pn), ", ".join("%s in %s" % (r.get("stype"), r.get("in")) for r in pn[:10])))
    asserts = S.by_tag.get("MIRROR_ASSERT", [])
    if asserts:
        add("- **MIRROR_ASSERT** (%d):" % len(asserts))
        for r in asserts[:8]:
            add("  - `%s`" % r.raw[:200])
    leaks = S.by_tag.get("MIRROR_LEAK", [])
    if leaks:
        add("- **MIRROR_LEAK**: " + "; ".join(r.raw[:80] for r in leaks[:12]))
    elif stats:
        add("- No MIRROR_LEAK.")
    add("")


def add_gpu_write_detector(add, S):
    """GPU-write detector (WP11b): definite writes into upload-class memory (MIRROR_ASSERT shadow_gpu_write on shadowed memory,
    MIRROR_UPLOAD_GPU_WRITE elsewhere), storage descriptors naming it, the reflection cost, and the buffer-device-address blind spot."""
    shadowed = [r for r in S.by_tag.get("MIRROR_ASSERT", []) if r.raw.split("MIRROR_ASSERT", 1)[-1].split()[:1] == ["shadow_gpu_write"]]
    upload = S.by_tag.get("MIRROR_UPLOAD_GPU_WRITE", [])
    tot = S.by_tag.get("MIRROR_SHADOW_GPU_WRITE_TOTAL", [])
    uav = S.by_tag.get("MIRROR_SHADOW_UAV_BIND", [])
    refl = S.by_tag.get("MIRROR_REFLECT", [])
    if not (shadowed or upload or tot or uav or S.by_tag.get("MIRROR_SHADOW_STORAGE_BIND")):
        return
    if tot:
        t = tot[-1]
        add("- GPU-write detector: definite writes total=%s (xfer=%s image=%s xfb=%s) cmds=%s; storage descriptors ro=%s rw=%s unknown=%s, "
            "possible writes (UAV) %s, rw transitions at bind %s" % (
                t.get("total"), t.get("xfer"), t.get("image"), t.get("xfb"), t.get("cmds"), t.get("storage_binds_ro"), t.get("storage_binds_rw"),
                t.get("storage_binds_unknown"), t.get("uav_binds"), t.get("rw_transitions")))
    else:
        add("- GPU-write detector: no MIRROR_SHADOW_GPU_WRITE_TOTAL line")
    for kind, rows in (("**shadowed**", shadowed), ("upload", upload)):
        for r in rows[:5]:
            add("  - %s alloc=%s size=%s name=%s cmd=%s rung=%s reclassified=%s" % (
                kind, r.get("alloc"), r.get("size"), r.get("name"), r.get("cmd"), r.get("rung"), r.get("reclassified")))
    for r in uav[:5]:
        add("  - UAV bind: alloc=%s size=%s name=%s desc=%s binding=%s rw=%s" % (
            r.get("alloc"), r.get("size"), r.get("name"), r.get("desc"), r.get("binding"), r.get("rw")))
    for r in [r for r in refl if "layout" in r.kv][:5]:
        add("  - mutable heap binding layout=%s binding=%s rw=%s" % (r.get("layout"), r.get("binding"), r.get("rw")))
    for r in [r for r in refl if "modules" in r.kv][-1:]:
        add("  - reflection: modules=%s inline_stages=%s us_total=%s us_max=%s failed=%s" % (
            r.get("modules"), r.get("inline_stages"), r.get("us_total"), r.get("us_max"), r.get("failed")))
    add("  - writes through buffer device addresses are not observable (bda_writes=unobservable): zero writes does not prove none")


# -- AFR dependency recon (WDB_AFR_REPORT, Stage 2b P5) --------------------------------------------------------------------
# Verdict thresholds: judgement, printed with the inputs so the owner can re-decide (docs/stage2b/P5-recon.md section 6).
DEP_MIN_FRAMES = 300          # frames with work needed for a verdict
DEP_GOOD = 1.6                # speed-up that makes AFR worth it
DEP_TAIL_GOOD = 1.4           # speed-up that makes the fixed temporal tail worth it
DEP_TAIL_SHARE = 0.7          # share of observed bytes written in the last quarter for the tail to apply
DEP_PURE_BYTES = 1 << 20      # observed + possible image bytes (p95) below which AFR needs no transfers
DEP_FIF_MIN_SAMPLES = 100     # blocking waits needed to judge the frames-in-flight depth
DEP_COST_PCT = 3.0            # recon cost (dep_rec_us + dep_us, p50) as a share of the frame time (critique item 8)
DEP_CB_BOTH_CAVEAT = 0.10     # share of render command buffers Stage 2a forces onto both devices above which a caveat is printed
DEP_TAGS = ("AFR_DEP_INIT", "AFR_DEP", "AFR_DEP_TOTAL", "AFR_DEP_TOP", "AFR_DEP_RES", "AFR_DEP_FEND")
DEP_VISIBILITY = (
    "Reads through descriptor sets and anything through buffer device addresses are invisible to the layer. \"read\" and "
    "\"rmw\" are dependencies the layer saw; \"uav\" and \"unk\" are bytes the GPU wrote where the layer cannot tell whether the "
    "next frame reads them; writes the layer cannot see at all are not in any bucket. In this run %s of draws and dispatches "
    "could write through descriptors and %s could access device addresses (%s bindless descriptor-set binds, %s open-ended "
    "buffer reads). Buffer figures are a lower bound (buffer UAV writes behind global barriers and root descriptors by address "
    "are not seen); the verdict rests on images. Zero observed dependency bytes does not prove AFR safe: run the audit "
    "(`WDB_AFR_AUDIT`, D8) before trusting a \"pure AFR\" verdict.")


def dep_int(r, key):
    """An AFR_DEP value; '-' (none) and absent keys are None."""
    v = r.kv.get(key)
    if v in (None, "", "-"):
        return None
    try:
        return int(v, 0)
    except ValueError:
        return None


def dep_list(r, key, n):
    items = (r.kv.get(key) or "").split(",")
    out = []
    for i in range(n):
        try:
            out.append(int(items[i]))
        except (IndexError, ValueError):
            out.append(0)
    return out


def dep_series(frames, fn):
    vals = []
    for r in frames:
        v = fn(r)
        if v is not None:
            vals.append(v)
    return vals


def dep_sum(r, *keys):
    vals = [dep_int(r, k) for k in keys]
    return sum(v for v in vals if v is not None)


def dep_verdict(t, obs, pos, wq, rq, pwq, tail_s, share3, frames, fif_n, fif_max, link):
    """The cost model of research/interframe-dependencies.md section 3. t: frame time p50 (us); obs / pos: observed / possible
    image bytes (p95); wq / rq / pwq: observed bytes by write quarter, by read bin (index 4 = '?', counted as quarter 0), possible
    bytes by write quarter; tail_s: tail_pm p50 / 1000 or None; link: GB/s. -> dict with every input and the verdict."""
    bpu = link * 1e3  # bytes per microsecond
    x_obs = obs / bpu
    x_pos = (obs + pos) / bpu
    wq_obs = [q for q in range(4) if wq[q] > 0]
    rq_obs = [0 if q == 4 else q for q in range(5) if rq[q] > 0]
    lag_obs = ((max(wq_obs) + 1) / 4.0 - min(rq_obs) / 4.0) * t if wq_obs and rq_obs else None
    wq_pos = [q for q in range(4) if pwq[q] > 0]
    lag_pos = (max(wq_pos) + 1) / 4.0 * t if wq_pos else None  # possible bytes are read at quarter 0
    p_obs = max(t / 2.0, lag_obs + x_obs) if lag_obs is not None else t / 2.0
    lags = [v for v in (lag_obs, lag_pos) if v is not None]
    p_all = max(t / 2.0, max(lags) + x_pos) if lags else t / 2.0
    s_best = t / p_obs if p_obs > 0 else 0.0
    s_worst = t / p_all if p_all > 0 else 0.0
    s_tail = 1.0 / (0.5 * (1 - tail_s) + tail_s) if tail_s is not None else None
    v = dict(t=t, obs=obs, pos=pos, link=link, x_obs=x_obs, x_pos=x_pos, p_obs=p_obs, p_all=p_all, s_best=s_best, s_worst=s_worst,
             s_tail=s_tail, share3=share3, frames=frames, fif_n=fif_n, fif_max=fif_max, fif_note=None)
    if frames < DEP_MIN_FRAMES:
        v["verdict"] = "insufficient data"
        return v
    if fif_n >= DEP_FIF_MIN_SAMPLES and fif_max is not None and fif_max < 2:
        v["verdict"] = "no-go: the application keeps fewer than 2 frames in flight"
        return v
    if fif_n < DEP_FIF_MIN_SAMPLES:
        v["fif_note"] = "frames in flight undetermined (not GPU-bound)"
    if s_worst >= DEP_GOOD and obs + pos < DEP_PURE_BYTES:
        v["verdict"] = "pure AFR"
    elif s_worst >= DEP_GOOD:
        v["verdict"] = "AFR with transfers"
    elif s_best >= DEP_GOOD:
        v["verdict"] = "AFR with transfers, pending the audit (D8): the possible-dependency bytes decide"
    elif s_tail is not None and s_tail >= DEP_TAIL_GOOD and share3 >= DEP_TAIL_SHARE:
        v["verdict"] = "fixed temporal tail"
    else:
        v["verdict"] = "no-go on this data"
    return v


def dep_top_block(recs):
    """The AFR_DEP_TOP rows after the last AFR_DEP_TOTAL why=destroy (else the last periodic one) -> (total, rows)."""
    blocks = []
    for r in recs:
        if r.tag == "AFR_DEP_TOTAL":
            blocks.append((r, []))
        elif r.tag == "AFR_DEP_TOP" and blocks:
            blocks[-1][1].append(r)
    for b in reversed(blocks):
        if b[0].get("why") == "destroy":
            return b
    return blocks[-1] if blocks else (None, [])


def add_dep(add, S, link_gbytes_s=10.0):
    """The '### AFR dependency recon' section (WDB_AFR_REPORT): per-frame distributions, command buffer classes, the quarter
    matrix by command ordinal, the table of the largest persistent resources, the visibility paragraph and the verdict."""
    if not any(S.by_tag.get(t) for t in DEP_TAGS):
        return
    add("### AFR dependency recon")
    for r in S.by_tag.get("AFR_DEP_INIT", []):
        if "tracking" in r.kv:  # the P6 synchronisation's own AFR_DEP_INIT (same name, other fields): the AFR section
            continue
        if r.get("state") != "on":
            add("- %s: recon off (reason=%s mode=%s)" % (r.get("dev"), r.get("reason"), r.get("mode")))
        else:
            add("- %s: mode=%s b_exec=%s level=%s buffers=%s top=%s period_s=%s; blind: %s" % (
                r.get("dev"), r.get("mode"), r.get("b_exec"), r.get("level"), r.get("buffers"), r.get("top"), r.get("period_s"),
                r.get("blind").replace(",", ", ")))
    lines = S.by_tag.get("AFR_DEP", [])
    frames = [r for r in lines if (dep_int(r, "work") or 0) > 0]
    empty = len(lines) - len(frames)
    total, top = dep_top_block(S.recs)
    if not lines and total is None:
        add("")
        return
    rows = []

    def row(label, vals):
        rows.append((label, fmt_num(pct(vals, 50)), fmt_num(pct(vals, 95)), fmt_num(max(vals))) if vals else (label, "-", "-", "-"))

    if frames:
        add("- Frames: %d with work, %d empty (a present with no submit since the last one) left out. Source: AFR_DEP lines." % (
            len(frames), empty))
        add("")
        dt = dep_series(frames, lambda r: dep_int(r, "dt_us"))
        row("frame time (us)", dt)
        row("observed dependency, images (bytes)", dep_series(frames, lambda r: dep_sum(r, "e_read_img", "e_rmw_img")))
        row("observed dependency, buffers (bytes, a lower bound)", dep_series(frames, lambda r: dep_sum(r, "e_read_buf", "e_rmw_buf")))
        row("rmw (bytes)", dep_series(frames, lambda r: dep_sum(r, "e_rmw_img", "e_rmw_buf")))
        row("uav (bytes)", dep_series(frames, lambda r: dep_sum(r, "e_uav_img", "e_uav_buf")))
        row("unk (bytes)", dep_series(frames, lambda r: dep_sum(r, "e_unk_img", "e_unk_buf")))
        row("over (bytes)", dep_series(frames, lambda r: dep_sum(r, "e_over_img", "e_over_buf")))
        row("old_odd: render data from 2+ frames ago, odd age (bytes)", dep_series(frames, lambda r: dep_int(r, "old_odd")))
        row("readback bytes", dep_series(frames, lambda r: dep_int(r, "readback_bytes")))
        row("queries + timestamps", dep_series(frames, lambda r: dep_sum(r, "queries", "timestamps")))
        row("frames in flight (upper bound, from the application's waits)", dep_series(frames, lambda r: dep_int(r, "fif")))
        row("frames in flight at blocking waits", dep_series(frames, lambda r: dep_int(r, "fif_block")))
        row("mirror recording CPU (us, informational)", dep_series(frames, lambda r: dep_int(r, "mirror_rec_us")))
        row("recon recording CPU (us)", dep_series(frames, lambda r: dep_int(r, "dep_rec_us")))
        row("submit CPU (us)", dep_series(frames, lambda r: dep_int(r, "submit_us")))
        row("B driver in submit (us)", dep_series(frames, lambda r: dep_int(r, "submit_b_us")))
        row("present CPU (us)", dep_series(frames, lambda r: dep_int(r, "present_us")))
        row("recon tracker CPU (us)", dep_series(frames, lambda r: dep_int(r, "dep_us")))
        row("layer CPU sum (us)", dep_series(frames, lambda r: dep_sum(r, "mirror_rec_us", "submit_us", "submit_b_us", "present_us", "dep_us")))
        cost = dep_series(frames, lambda r: dep_sum(r, "dep_rec_us", "dep_us"))
        row("recon cost: recording + tracker (us)", cost)
        pct_cost = [100.0 * c / d for c, d in zip(cost, dt) if d]
        rows.append(("recon cost, % of frame time", "%.2f" % pct(pct_cost, 50) if pct_cost else "-",
                     "%.2f" % pct(pct_cost, 95) if pct_cost else "-", "%.2f" % max(pct_cost) if pct_cost else "-"))
    else:
        add("- No AFR_DEP line with work (a capped log): figures from the last AFR_DEP_TOTAL (why=%s, %s frames)." % (
            total.get("why"), total.get("frames")))
        add("")
        for label, a, b, c in (("frame time (us)", "dt_p50_us", "dt_p95_us", None),
                               ("observed dependency (bytes)", "obs_p50", "obs_p95", "obs_max"),
                               ("possible dependency (bytes)", "pos_p50", "pos_p95", "pos_max"),
                               ("frames in flight (upper bound, from the application's waits)", "fif_p50", None, "fif_max"),
                               ("frames in flight at blocking waits", "fif_block_p50", None, "fif_block_max"),
                               ("layer CPU sum (us)", "layer_us_p50", "layer_us_p95", None),
                               ("recon cost: recording + tracker (us)", "dep_cost_us_p50", "dep_cost_us_p95", None)):
            rows.append((label,) + tuple(total.get(k, "-") if k else "-" for k in (a, b, c)))
    add(table(["metric", "p50", "p95", "max"], rows))
    add("")

    # Command buffers by class.
    if frames:
        cls = []
        for key in ("cbs", "cb_render", "cb_mixed", "cb_xfer", "cb_empty", "cb_unknown", "cb_both", "both_query", "both_ts", "both_event",
                    "both_readback", "cb_incomplete", "cb_resubmit"):
            vals = dep_series(frames, lambda r, k=key: dep_int(r, k))
            cls.append((key, fmt_num(pct(vals, 50)) if vals else "-", fmt_num(max(vals)) if vals else "-"))
        add("Command buffers per frame (cb_both is Stage 2a's kCbBoth; both_* are its reasons and overlap):")
        add("")
        add(table(["class", "p50", "max"], cls))
        add("")
    cb_both = sum(dep_int(r, "cb_both") or 0 for r in frames) if frames else int(total.get("cb_both", "0") or 0)
    cb_rend = (sum(dep_sum(r, "cb_render", "cb_mixed") for r in frames) if frames
               else int(total.get("cb_render", "0") or 0) + int(total.get("cb_mixed", "0") or 0))
    both_share = cb_both / float(cb_rend) if cb_rend else 0.0
    add("- Share of render command buffers Stage 2a would run on both devices: %.1f %% (%d of %d)" % (100 * both_share, cb_both, cb_rend))

    # Quarter matrix (command ordinal).
    wq, rq, pwq = [0] * 4, [0] * 5, [0] * 4
    for r in frames:
        for i, v in enumerate(dep_list(r, "e_wq", 4)):
            wq[i] += v
        for i, v in enumerate(dep_list(r, "e_rq", 5)):
            rq[i] += v
        for i, v in enumerate(dep_list(r, "p_wq", 4)):
            pwq[i] += v
    tails = dep_series(frames, lambda r: dep_int(r, "tail_pm"))
    late_early = sum(dep_int(r, "e_late_early") or 0 for r in frames)
    if frames:
        add("- Positions are command ordinals in the frame, not GPU time. Observed bytes by write quarter (in the previous frame) "
            "q0..q3: %s; by read quarter q0..q3,?: %s; possible bytes by write quarter: %s" % (
                ", ".join(str(v) for v in wq), ", ".join(str(v) for v in rq), ", ".join(str(v) for v in pwq)))
        add("- Written in the last quarter and read in the first: %d bytes in total; tail (per mille of the frame from the first "
            "read of a last-quarter dependency to the end) p50: %s" % (late_early, pct(tails, 50) if tails else "-"))
    add("")

    # Table of the largest resources.
    if top:
        add("Largest resources by dependency bytes (AFR_DEP_TOP why=%s, %d rows):" % (top[0].get("why"), len(top)))
        add("")
        add(table(["rank", "kind", "name", "fmt", "extent", "bytes", "class", "frames_w", "read", "rmw", "uav", "unk", "old_odd",
                   "edge_bytes", "live"],
                  [(r.get("rank"), r.get("kind"), r.get("name"), r.get("fmt"), r.get("extent"), r.get("bytes"), r.get("class"),
                    r.get("frames_w"), r.get("e_read"), r.get("e_rmw"), r.get("e_uav"), r.get("e_unk"), r.get("old_odd"),
                    r.get("edge_bytes"), r.get("live")) for r in top]))
        want = int(total.get("top_rows", "0") or 0) if total is not None else 0
        if want > len(top):
            add("")
            add("**The table is truncated**: %d of %d rows reached the log." % (len(top), want))
        add("")

    # Frame-end detection (AFR.md section 14; for the latency gate's later token site): the last answer per device.
    fend = {}
    for r in S.by_tag.get("AFR_DEP_FEND", []):
        fend[r.get("dev")] = r
    for dev, r in sorted(fend.items()):
        if r.get("state") == "found":
            add("- Frame end (%s): timeline %s, shape=%s, value - frame = %s, run %s frames, signalled by thread %s, waited for by thread "
                "%s (%s successive of %s waits, %s waiting threads), %s candidate(s)." % (
                    dev, r.get("sem"), r.get("shape"), r.get("value_minus_frame"), r.get("run"), r.get("sig_tid"), r.get("waiter_tid"),
                    r.get("waits_seq"), r.get("waits"), r.get("waiters"), r.get("candidates")))
        else:
            add("- Frame end (%s): no frame-end semaphore found (%s candidate(s))." % (dev, r.get("candidates")))
    if fend:
        add("")

    # Visibility.
    dd = sum(dep_sum(r, "draws", "dispatches") for r in frames)
    uav = sum(dep_int(r, "uav_cmds") or 0 for r in frames)
    bda = sum(dep_int(r, "bda_cmds") or 0 for r in frames)
    fmt_pct = lambda n: "%.1f %%" % (100.0 * n / dd) if dd else "-"
    add("**Visibility.** " + DEP_VISIBILITY % (fmt_pct(uav), fmt_pct(bda), sum(dep_int(r, "bindless_binds") or 0 for r in frames),
                                              sum(dep_int(r, "open_reads") or 0 for r in frames)))
    add("")

    # Verdict (images; buffers are a lower bound).
    if frames:
        t = pct(dep_series(frames, lambda r: dep_int(r, "dt_us")), 50)
        obs = pct(dep_series(frames, lambda r: dep_sum(r, "e_read_img", "e_rmw_img")), 95)
        pos = pct(dep_series(frames, lambda r: dep_sum(r, "e_uav_img", "e_unk_img")), 95)
        obs_buf = pct(dep_series(frames, lambda r: dep_sum(r, "e_read_buf", "e_rmw_buf")), 95)
        n_frames = len(frames)
        cost_p50 = pct(dep_series(frames, lambda r: dep_sum(r, "dep_rec_us", "dep_us")), 50)
        old_odd = pct(dep_series(frames, lambda r: dep_int(r, "old_odd_img")), 95)
    else:
        t = int(total.get("dt_p50_us", "0") or 0)
        obs = int(total.get("obs_img_p95", "0") or 0)
        pos = int(total.get("pos_img_p95", "0") or 0)
        obs_buf = None
        n_frames = int(total.get("frames", "0") or 0) - int(total.get("empty_frames", "0") or 0)
        cost_p50 = int(total.get("dep_cost_us_p50", "0") or 0)
        old_odd = None
    if total is not None and total.get("fif_block_n") not in (None, ""):
        fif_n = int(total.get("fif_block_n") or 0)
        fif_max = dep_int(total, "fif_block_max")
    else:
        blocks = dep_series(frames, lambda r: dep_int(r, "fif_block"))
        fif_n, fif_max = len(blocks), (max(blocks) if blocks else None)
    share3 = wq[3] / float(sum(wq)) if sum(wq) else 0.0
    v = dep_verdict(t, obs, pos, wq, rq, pwq, (pct(tails, 50) / 1000.0) if tails else None, share3, n_frames, fif_n, fif_max,
                    link_gbytes_s)
    add("**Verdict: %s**" % v["verdict"])
    add("")
    add("- t = frame time p50 = %d us; link = %.1f GB/s (--link-gbytes-s); frames with work = %d (need %d)" % (
        t, link_gbytes_s, n_frames, DEP_MIN_FRAMES))
    add("- observed image bytes p95 = %d, possible (uav + unk) image bytes p95 = %d; x_obs = %.1f us, x_pos = %.1f us" % (
        obs, pos, v["x_obs"], v["x_pos"]))
    add("- P(observed) = %.1f us, P(observed + possible) = %.1f us; S_best = %.2f, S_worst = %.2f (good >= %.1f); "
        "S_tail = %s (good >= %.1f), share of observed bytes written in the last quarter = %.2f (need >= %.1f)" % (
            v["p_obs"], v["p_all"], v["s_best"], v["s_worst"], DEP_GOOD, "%.2f" % v["s_tail"] if v["s_tail"] is not None else "-",
            DEP_TAIL_GOOD, share3, DEP_TAIL_SHARE))
    add("- pure AFR needs observed + possible image bytes p95 < %d" % DEP_PURE_BYTES)
    add("- frames in flight at blocking waits: %d samples, max %s (no-go below 2 with >= %d samples)%s" % (
        fif_n, fif_max if fif_max is not None else "-", DEP_FIF_MIN_SAMPLES, "; " + v["fif_note"] if v["fif_note"] else ""))
    if t:
        add("- recon cost p50 = %d us = %.2f %% of the frame time (budget %.1f %%: %s); the mirror's own recording is not in it" % (
            cost_p50, 100.0 * cost_p50 / t, DEP_COST_PCT, "within" if 100.0 * cost_p50 / t < DEP_COST_PCT else "**over**"))
    if both_share > DEP_CB_BOTH_CAVEAT:
        add("- caveat: %.1f %% of render command buffers run on both devices under Stage 2a (queries, timestamps, events, "
            "readbacks): D5 must remove them before the speed-up is real" % (100 * both_share))
    if obs_buf:
        add("- caveat: buffer dependencies observed (p95 %d bytes, a lower bound) are not in the verdict" % obs_buf)
    if old_odd:
        add("- caveat: render data two or more frames old is read by the other device under pattern ab (old_odd image bytes "
            "p95 %d: long-lived caches); it needs a transfer per refresh, not per frame, and is not in the verdict" % old_odd)
    add("")


# -- AFR (WDB_MODE=afr, Stage 2a / 2b) -------------------------------------------------------------------------------------
# The last line of each kind per device: AFR_STATS (has no dev=; one AFR device per process in practice), AFR_PACE, AFR_LAT,
# AFR_GATE and AFR_RESULTS (field lists: docs/AFR.md sections 7, 12.7 and 15). Keys are read by name: a line written by an
# older layer simply shows '-' for what it lacks.
AFR_TAGS = ("AFR_INIT", "AFR_XFER", "AFR_SCREEN", "AFR_STATS", "AFR_PACE", "AFR_LAT", "AFR_GATE", "AFR_RESULTS", "AFR_DEP_SYNC_TOTAL", "AFR_AUDIT_STATS",
            "AFR_BUFW", "AFR_BOTH_REASON")


def afr_last(S, tag):
    """The last record of `tag` per dev= (AFR_STATS: one key, '-')."""
    last = collections.OrderedDict()
    for r in S.by_tag.get(tag, []):
        last[r.get("dev", "-")] = r
    return last


def add_afr(add, S):
    """The '### AFR' section; nothing when the log has no AFR line."""
    if not any(S.by_tag.get(t) for t in AFR_TAGS):
        return
    add("### AFR")

    def g(r, *keys):
        return " / ".join(r.get(k) or "-" for k in keys)

    def ms2(r, *keys):  # microseconds as milliseconds with two decimals, "a / b"
        def one(k):
            v = r.get(k)
            try:
                return "%.2f" % (int(v) / 1000.0)
            except (TypeError, ValueError):
                return "-"
        return " / ".join(one(k) for k in keys)

    for r in S.by_tag.get("AFR_INIT", [])[:1]:
        add("- AFR_INIT: state=%s exec=%s pattern=%s depth=%s pace=%s latency=%s latency_site=%s present_queue=%s (%s)" % (
            r.get("state") or "-", r.get("exec") or "-", r.get("pattern") or "-", r.get("depth") or "-", r.get("pace") or "-",
            r.get("latency") or "-", r.get("latency_site") or "-", r.get("present_queue") or "-", r.get("present_queue_why") or "-"))
    # The frame transport (ruling 50: two_phys, the blocking test per shared rung; a blocking rung is passed over under auto)
    for dev, r in afr_last(S, "AFR_XFER").items():
        add("- AFR_XFER %s: rung=%s basis=%s cap=%s handle=%s export_mem=%s dmabuf=%s hostptr=%s two_phys=%s blocks dmabuf/hostptr=%s" % (
            dev, r.get("rung") or "-", r.get("basis") or "-", r.get("cap") or "-", r.get("handle") or "-", r.get("export_mem") or "-",
            r.get("dmabuf") or "-", r.get("hostptr") or "-", r.get("two_phys") or "-", g(r, "dmabuf_blocks", "hostptr_blocks")))
    for r in S.by_tag.get("AFR_XFER_BLOCKS", []):
        add("- AFR_XFER_BLOCKS %s: rung=%s skipped=%s" % (r.get("dev") or "-", r.get("rung") or "-", r.get("skipped") or "-"))
    # On-screen timing (WDB_AFR_SCREEN): the last AFR_SCREEN per device; wait_* appended (a wait error misses one frame only)
    for dev, r in afr_last(S, "AFR_SCREEN").items():
        add("- AFR_SCREEN %s (why=%s, %s): released=%s reported=%s missed=%s interval us p50/p95/p99=%s alt_pm=%s age a/b us p50=%s; "
            "wait timeouts=%s errors=%s err=%s retired=%s%s" % (
                dev, r.get("why") or "-", r.get("present_mode") or "-", r.get("released") or "-", r.get("reported") or "-",
                r.get("missed") or "-", g(r, "int_us_p50", "int_us_p95", "int_us_p99"), r.get("alt_pm") or "-",
                g(r, "age_a_us_p50", "age_b_us_p50"), r.get("wait_timeouts") or "-", r.get("wait_errors") or "-",
                r.get("wait_err") or "-", r.get("wait_retired") or "-",
                # w7-handover: Mesa < 26.2.6 returns VK_ERROR_DEVICE_LOST at the wait's deadline; the layer re-reads it as a timeout
                (" lost_at_deadline=%s" % r.get("wait_lost_timeouts")) if r.get("wait_lost_timeouts") not in (None, "") else ""))
        # Ruling 59 (judder, AFR.md 19.5): start = the previous present's return to the application; absent on an older layer
        if r.get("anim_n") not in (None, ""):
            add("- AFR_SCREEN %s judder (src=%s): frames %s, animation error us p50/p95/p99=%s (per mille of the mean interval "
                "p50/p95 %s), start-to-screen latency ms A p50/p95 %s B p50/p95 %s, |mean A - mean B| %s us, start alternation %s per mille" % (
                    dev, r.get("src") or "-", r.get("anim_n"), g(r, "anim_err_us_p50", "anim_err_us_p95", "anim_err_us_p99"),
                    g(r, "anim_pm_p50", "anim_pm_p95"), ms2(r, "lat_a_us_p50", "lat_a_us_p95"), ms2(r, "lat_b_us_p50", "lat_b_us_p95"),
                    r.get("lat_ab_diff_us") or "-", r.get("start_alt_pm") or "-"))
    for dev, r in afr_last(S, "AFR_STATS").items():
        add("- AFR_STATS (last, why=%s): state=%s frames=%s (a %s, b %s) handovers=%s fail=%s cbs_both=%s transport=%s "
            "depth=%s presents deferred b/a / stale=%s/%s / %s late_results=%s live=%s" % (
                r.get("why") or "-", r.get("state") or "-", r.get("frames") or "-", r.get("frames_a") or "-",
                r.get("frames_b") or "-", r.get("handovers") or "-", r.get("handover_fail") or "-", r.get("cbs_both") or "-",
                r.get("transport") or "-", r.get("depth") or "-", r.get("presents_deferred_b") or "-",
                r.get("presents_deferred_a") or "-", r.get("presents_stale") or "-", r.get("late_results") or "-", r.get("live") or "-"))
        # AFR.md 12.9 (appended 2026-11-18): the deferred handover's legs. B's rendering still running is not a handover cost; the
        # transfer is B's copy-out + B's fence to A's copy-in + A's copy-in. Absent on older layers.
        if r.get("handover_split") not in (None, ""):
            add("- AFR handover split (deferred handovers %s, with B's timestamps %s; averages us): total %s = queued %s + "
                "B still rendering %s + B copy-out %s + fence to copy-in submit %s; then A's copy-in %s; the transfer itself %s" % (
                    r.get("handover_split"), r.get("handover_ts") or "-", r.get("handover_us_avg") or "-",
                    r.get("handover_queued_us_avg") or "-", r.get("handover_b_render_us_avg") or "-",
                    r.get("handover_b_copyout_us_avg") or "-", r.get("handover_after_b_us_avg") or "-",
                    r.get("handover_copyin_us_avg") or "-", r.get("handover_xfer_us_avg") or "-"))
    # Ruling 60 (docs/AFR.md 5.4): the owner / both split of the render command buffers and how much of it GPU buffer writes cause
    for dev, r in afr_last(S, "AFR_BUFW").items():
        add("- AFR_BUFW (last, why=%s, WDB_AFR_BUFWRITE=%s): render command buffers %s (%s per frame), on the owner only %s (%s%%, %s per "
            "frame), on both devices %s; for a GPU buffer write %s, for that alone %s (storage %s, unreflected %s, bda %s, xfer %s)" % (
                r.get("why") or "-", r.get("bufwrite") or "-", r.get("cbs_render") or "-", r.get("render_per_frame") or "-",
                r.get("cbs_owner_only") or "-", r.get("owner_only_pct") or "-", r.get("owner_only_per_frame") or "-", r.get("cbs_both") or "-",
                r.get("bufw_both") or "-", r.get("bufw_only") or "-", r.get("bufw_storage") or "-", r.get("bufw_unreflected") or "-",
                r.get("bufw_bda") or "-", r.get("bufw_xfer") or "-"))
    reasons = ["%s (%s)" % (r.get("reason") or "-", r.get("cmd") or "-") for r in S.by_tag.get("AFR_BOTH_REASON", [])]
    if reasons:
        add("- AFR_BOTH_REASON (why render command buffers run on both devices, first command): %s" % ", ".join(reasons))
    # Ruling 58 (docs/AFR.md 21): packed transfers, the last AFR_XFER_PACK_STATS (only when WDB_AFR_XFER_PACK was set)
    for r in S.by_tag.get("AFR_XFER_PACK_STATS", [])[-1:]:
        for c in ("handover", "dep"):
            if r.get("pack_%s_n" % c) in (None, "", "0"):
                continue
            add("- AFR packed transfers, %s (WDB_AFR_XFER_PACK=%s): %s of %s packed, raw %s bytes, sent %s, ratio %s; GPU legs avg us "
                "out %s / in %s (timestamps %s); went raw: %s" % (
                    c, r.get("pack") or "-", r.get("pack_%s_packed" % c) or "-", r.get("pack_%s_n" % c) or "-",
                    r.get("pack_%s_raw_bytes" % c) or "-", r.get("pack_%s_sent_bytes" % c) or "-", r.get("pack_%s_ratio" % c) or "-",
                    r.get("pack_%s_out_us_avg" % c) or "-", r.get("pack_%s_in_us_avg" % c) or "-", r.get("pack_%s_ts" % c) or "-",
                    r.get("pack_%s_raw_why" % c) or "-"))
    rows = []
    for dev, r in afr_last(S, "AFR_PACE").items():
        # I_us / svc_* / samples_* are current gauges: the why=destroy line comes after the swapchain's hard reset, so they read 0
        # there. hr_* (appended 2026-11-18) hold the estimator as the last hard reset of a non-empty one found it.
        rows.append((dev, r.get("mode") or "-", r.get("I_us") or "-", g(r, "svc_a_us", "svc_b_us"), g(r, "samples_a", "samples_b"),
                     r.get("hr_I_us") or "-", g(r, "hr_svc_a_us", "hr_svc_b_us"), g(r, "hr_samples_a", "hr_samples_b"),
                     r.get("hr_c_app_us") or "-", r.get("releases") or "-",
                     r.get("held") or "-", r.get("late") or "-", g(r, "hold_us_p50", "hold_us_p99"),
                     g(r, "ft_us_p50", "ft_us_p95", "ft_us_p99"), r.get("alt_pm") or "-", g(r, "img_ft_us_p50", "img_ft_us_p99"),
                     r.get("img_alt_pm") or "-"))
    if rows:
        add("")
        add("Pacer (last AFR_PACE per device; `hr` = the estimator as the last swapchain reset found it, which the why=destroy line's "
            "current I_us / svc / samples, read after that reset, no longer show; '-' = a layer without hr_* fields):")
        add(table(["dev", "mode", "I_us", "svc a / b us", "samples a / b", "hr I_us", "hr svc a / b us", "hr samples a / b",
                   "hr c_app us", "releases", "held", "late", "hold us p50 / p99",
                   "frame time us p50 / p95 / p99", "alt_pm", "image frame time us p50 / p99", "img_alt_pm"], rows))
    # fields appended later (nv-dbg-pace: hr_* and the image policy's img_ft_us_p95 / img_ft_us_max / bimg_iv_us / img_held_a)
    for dev, r in afr_last(S, "AFR_PACE").items():
        if r.get("img_held_a") or r.get("img_ft_us_max"):
            add("- AFR_PACE %s images: frame time us p95 / max=%s, B image interval us=%s, A frames held to B's image=%s" % (
                dev, g(r, "img_ft_us_p95", "img_ft_us_max"), r.get("bimg_iv_us") or "-", r.get("img_held_a") or "-"))
        if r.get("hr_I_us"):
            add("- AFR_PACE %s at the last hard reset: I_us=%s svc a / b us=%s samples a / b=%s c_app_us=%s" % (
                dev, r.get("hr_I_us") or "-", g(r, "hr_svc_a_us", "hr_svc_b_us"), g(r, "hr_samples_a", "hr_samples_b"),
                r.get("hr_c_app_us") or "-"))
    # Ruling 51 (WDB_AFR_PHASE, off by default): AFR_PACE_INIT appends phase= phase_site= phase_mover= phase_mode=, AFR_PACE the
    # phase_* statistics (only `phase=off` while the knob is off). A layer without them prints nothing here.
    for dev, r in afr_last(S, "AFR_PACE_INIT").items():
        if r.get("phase"):
            add("- AFR_PACE_INIT %s phase offset: phase=%s site=%s mover=%s mode=%s" % (
                dev, r.get("phase"), r.get("phase_site") or "-", r.get("phase_mover") or "-", r.get("phase_mode") or "-"))
    for dev, r in afr_last(S, "AFR_PACE").items():
        if "phase_pm_p50" in r.kv:
            add("- AFR_PACE %s phase offset: phase=%s target_pm=%s phase_pm_p50=%s samples=%s holds=%s (a %s, b %s) held_us=%s "
                "hold_us_max=%s; not held: in_band %s in_flight %s not_owner %s not_bound %s pattern %s warmup %s gate %s" % (
                    dev, r.get("phase") or "-", r.get("phase_target_pm") or "-", r.get("phase_pm_p50"), r.get("phase_samples") or "-",
                    r.get("phase_holds") or "-", r.get("phase_holds_a") or "-", r.get("phase_holds_b") or "-",
                    r.get("phase_held_us") or "-", r.get("phase_hold_us_max") or "-",
                    *(r.get("phase_w_" + w) or "-" for w in ("in_band", "in_flight", "not_owner", "not_bound", "pattern", "warmup",
                                                                "gate"))))
    rows = []
    for dev, r in afr_last(S, "AFR_LAT").items():
        rows.append((dev, r.get("frames") or "-", g(r, "rec_a", "rec_b"), r.get("unready") or "-",
                     g(r, "k2rel_a_us_p50", "k2rel_a_us_p99"), g(r, "k2rel_b_us_p50", "k2rel_b_us_p99"),
                     g(r, "added_a_us_p50", "added_a_us_p99"), g(r, "added_b_us_p50", "added_b_us_p99"),
                     g(r, "k2img_b_us_p50", "k2img_b_us_p99"), r.get("ahead_avg_pm") or "-"))
    if rows:
        add("")
        add("Frame age (last AFR_LAT per device; kick = the frame's first submit; excludes input sampling, compositor, scan-out):")
        add(table(["dev", "frames", "recorded a / b", "unready", "kick->release a us p50 / p99", "kick->release b us p50 / p99",
                   "added a us p50 / p99", "added b us p50 / p99", "kick->image b us p50 / p99", "ahead_avg_pm"], rows))
    for dev, r in afr_last(S, "AFR_GATE").items():
        add("- AFR_GATE %s: mode=%s site=%s decisions=%s gated=%s delay us p50/p99/max=%s" % (
            dev, r.get("mode") or "-", r.get("site") or "-", r.get("decisions") or "-", r.get("gated") or "-",
            "/".join(r.get(k) or "-" for k in ("delay_us_p50", "delay_us_p99", "delay_us_max"))))
        if r.get("token_waits") or r.get("fend"):  # P8 token site (appended fields)
            add("  - token site: waits=%s held=%s warmup=%s lead L=%s; frame-end detection %s (candidates %s, waiter %s, waits %s)" % (
                r.get("token_waits") or "-", r.get("token_held") or "-", r.get("token_warmup") or "-", r.get("token_L") or "-",
                r.get("fend") or "-", r.get("fend_cand") or "-", r.get("fend_waiter") or "-", r.get("fend_waits") or "-"))
    # Stage 2b P6: the synchronisation's AFR_DEP_INIT (tracking= form), AFR_DEP_SYNC_TOTAL (first cut, then the second cut's
    # appended counters) and the audit's AFR_AUDIT_STATS.
    for r in S.by_tag.get("AFR_DEP_INIT", []):
        if "tracking" in r.kv:
            add("- P6 %s: tracking=%s transfers=%s reason=%s depsync=%s currency=%s audit=%s rule=%s (knob %s) measure=%s presented=%s" % (
                r.get("dev") or "-", r.get("tracking") or "-", r.get("transfers") or "-", r.get("reason") or "-",
                r.get("depsync") or "-", r.get("currency") or "-", r.get("audit") or "-", r.get("rule") or "-",
                r.get("rule_knob") or "-", r.get("measure") or "-", r.get("presented") or "-"))
            if r.get("wait_knob"):  # ruling 57 (appended under WDB_AFR_DEPSYNC_WAIT=gpu); ruling 67: always, with at=
                add("  - copy wait=%s (knob %s, why: %s) at=%s (knob %s)" % (r.get("wait") or "-", r.get("wait_knob"), r.get("wait_why") or "-",
                                                                         r.get("at") or "-", r.get("at_knob") or "-"))
    for dev, r in afr_last(S, "AFR_DEP_SYNC_TOTAL").items():
        add("- AFR_DEP_SYNC_TOTAL %s: tracked=%s syncs=%s bytes=%s us avg/max=%s fails=%s; skip current=%s none=%s diverged=%s; "
            "auto candidates=%s promotions=%s refused=%s learning=%s dropped=%s" % (
                dev, r.get("tracked") or "-", r.get("syncs") or "-", r.get("bytes") or "-", g(r, "us_avg", "us_max"),
                r.get("fails") or "-", r.get("skip_current") or "-", r.get("syncs_none") or "-", r.get("diverged") or "-",
                r.get("candidates") or "-", r.get("promotions") or "-", r.get("promo_refused") or "-", r.get("learning") or "-",
                r.get("dropped") or "-"))
        if r.get("rule"):  # rulings 41, 43, 44 (appended fields)
            add("  - rule=%s blind=%s (frame %s); selected on a seen read %s, by the conservative rule %s; presented images skipped %s "
                "(%s syncs, %s MB saved)" % (
                    r.get("rule"), r.get("blind") or "-", r.get("blind_frame") or "-", r.get("sel_reads") or "-",
                    r.get("sel_conservative") or "-", r.get("presented_skipped") or "-", r.get("presented_saved_syncs") or "-",
                    r.get("presented_mb_saved") or "-"))
        if r.get("proof_left"):  # ruling 56 (appended): what the exact rule's proof decided
            add("  - proof (rule=exact): images left out %s, promoted after the proof broke %s" % (
                r.get("proof_left") or "-", r.get("proof_promoted") or "-"))
        if r.get("wait_knob") == "gpu" or r.get("wait") == "gpu":  # ruling 57 (appended): the overlapped copy (gpu asked, or auto chose it)
            add("  - wait=%s (asked gpu or auto, why not: %s): overlapped %s of %s syncs, present part avg %s us, back-pressure %s (%s us), "
                "second-queue waits %s (%s us), submits ahead of the copy %s (avg %s us, max %s us), unsignalled %s, cpu fallbacks %s, "
                "drains %s (%s us)" % (
                    r.get("wait") or "-", r.get("wait_why") or "-", r.get("overlapped") or "-", r.get("syncs") or "-",
                    r.get("present_us_avg") or "-", r.get("backpressure") or "-", r.get("backpressure_us") or "-",
                    r.get("second_queue_waits") or "-", r.get("second_queue_wait_us") or "-", r.get("ahead_n") or "-",
                    r.get("ahead_us_avg") or "-", r.get("ahead_us_max") or "-", r.get("unsignalled") or "-",
                    r.get("fallback_syncs") or "-", r.get("drains") or "-", r.get("drain_us") or "-"))
        if r.get("at"):  # ruling 67 (appended): where the copy-in landed
            add("  - copy-in at=%s (knob %s): flushes start %s, touch_tracked %s, touch_blind %s (undecided %s), present %s, drain %s, "
                "second_queue %s, off %s, bound %s; held avg %s us (max %s); landed at submit %s of %s on average, first %s, at the present %s" % (
                    r.get("at"), r.get("at_knob") or "-", r.get("flush_start") or "-", r.get("flush_touch_tracked") or "-",
                    r.get("flush_touch_blind") or "-", r.get("undecided") or "-", r.get("flush_present") or "-", r.get("flush_drain") or "-",
                    r.get("flush_second_queue") or "-", r.get("flush_off") or "-", r.get("flush_bound") or "-", r.get("held_us_avg") or "-",
                    r.get("held_us_max") or "-", r.get("land_avg") or "-", r.get("frame_submits_avg") or "-", r.get("land_first") or "-",
                    r.get("land_last") or "-"))
        if r.get("measure") == "1":  # the measure-only run: what auto would have done
            add("  - measure only: would sync at %s of %s owner changes, %s images, %s bytes" % (
                r.get("would_syncs") or "-", r.get("would_owner_changes") or "-", r.get("would_images") or "-",
                r.get("would_bytes") or "-"))
    for dev, r in afr_last(S, "AFR_AUDIT_STATS").items():
        add("- AFR_AUDIT_STATS: every=%s audits=%s ok=%s mismatch=%s tolerated=%s incomplete=%s claim_broken=%s images_compared=%s "
            "audit us avg=%s" % (r.get("every") or "-", r.get("audits") or "-", r.get("ok") or "-", r.get("mismatch") or "-",
                                 r.get("tolerated") or "-", r.get("incomplete") or "-", r.get("claim_broken") or "-",
                                 r.get("images_compared") or "-", r.get("audit_us_avg") or "-"))
    for dev, r in afr_last(S, "AFR_RESULTS").items():
        both = ["%s=%s" % (k, v) for k, v in r.kv.items() if k.startswith("both_") and v not in ("", "0")]
        add("- AFR_RESULTS %s (why=%s): rb_recs=%s delivered=%s lost=%s q_get=%s q_get_b=%s q_lost=%s; on both devices: %s" % (
            dev, r.get("why") or "-", r.get("rb_recs") or "-", r.get("rb_delivered") or "-", r.get("rb_lost") or "-",
            r.get("q_get") or "-", r.get("q_get_b") or "-", r.get("q_lost") or "-", ", ".join(both) or "none"))
    add("")


# -- ruling 68 package L: where the copy-in could land (RULING-68-design.md 11.4; docs/MIRROR_LOG_FORMAT.md) --------------------
ANCHOR_TAGS = ("AFR_DEP_SKEL", "AFR_DEP_JOBPOS", "AFR_DEP_GPUPOS", "AFR_DEP_XQ", "AFR_DEP_PAIR", "AFR_DEP_FIRSTW")


def _img_fields(raw):
    """AFR_DEP_JOBPOS img=<sig>:<ord>:<layout>:<first_tracked_submit|->:<first_tracked_cb|->:<kind>, split from the right (a
    signature holds colons itself)."""
    out = []
    for v in re.findall(r" img=(\S+)", raw):
        parts = v.rsplit(":", 5)
        if len(parts) == 6:
            out.append(dict(zip(("sig", "ord", "layout", "sub", "cb", "kind"), parts)))
    return out


def _median(xs):
    xs = sorted(xs)
    return xs[len(xs) // 2] if xs else None


def add_anchor(add, S):
    """The '### Where the copy-in could land' section (ruling 68 package L, WDB_AFR_REPORT=1): the skeleton per owner, where each
    sampled job's images were first used and where ruling 67 landed the copy-in, the other queues' submits, ping-pong pairs, and
    the first / last write position of every tracked image. What the lead's decision rule (RULING-68-design.md 11.4) reads."""
    if not any(S.by_tag.get(t) for t in ANCHOR_TAGS):
        return
    add("### Where the copy-in could land (ruling 68 package L)")
    sk = S.by_tag.get("AFR_DEP_SKEL", [])
    by_owner = collections.defaultdict(list)
    for r in sk:
        by_owner[(r.get("dev") or "-", r.get("owner") or "-")].append(r)
    for (dev, owner), rs in sorted(by_owner.items()):
        last = rs[-1]
        fps = sorted(set(r.get("fp_hash") for r in rs if r.get("fp_hash")))
        add("- AFR_DEP_SKEL %s owner %s: %s submits (%s with a token, %s without), %s command buffers (at most %s per submit), stable %s permille "
            "over %s frames; %d line(s), %d fingerprint(s) seen, %d change line(s)%s" % (
                dev, owner, last.get("submits") or "-", last.get("tokens") or "-", last.get("tokenless") or "-", last.get("cbs") or "-",
                last.get("cbs_per_submit_max") or "-", last.get("stable_pm") or "-", last.get("frames") or "-", len(rs), len(fps),
                sum(1 for r in rs if r.get("why") == "change"), "; **too long** (truncated at 256 submits)" if any(r.get("state") == "too_long" for r in rs) else ""))
    jp = S.by_tag.get("AFR_DEP_JOBPOS", [])
    if jp:
        whys = collections.Counter(r.get("flush_why") or "-" for r in jp)
        lands = ["%s/%s" % (r.get("flush_at") or "-", r.get("submits") or "-") for r in jp]
        add("- AFR_DEP_JOBPOS: %d sampled job(s); landed (flush_at/submits) %s; by %s; blind command buffers before the first tracked use: median %s" % (
            len(jp), ", ".join(sorted(set(lands))), ", ".join("%s %d" % kv for kv in sorted(whys.items())),
            _median([_i(r, "blind_cbs_before") for r in jp])))
        imgs = collections.defaultdict(list)
        for r in jp:
            for f in _img_fields(r.raw):
                imgs[(f["sig"], f["ord"])].append(f)
        for (sig, ord_), fs in sorted(imgs.items()):
            subs = [int(f["sub"]) for f in fs if f["sub"] != "-"]
            add("  - %s ord %s: resting layout(s) %s; first tracked use at submit %s (median, of %d sampled; never in %d) by %s" % (
                sig, ord_, ",".join(sorted(set(f["layout"] for f in fs))), _median(subs) if subs else "-", len(fs), len(fs) - len(subs),
                ",".join(sorted(set(f["kind"] for f in fs)))))
    for r in S.by_tag.get("AFR_DEP_GPUPOS", [])[-2:]:
        add("- AFR_DEP_GPUPOS %s frame %s owner %s (clock %s): %s submits at %s us after the last present; present at %s us" % (
            r.get("dev") or "-", r.get("frame") or "-", r.get("owner") or "-", r.get("clock") or "gpu", r.get("submits") or "-",
            r.get("t_us") or "-", r.get("present_us") or "-"))
    xq = [r for r in S.by_tag.get("AFR_DEP_XQ", []) if r.get("queue")]
    if xq:
        byq = collections.defaultdict(list)
        for r in xq:
            byq[r.get("queue")].append(r)
        for q, rs in sorted(byq.items()):
            add("- AFR_DEP_XQ queue %s: %d submit(s) in sampled frames, at main submit %s, may touch %d (%s), CPU wait max %s us" % (
                q, len(rs), ",".join(sorted(set(r.get("at_main_submit") or "-" for r in rs))), sum(1 for r in rs if r.get("may_touch") == "1"),
                ",".join(sorted(set(r.get("why") or "-" for r in rs))), max(_i(r, "wait_us") for r in rs)))
    for r in S.by_tag.get("AFR_DEP_PAIR", []):
        add("- AFR_DEP_PAIR %s %s ords %s: %s (%s; written by A in %s, by B in %s of their frames)" % (
            r.get("dev") or "-", r.get("sig") or "-", r.get("ords") or "-", r.get("state") or "-", r.get("why") or "-",
            r.get("writ_a") or "-", r.get("writ_b") or "-"))
    fw = S.by_tag.get("AFR_DEP_FIRSTW", [])
    if fw:
        add("")
        add("| image (sig ord) | first write at submit (p50) | last write at submit (p50) | of | first / last write, permille of the frame's work | frames |")
        add("|---|---|---|---|---|---|")
        for r in fw:
            add("| %s %s | %s | %s | %s | %s / %s | %s |" % (r.get("sig") or "-", r.get("ord") or "-", r.get("first_w_submit_p50") or "-",
                                                     r.get("last_w_submit_p50") or "-", r.get("of") or "-", r.get("first_w_ord_pm") or "-",
                                                     r.get("last_w_ord_pm") or "-", r.get("frames") or "-"))
    add("")


# -- learning run, profile, own history (rulings 63-66; TWO_CARD_DAY rows 22 and 23) -----------------------------------------------
LEARN_TAGS = ("AFR_LEARN_INIT", "AFR_LEARN", "AFR_LEARN_SUMMARY", "AFR_LEARN_TABLE", "AFR_PROFILE", "AFR_DEP_SYNC_PERIOD", "AFR_DEP_OWN",
              "AFR_DEP_PROFILE_PROMOTED", "AFR_AUDIT", "AFR_DEP_OWNPAIR", "AFR_DEP_OWNPAIR_TOTAL")


def _i(r, k):
    try:
        return int(r.get(k) or "0", 0)
    except ValueError:
        return 0


def _mb(b):
    return "%.1f" % (b / 1e6)


def add_learn(add, S):
    """The '### Learning, profile, own history' section: what TWO_CARD_DAY rows 22 and 23 tell the reader to look at, including the
    figures a program stopped from outside never writes in its final lines (taken from the periodic and per-audit lines then)."""
    if not any(S.by_tag.get(t) for t in LEARN_TAGS):
        return
    add("### Learning, profile, own history")
    for r in S.by_tag.get("AFR_LEARN_INIT", []):
        add("- AFR_LEARN_INIT %s: state=%s reason=%s" % (r.get("dev") or "-", r.get("state") or "-", r.get("reason") or "-"))
    states = collections.Counter(r.get("state") for r in S.by_tag.get("AFR_LEARN", []))
    for r in S.by_tag.get("AFR_LEARN", []):
        if r.get("state") == "baseline":
            add("- baseline %s: frames=%s exact=%s diff_px=%s max_delta=%s yardstick=%s" % (
                r.get("dev") or "-", r.get("frames") or "-", r.get("exact") or "-", r.get("diff_px") or "-", r.get("max_delta") or "-",
                r.get("yardstick") or "-"))
    if states:
        add("- AFR_LEARN states: %s" % ", ".join("%s=%d" % (k, v) for k, v in sorted(states.items()) if k))
    for dev, r in afr_last(S, "AFR_LEARN_SUMMARY").items():
        add("- AFR_LEARN_SUMMARY %s (why=%s): candidates=%s needed=%s uncertain=%s not_needed=%s not_learnable=%s untested=%s; "
            "bytes_needed=%s (%s MB) bytes_not_needed=%s (%s MB); trials=%s controls=%s controls_differ=%s; profile=%s" % (
                dev, r.get("why") or "-", r.get("candidates") or "-", r.get("needed") or "-", r.get("uncertain") or "-",
                r.get("not_needed") or "-", r.get("not_learnable") or "-", r.get("untested") or "-", r.get("bytes_needed") or "-",
                _mb(_i(r, "bytes_needed")), r.get("bytes_not_needed") or "-", _mb(_i(r, "bytes_not_needed")), r.get("trials") or "-",
                r.get("controls") or "-", r.get("controls_differ") or "-", r.get("profile") or "-"))
        n = _i(r, "candidates")
        tab = [t for t in S.by_tag.get("AFR_LEARN_TABLE", []) if t.get("dev") == dev][-n:] if n else []
        if tab:
            c = collections.Counter(t.get("result") or "-" for t in tab)
            add("  - table (last %d lines): %s" % (len(tab), ", ".join("%s=%d" % kv for kv in sorted(c.items()))))
    for r in S.by_tag.get("AFR_PROFILE", []):
        add("- AFR_PROFILE: state=%s path=%s rules=%s errors=%s%s" % (r.get("state") or "-", r.get("path") or "-", r.get("rules") or "-",
                                                                     r.get("errors") or "-", (" reason=" + r.get("reason")) if r.get("reason") else ""))
    left = [r for r in S.by_tag.get("AFR_DEP_IMAGE", []) if r.get("state") == "left_out"]
    if left:
        add("- AFR_DEP_IMAGE state=left_out: %d images" % len(left))
    by_dev = collections.OrderedDict()
    for r in S.by_tag.get("AFR_DEP_SYNC_PERIOD", []):
        by_dev.setdefault(r.get("dev") or "-", []).append(r)
    for dev, rs in by_dev.items():
        a, b = rs[0], rs[-1]
        add("- AFR_DEP_SYNC_PERIOD %s: %d lines, last frame=%s syncs=%s syncs_none=%s images=%s bytes=%s (%s MB) history=%s" % (
            dev, len(rs), b.get("frame") or "-", b.get("syncs") or "-", b.get("syncs_none") or "-", b.get("images") or "-",
            b.get("bytes") or "-", _mb(_i(b, "bytes")), b.get("history") or "-"))
        if len(rs) >= 2:
            ds, dn, di, db, df = (_i(b, k) - _i(a, k) for k in ("syncs", "syncs_none", "images", "bytes", "frame"))
            per_sync = "%.2f images, %s MB per sync (%d syncs)" % (di / ds, _mb(db / ds), ds) if ds else "no sync"
            if "syncs_none" in b.kv:  # owner changes = syncs + syncs_none (the line carries syncs_none since W12-F3)
                oc = ds + dn
                per_change = ("%.2f images, %s MB per change of owner (%d changes)" % (di / oc, _mb(db / oc), oc)) if oc else "no change of owner"
            else:
                per_change = ("%.2f images, %s MB per frame over %d frames (an older layer: no syncs_none=; with pattern ab every frame is a "
                              "change of owner)" % (di / df, _mb(db / df), df)) if df > 0 else "-"
            add("  - between the first and the last line: %s; %s" % (per_change, per_sync))
        add("  - profile: left=%s (%s MB) saved_syncs=%s saved_bytes=%s (%s MB) promoted=%s; own: images=%s bytes=%s (%s MB) "
            "saved_syncs=%s saved_bytes=%s (%s MB)" % (
                b.get("profile_left") or "-", _mb(_i(b, "profile_left_bytes")), b.get("profile_saved_syncs") or "-",
                b.get("profile_saved_bytes") or "-", _mb(_i(b, "profile_saved_bytes")), b.get("profile_promoted") or "-",
                b.get("own_images") or "-", b.get("own_bytes") or "-", _mb(_i(b, "own_bytes")), b.get("own_saved_syncs") or "-",
                b.get("own_saved_bytes") or "-", _mb(_i(b, "own_saved_bytes"))))
    own = [r for r in S.by_tag.get("AFR_DEP_OWN", []) if r.get("state") == "own"]
    if own:
        add("- AFR_DEP_OWN state=own: %d images (%s MB): %s%s" % (
            len(own), _mb(sum(_i(r, "bytes") for r in own)), ", ".join("%s/%s" % (r.get("sig") or "-", r.get("ord") or "-") for r in own[:6]),
            " ..." if len(own) > 6 else ""))
    # Ruling 68.10 / 68.10a (review 4 P5: AFR_DEP_OWNPAIR, package L keeps AFR_DEP_PAIR): own history for ping-pong pairs.
    for r in S.by_tag.get("AFR_DEP_OWNPAIR", [])[:12]:
        add("- AFR_DEP_OWNPAIR %s %s ords %s at frame %s: %s (%s; reads %s; written by A %s, by B %s)" % (
            r.get("dev") or "-", r.get("sig") or "-", r.get("ords") or "-", r.get("frame") or "-", r.get("state") or "-", r.get("why") or "-",
            r.get("reads") or "-", r.get("writ_a") or "-", r.get("writ_b") or "-"))
    for dev, r in afr_last(S, "AFR_DEP_OWNPAIR_TOTAL").items():
        add("- AFR_DEP_OWNPAIR_TOTAL %s: history=%s pairs=%s same-card copies=%s (%s MB) idle=%s refused=%s broken=%s dissolved=%s fails=%s" % (
            dev, r.get("history") or "-", r.get("own_pairs") or "-", r.get("own_pair_copies") or "-", _mb(_i(r, "own_pair_bytes")),
            r.get("own_pair_idle") or "-", r.get("own_pair_refused") or "-", r.get("own_pair_broken") or "-", r.get("own_pair_dissolved") or "-",
            r.get("own_pair_fails") or "-"))
    prom = S.by_tag.get("AFR_DEP_PROFILE_PROMOTED", [])
    if prom:
        add("- **AFR_DEP_PROFILE_PROMOTED: %d** (the audit found an image the profile leaves out different): %s%s" % (
            len(prom), ", ".join("%s/%s" % (r.get("sig") or "-", r.get("ord") or "-") for r in prom[:6]), " ..." if len(prom) > 6 else ""))
    stats = afr_last(S, "AFR_AUDIT_STATS")
    audits = S.by_tag.get("AFR_AUDIT", [])
    if stats:
        for dev, r in stats.items():
            add("- audit (AFR_AUDIT_STATS): audits=%s ok=%s mismatch=%s own_history=%s" % (
                r.get("audits") or "-", r.get("ok") or "-", r.get("mismatch") or "-", r.get("own_history") or "-"))
    elif audits:
        c = collections.Counter(r.get("result") or "-" for r in audits)
        add("- audit (no AFR_AUDIT_STATS: the program did not destroy its device; counted from %d AFR_AUDIT lines): %s; own_history=%d" % (
            len(audits), ", ".join("%s=%d" % kv for kv in sorted(c.items())), sum(_i(r, "own_history") for r in audits)))
    add("")


def add_display(add, S):
    """Display refresh: PRESENT_TIMING (last record per swapchain), DISPLAY_REFRESH, SURFACE_* queries."""
    add("### Display refresh and present pacing")
    refresh = {}
    for r in S.by_tag.get("DISPLAY_REFRESH", []):
        v = r.get("refresh_ns")
        refresh[r.get("sc")] = "%s (%s Hz)" % (v, r.get("hz")) if v.isdigit() and r.get("hz") else v
    last = collections.OrderedDict()
    for r in S.by_tag.get("PRESENT_TIMING", []):
        last[r.get("sc")] = r
    rows = []
    for sc, r in last.items():
        rf = refresh.get(sc) or r.get("refresh_ns") or "-"
        rows.append((sc, r.get("extent"), r.get("present_mode"), r.get("hz"),
                     "%s / %s / %s / %s" % (r.get("median_ms"), r.get("p5_ms"), r.get("p95_ms"), r.get("p99_ms")),
                     r.get("presents"), rf, r.get("why")))
    if rows:
        add(table(["swapchain", "extent", "present mode", "measured Hz", "interval ms median / p5 / p95 / p99",
                   "presents", "refresh_ns (VK_GOOGLE_display_timing)", "from"], rows))
        add("")
        add("Measured Hz = 1000 / median present-to-present interval (CPU time at vkQueuePresentKHR). With FIFO it "
            "approximates the display refresh; with MAILBOX/IMMEDIATE it is the uncapped present rate, not the refresh.")
    else:
        add("No PRESENT_TIMING records.")
    for sc, v in refresh.items():
        if sc not in last:
            add("- %s: refresh_ns=%s (no PRESENT_TIMING)" % (sc, v))
    for r in S.by_tag.get("SURFACE_PRESENT_MODES", []):
        add("- surface %s on %s: present modes %s" % (r.get("surface"), r.get("pd"), r.get("modes")))
    for r in S.by_tag.get("SURFACE_CAPS", []):
        add("- surface %s on %s (%s): current_extent=%s min_images=%s max_images=%s res=%s" % (
            r.get("surface"), r.get("pd"), r.get("api"), r.get("current_extent"), r.get("min_images"),
            r.get("max_images"), r.get("res")))
    add("")


def render(path, recs, bad, bad_samples=None, link_gbytes_s=10.0):
    S = Summary(recs)
    o = []
    add = o.append
    add("## %s" % path)
    add("")
    add("%d records (%d unparsable lines). Duration %.1f s." % (
        len(recs), bad, (recs[-1].ns - recs[0].ns) / 1e9 if recs else 0))
    add("")
    add_integrity(add, S, bad, bad_samples or [])

    # -- environment --------------------------------------------------------------------------
    add("### Setup")
    for r in S.by_tag.get("RECON", [])[:1]:
        add("- RECON config: `%s`" % r.raw)
    for r in S.by_tag.get("INSTANCE", []):
        add("- Instance: app=`%s` engine=`%s` api=`%s`" % (r.get("app"), r.get("engine"), r.get("api")))
    for r in S.by_tag.get("PDEV", []):
        add("- %s: `%s` type=%s driver=`%s %s` pci=%s api=%s" % (
            r.get("id"), r.get("name"), r.get("type"), r.get("driver_name"), r.get("driver_info"), r.get("pci"),
            r.get("api")))
    for r in S.by_tag.get("DEVICE_CREATE", []):
        add("- DEVICE_CREATE on %s" % r.get("pd"))
    for r in S.by_tag.get("DEVICE_CREATE_FAILED", []):
        add("- **DEVICE_CREATE_FAILED** `%s`" % r.raw)
    add("")
    add_mirror(add, S)
    add_afr(add, S)
    add_learn(add, S)
    add_anchor(add, S)
    add_dep(add, S, link_gbytes_s)

    # -- threads ------------------------------------------------------------------------------
    add("### Threads and roles")
    rows = []
    for tid, t in S.threads.items():
        c = t["tags"]
        rows.append((tid, t["name"], thread_role(c), c.get("SUBMIT", 0), c.get("ACQUIRE", 0), c.get("PRESENT", 0),
                     c.get("CMDBUF", 0)))
    add(table(["tid", "name", "role", "submits", "acquires", "presents", "cmdbufs logged"], rows))
    add("")

    # -- queues -------------------------------------------------------------------------------
    add("### Queues")
    rows = []
    sub_by_q = collections.Counter(s["q"] for s in S.submits.values())
    thr_by_q = collections.defaultdict(set)
    for s in S.submits.values():
        thr_by_q[s["q"]].add(s["tid"])
    present_q = collections.Counter(r.get("q") for r in S.by_tag.get("PRESENT", []))
    for r in S.by_tag.get("QUEUE", []):
        n = r.get("name")
        rows.append((n, r.get("dev"), r.get("family"), r.get("index"), r.get("flags"), sub_by_q.get(n, 0),
                     present_q.get(n, 0), ",".join(sorted(thr_by_q.get(n, [])))))
    add(table(["queue", "dev", "family", "index", "flags", "submits", "presents", "submitting threads"], rows)
        if rows else "No QUEUE records.")
    add("")

    # -- submits per frame --------------------------------------------------------------------
    add("### Submits per frame per queue")
    add("Source: %s." % ("FRAME_CMDBUFS aggregates (all command buffers)" if S.have_frame_agg
                         else "SUBMIT lines (no FRAME_CMDBUFS in this log)"))
    add("")
    rows = []
    for q in sorted(S.qframes):
        fr = S.qframes[q]
        subs = [f["submits"] for f in fr.values()]
        cbs = [f["cmdbufs"] for f in fr.values()]
        draws = [f.get("draws", 0) for f in fr.values()]
        rows.append((q, len(fr), stats_row(subs), stats_row(cbs), stats_row(draws) if S.have_frame_agg else "n/a"))
    add(table(["queue", "frames", "submits/frame", "cmdbufs/frame", "draws/frame"], rows) if rows else "No submits.")
    add("")

    # -- swapchain ----------------------------------------------------------------------------
    add("### Swapchains")
    for r in S.by_tag.get("SWAPCHAIN_CREATE", []):
        add("- %s: %s %s extent=%s min_images=%s present_mode=%s usage=%s res=%s" % (
            r.get("sc", "?"), r.get("format"), r.get("colourspace"), r.get("extent"), r.get("min_images"),
            r.get("present_mode"), r.get("usage"), r.get("res")))
    # WDB_VSYNC (ruling 55): the mode the layer created A's swapchain with, beside the application's (mirror and afr mode)
    for r in S.by_tag.get("MIRROR_VSYNC", []):
        add("- MIRROR_VSYNC %s: knob=%s requested=%s used=%s why=%s supported=%s" % (
            r.get("sc", "?"), r.get("knob"), r.get("requested"), r.get("used"), r.get("why"), r.get("supported")))
    for r in S.by_tag.get("SWAPCHAIN_IMAGES", []):
        add("- %s has %s images" % (r.get("sc"), r.get("count")))
    if not S.by_tag.get("SWAPCHAIN_CREATE") and not S.by_tag.get("MIRROR_VSYNC"):
        add("No swapchain created.")
    add("")
    add_display(add, S)

    # -- frames in flight / latency -----------------------------------------------------------
    add("### Frames in flight and acquire-to-present latency")
    acq = S.by_tag.get("ACQUIRE", [])
    pres = S.by_tag.get("PRESENT", [])
    add("- outstanding at acquire (images acquired, not yet presented): %s" % stats_row([r.int("outstanding") for r in acq]))
    add("- outstanding at present: %s" % stats_row([r.int("outstanding") for r in pres]))
    lat = [r.int("latency_us") for r in pres if r.int("latency_us") > 0]
    add("- acquire-to-present latency (us): %s" % stats_row(lat))
    add("- acquire call duration (us): %s" % stats_row([r.int("dur_us") for r in acq]))
    add("- present call duration (us): %s" % stats_row([r.int("dur_us") for r in pres]))
    stats = S.by_tag.get("STATS", [])
    if stats:
        fps = [float(r.get("fps", 0) or 0) for r in stats]
        add("- fps over STATS intervals: min=%.1f median=%.1f max=%.1f" % (min(fps), statistics.median(fps), max(fps)))
    add("")

    # -- semaphore graph ----------------------------------------------------------------------
    add("### Semaphore graph (producer -> consumer)")
    rows = []
    for (src, dst), e in S.edges.items():
        sems = list(e["sems"])
        kinds = "/".join(sorted({"binary" if k == "b" else "timeline" if k == "t" else "?" for k in e["kind"]}))
        vals = ""
        if e["values"]:
            vals = "%d..%d" % (min(e["values"]), max(e["values"]))
        rows.append((src, dst, e["count"], kinds, "%d (%s%s)" % (len(sems), ",".join(sems[:4]), ",..." if len(sems) > 4 else ""),
                     vals, ",".join(sorted(e["tids"]))))
    add(table(["producer", "consumer", "waits", "type", "distinct semaphores", "timeline values", "consumer threads"], rows)
        if rows else "No semaphore waits recorded.")
    add("")
    pe = [(s, d) for (s, d) in S.edges if d.startswith("PRESENT")]
    if pe:
        add("Semaphores waited on by the present: " + "; ".join("%s -> %s" % (s, d) for s, d in pe) + ".")
        add("")

    # -- representative frame interleaving ----------------------------------------------------
    add("### Submit / present interleaving (one representative frame)")
    by_frame = collections.defaultdict(list)
    for s in S.submits.values():
        by_frame[s["frame"]].append((s["ns"], "SUBMIT %s %s seq=%s" % (s["q"], s["tid"], s["rec"].get("seq")), s["tid"]))
    for r in acq:
        by_frame[r.int("frame")].append((r.ns, "ACQUIRE %s %s idx=%s" % (r.get("sc"), r.tid, r.get("idx")), r.tid))
    for r in pres:
        by_frame[r.int("frame")].append((r.ns, "PRESENT %s %s waits=%s" % (r.get("q"), r.tid, r.get("waits")), r.tid))
    full = sorted(f for f, ev in by_frame.items() if any(e[1].startswith("PRESENT") for e in ev))
    if full:
        f = full[len(full) // 2]
        ev = sorted(by_frame[f])
        add("Frame %d:" % f)
        add("")
        for ns, text, _ in ev:
            add("- +%.3f ms %s" % ((ns - ev[0][0]) / 1e6, text))
    else:
        add("No complete frame (no PRESENT).")
    add("")

    # -- swapchain writers --------------------------------------------------------------------
    add("### Submits whose command buffers write swapchain or swapchain-sized images")
    rows = []
    per_q = collections.defaultdict(lambda: [0, 0, 0])  # q -> [submits, sc, sized]
    for seq, s in S.submits.items():
        per_q[s["q"]][0] += 1
        sc_t, sized_t = [], []
        for b in S.batches.get(seq, []):
            a, c = S.target_kinds(b)
            sc_t += a
            sized_t += c
        # Cross-check with CMDBUF sc_touch for command buffers listed in the batches.
        touched = False
        for b in S.batches.get(seq, []):
            items, _ = split_list(b.get("cb_list", "-"))
            for it in items:
                cb, _, rec = it.partition("/r")
                c = S.cmdbuf.get((cb, rec))
                if c is not None and c.get("sc_touch") == "1":
                    touched = True
        if sc_t or touched:
            per_q[s["q"]][1] += 1
        if sized_t:
            per_q[s["q"]][2] += 1
        if (sc_t or sized_t or touched) and len(rows) < 12:
            rows.append((seq, s["q"], s["tid"], s["frame"], ",".join(sc_t) or ("(sc_touch)" if touched else "-"),
                         ",".join(sized_t) or "-"))
    add(table(["queue", "submits", "writing swapchain image", "writing swapchain-sized image"],
              [(q, v[0], v[1], v[2]) for q, v in sorted(per_q.items())]) if per_q else "No submits.")
    add("")
    if rows:
        add("First examples:")
        add("")
        add(table(["seq", "queue", "thread", "frame", "swapchain targets", "swapchain-sized targets"], rows))
        add("")
    if not S.by_tag.get("CMDBUF") and S.by_tag.get("SUBMIT"):
        add("_No CMDBUF lines: WDB_RECON_CMDBUF may be off, or no command buffer was interesting._")
        add("")

    # -- extensions and features --------------------------------------------------------------
    add("### Enabled extensions and features (HIDE classification)")
    exts = S.by_tag.get("DEVICE_EXT", [])
    if exts:
        pol = collections.defaultdict(list)
        for r in exts:
            pol[r.get("policy")].append(r.get("name") + (" **(hidden)**" if r.get("hidden") == "1" else ""))
        for p in sorted(pol):
            add("- %s (%d): %s" % (p, len(pol[p]), ", ".join(pol[p])))
    else:
        add("No DEVICE_EXT lines.")
    feats = S.by_tag.get("DEVICE_FEATURE", [])
    if feats:
        pol = collections.Counter(r.get("policy") for r in feats)
        add("- features enabled: %d (%s)" % (len(feats), ", ".join("%s=%d" % kv for kv in sorted(pol.items()))))
        hid = ["%s.%s" % (r.get("struct"), r.get("member")) for r in feats if r.get("hidden") == "1"]
        if hid:
            add("- hidden features requested: " + ", ".join(hid))
    add("")
    add("### Hidden items requested by the application")
    hidden = [r for r in S.by_tag.get("HIDE", [])]
    viol = S.by_tag.get("HIDE_VIOLATION", [])
    hid_ext = [r.get("name") for r in exts if r.get("hidden") == "1"]
    if hidden:
        add(table(["kind", "name", "where"], [(r.get("kind"), r.get("name"), r.get("where")) for r in hidden]))
    if viol:
        add("")
        add("HIDE_VIOLATION (extension enabled by the app although hidden; stripped): " +
            ", ".join(r.get("name") for r in viol))
    if hid_ext:
        add("")
        add("Enabled extensions classified hidden: " + ", ".join(hid_ext))
    if not (hidden or viol or hid_ext):
        add("None.")
    add("")
    errs = [r for r in recs if r.level in ("ERROR", "WARN")]
    if errs:
        add("### Warnings and errors (%d)" % len(errs))
        for r in errs[:20]:
            add("- `%s %s %s`" % (r.level, r.tag, r.raw[:160]))
        add("")
    return "\n".join(o)


def collect_paths(args):
    paths = []
    for a in args:
        if os.path.isdir(a):
            paths += sorted(glob.glob(os.path.join(a, "**", "layer-*.log"), recursive=True))
        else:
            paths.append(a)
    return paths


def main(argv=None):
    ap = argparse.ArgumentParser(description="Summarise WDB recon logs as Markdown.")
    ap.add_argument("inputs", nargs="+", help="layer log files or run directories")
    ap.add_argument("-o", "--output", help="write Markdown here instead of stdout")
    ap.add_argument("--link-gbytes-s", type=float, default=10.0,
                    help="dependency recon verdict: transfer rate between the devices in GB/s (default 10.0, the host-memory rung)")
    a = ap.parse_args(argv)
    paths = collect_paths(a.inputs)
    if not paths:
        print("log2summary: no layer-*.log found", file=sys.stderr)
        return 1
    out = ["# WDB recon summary", ""]
    for p in paths:
        with open(p, "r", errors="replace") as f:
            samples = []
            recs, bad = parse_log(f, samples)
        if not any(r.tag in ("SUBMIT", "PRESENT", "INSTANCE") + DEP_TAGS + AFR_TAGS for r in recs):
            out += ["## %s" % p, "", "No Vulkan activity logged (%d records, %d unparsable lines)." % (len(recs), bad), ""]
            out += ["- unparsable: `%s`" % ln for ln in samples]
            continue
        out.append(render(p, recs, bad, samples, a.link_gbytes_s))
    text = "\n".join(out) + "\n"
    if a.output:
        with open(a.output, "w") as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
