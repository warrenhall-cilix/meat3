#!/usr/bin/env python3
"""Turn a returned WDB kit archive (run_stage1.sh / run_stage2.sh / later stages) into a verdict.

Usage: kit_report.py [--out FILE] [--json] [--compare] [--tolerance PCT] [--max-mb N] RUN [RUN ...]
RUN is a .tar.gz / .tgz / .tar / .zip archive, an unpacked run directory, or a directory that holds several of them
(a run directory is one that has summary.txt or step-*.log). Output: Markdown (or JSON with --json) on stdout or --out.
--compare needs exactly two runs of the same stage: the first is the baseline, the second the new run.
Method and the list of known-noise rules: docs/KIT_REPORT.md.

Python 3 standard library only (3.8+); runs on the analyst's machine. Archives are untrusted: they are unpacked into a fresh
temporary directory by this tool's own extractor (no tarfile/zipfile extractall), which refuses the whole archive on an
absolute path, "..", a link, a device node or FIFO, too many members or too many bytes. Nothing in an archive is executed
and nothing is read through a symlink.
"""
import argparse
import collections
import json
import os
import posixpath
import re
import shutil
import signal
import stat
import sys
import tarfile
import tempfile
import zipfile

TOOL_VERSION = 1
DEFAULT_MAX_MB = 1024           # cap on the total unpacked size of one archive
MAX_MEMBERS = 50000
MAX_LINE = 65536                # longer lines are cut (the rest is skipped)
MAX_READ_BYTES = 512 << 20      # per file read cap
TOL_DEFAULT = 25.0              # percent
TIME_NOISE_US = 50              # timings that moved by less than this are noise
SMALL_FRAME_BYTES = 256 * 1024  # below this a handover time says nothing about a real frame
LOW_FRAME_BYTES = 3_500_000     # below 1280x720x4: extrapolate with care
REAL_FRAME_NOTE = "a 1280x720 frame is 3.7 MB, 2560x1440 is 14.7 MB"
HANDOVER_NOTE = ("The handover percentiles are upper edges of log2 buckets (a p50 of 2048 us means a median in [1024, 2048) us, clamped to "
                 "the maximum) and time the whole handover: B's wait, verification and queueing behind earlier records, not the copy. They "
                 "are not a transfer speed; the speed of each rung is the xfer_bench step (AFR_XFER_BENCH, exact percentiles).")

LINE_RE = re.compile(r"^(\d+) T(\d+)/(.*?) (INFO|WARN|WARNING|ERROR|DEBUG|TRACE|FATAL) ([A-Z][A-Z0-9_]*)(?: (.*))?$")
KV_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)=("[^"]*"|\S*)')
ROW_RE = re.compile(r"^(\S+)\s+(\S+)\s+(-?\d+)\s+(\d+)(?:\s+(.*))?$")
# Lines a stage script writes inside its step table that are not rows (run_stage3.sh after afr_alive).
STEP_INTERJECTION_RE = re.compile(r"^AFR ON TWO CARDS \(first check\): ")
# A step WDB_STAGE3_SKIP left out: its console line has no exit and no time ("[35/38] probe_p2p  SKIPPED  (skipped by WDB_STAGE3_SKIP)").
CONSOLE_SKIP_RE = re.compile(r"^\[(\d+)/(\d+)\]\s+(\S+)\s+SKIPPED\s+\((.*)\)\s*$")
KNOB_SKIP_NOTE = "skipped by WDB_STAGE3_SKIP"
CONSOLE_RE = re.compile(r"^\[(\d+)/(\d+)\]\s+(\S+)\s+(\S+)\s+\(exit (-?\d+), (\d+)s\)\s?(.*)$")
SIGNAL_LINE_RE = re.compile(r"line \d+: +\d+ +(Aborted|Segmentation fault|Bus error|Killed|Illegal instruction|Floating point exception|"
                            r"Terminated|Trace/breakpoint trap)\b")
SIGNAL_NAMES = {"Aborted": "SIGABRT", "Segmentation fault": "SIGSEGV", "Bus error": "SIGBUS", "Killed": "SIGKILL",
                "Illegal instruction": "SIGILL", "Floating point exception": "SIGFPE", "Terminated": "SIGTERM",
                "Trace/breakpoint trap": "SIGTRAP"}
SPECIAL_TAGS = ("MIRROR_ASSERT", "AFR_OFF", "MIRROR_B_DEGRADED", "MIRROR_B_LOST", "MIRROR_LEAK")
WANTED_PREFILTER = ("MIRROR_", "AFR_", " ERROR ", " FATAL ", "HUD_SWAPCHAIN", " WARN ")


class ArchiveRefused(Exception):
    pass


def kv(s):
    d = {}
    for k, v in KV_RE.findall(s or ""):
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = v[1:-1]
        d[k] = v
    return d


def num(v, default=0):
    try:
        return int(v, 0)
    except (TypeError, ValueError):
        try:
            return float(v)
        except (TypeError, ValueError):
            return default


# --------------------------------------------------------------------------------------------------------------------
# Untrusted input: safe file access and archive extraction
# --------------------------------------------------------------------------------------------------------------------

def is_regular(path):
    """True for a regular file that is not a symlink (never follows links)."""
    try:
        return stat.S_ISREG(os.lstat(path).st_mode)
    except OSError:
        return False


def read_lines(path, cap=MAX_READ_BYTES):
    """Yield the lines of a regular (non-symlink) file, bounded in line length and in total bytes. Missing files yield nothing."""
    if not is_regular(path):
        return
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    try:
        fd = os.open(path, flags)
    except OSError:
        return
    total = 0
    with os.fdopen(fd, "rb") as f:
        while total < cap:
            raw = f.readline(MAX_LINE)
            if not raw:
                break
            total += len(raw)
            if len(raw) >= MAX_LINE and not raw.endswith(b"\n"):
                while True:                      # drain the rest of an over-long line
                    rest = f.readline(MAX_LINE)
                    total += len(rest)
                    if not rest or rest.endswith(b"\n") or total >= cap:
                        break
            yield raw.decode("utf-8", "replace").rstrip("\r\n")


def read_text(path, cap=4 << 20):
    out, n = [], 0
    for ln in read_lines(path, cap):
        out.append(ln)
        n += 1
        if n > 200000:
            break
    return "\n".join(out)


def _check_member_name(name, is_zip=False):
    if not name or "\x00" in name:
        raise ArchiveRefused("member with an empty or NUL name")
    if "\\" in name:
        raise ArchiveRefused("member name with a backslash: %r" % name[:80])
    if name.startswith("/") or re.match(r"^[A-Za-z]:", name):
        raise ArchiveRefused("member with an absolute path: %r" % name[:80])
    parts = [p for p in name.split("/") if p not in ("", ".")]
    if ".." in parts:
        raise ArchiveRefused("member path contains '..': %r" % name[:80])
    return "/".join(parts)


class _Budget:
    def __init__(self, max_bytes):
        self.max_bytes, self.used, self.members = max_bytes, 0, 0

    def member(self):
        self.members += 1
        if self.members > MAX_MEMBERS:
            raise ArchiveRefused("more than %d members" % MAX_MEMBERS)

    def take(self, n):
        self.used += n
        if self.used > self.max_bytes:
            raise ArchiveRefused("unpacked size exceeds the %d MB cap" % (self.max_bytes >> 20))


def _dest_for(root, rel):
    dest = os.path.join(root, *rel.split("/"))
    real_root = os.path.realpath(root)
    if os.path.commonpath([real_root, os.path.realpath(os.path.dirname(dest))]) != real_root:
        raise ArchiveRefused("member would land outside the temporary directory: %r" % rel[:80])
    return dest


def _copy_bounded(src, dest, declared, budget):
    """Copy at most `declared` bytes (and never more than the global cap) into a new 0600 file."""
    os.makedirs(os.path.dirname(dest), mode=0o700, exist_ok=True)
    fd = os.open(dest, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, "O_NOFOLLOW", 0), 0o600)
    got = 0
    with os.fdopen(fd, "wb") as out:
        while True:
            chunk = src.read(min(1 << 20, max(declared - got, 0) + 1))
            if not chunk:
                break
            got += len(chunk)
            budget.take(len(chunk))
            if got > declared:
                raise ArchiveRefused("member is larger than its header says")
            out.write(chunk)


def extract_archive(path, dest_root, max_bytes):
    """Unpack a tar (any compression tarfile reads) or zip archive into dest_root, refusing hostile members. Returns dest_root."""
    budget = _Budget(max_bytes)
    if zipfile.is_zipfile(path):
        try:
            _extract_zip(path, dest_root, max_bytes, budget)
        except ArchiveRefused:
            raise
        except (zipfile.BadZipFile, zipfile.LargeZipFile, NotImplementedError, RuntimeError, EOFError, OSError, ValueError,
                zlib_error()) as e:
            raise ArchiveRefused("zip archive is damaged or unsupported: %s" % e)
        return dest_root
    return _extract_tar(path, dest_root, max_bytes, budget)


def _extract_zip(path, dest_root, max_bytes, budget):
    if True:
        with zipfile.ZipFile(path) as zf:
            for zi in zf.infolist():
                budget.member()
                rel = _check_member_name(zi.filename, True)
                mode = (zi.external_attr >> 16) & 0xFFFF
                kind = stat.S_IFMT(mode)
                if kind == stat.S_IFLNK:
                    raise ArchiveRefused("symbolic link member: %r" % zi.filename[:80])
                if kind and kind not in (stat.S_IFREG, stat.S_IFDIR):
                    raise ArchiveRefused("special file member: %r" % zi.filename[:80])
                if zi.file_size > max_bytes:
                    raise ArchiveRefused("member declares %d bytes" % zi.file_size)
                if zi.is_dir():
                    if rel:
                        os.makedirs(_dest_for(dest_root, rel), mode=0o700, exist_ok=True)
                    continue
                if not rel:
                    continue
                with zf.open(zi) as src:
                    _copy_bounded(src, _dest_for(dest_root, rel), zi.file_size, budget)


def _extract_tar(path, dest_root, max_bytes, budget):
    try:
        tf = tarfile.open(path, "r:*")
    except (tarfile.TarError, OSError, EOFError) as e:
        raise ArchiveRefused("not a readable tar or zip archive: %s" % e)
    with tf:
        try:
            for ti in tf:
                budget.member()
                rel = _check_member_name(ti.name)
                if ti.issym() or ti.islnk():
                    raise ArchiveRefused("link member: %r" % ti.name[:80])
                if ti.isdev() or ti.isfifo() or ti.ischr() or ti.isblk():
                    raise ArchiveRefused("device node or FIFO member: %r" % ti.name[:80])
                if ti.isdir():
                    if rel:
                        os.makedirs(_dest_for(dest_root, rel), mode=0o700, exist_ok=True)
                    continue
                if not ti.isreg():
                    raise ArchiveRefused("unsupported member type %r: %r" % (ti.type, ti.name[:80]))
                if ti.size > max_bytes:
                    raise ArchiveRefused("member declares %d bytes" % ti.size)
                if not rel:
                    continue
                src = tf.extractfile(ti)
                if src is None:
                    continue
                with src:
                    _copy_bounded(src, _dest_for(dest_root, rel), ti.size, budget)
        except (tarfile.TarError, EOFError, OSError, zlib_error()) as e:
            if isinstance(e, ArchiveRefused):
                raise
            raise ArchiveRefused("archive is damaged: %s" % e)
    return dest_root


def zlib_error():
    import zlib
    return zlib.error


def is_run_dir(d):
    try:
        names = os.listdir(d)
    except OSError:
        return False
    if "summary.txt" in names or "NEXT_STEPS.txt" in names:
        return True
    return any(n.startswith("step-") and n.endswith(".log") for n in names) or any(
        re.match(r"^stage\w*-console\.log$", n) for n in names)


def is_chaos_archive(d):
    """A standalone run_chaos.sh run directory (docs/TWOCARD_RUNBOOK.md section 7): its summary.txt starts 'WDB chaos summary' and has one
    verdict per ladder rung (step verdict secs reason), not the stage scripts' rows. Its steps are not stage steps: not read."""
    return read_text(os.path.join(d, "summary.txt"), 4096).startswith("WDB chaos summary")


def find_run_dirs(root, depth=3):
    """The run directories at or below root (not following symlinks)."""
    if is_run_dir(root):
        return [root]
    found = []
    if depth <= 0:
        return found
    try:
        entries = sorted(os.scandir(root), key=lambda e: e.name)
    except OSError:
        return found
    for e in entries:
        try:
            if e.is_dir(follow_symlinks=False):
                found += find_run_dirs(e.path, depth - 1)
        except OSError:
            pass
    return found


# --------------------------------------------------------------------------------------------------------------------
# Known-noise rules. Each is explicit and listed in the report together with how often it matched.
# --------------------------------------------------------------------------------------------------------------------

RULES = collections.OrderedDict([
    ("isolation_stub", "MIRROR_ISOLATE result=fallback reason=no_slot (the GOT isolation core is a stub) is expected and not an error by "
                       "itself: run_stage1.sh accepts fallback:no_slot. Detected from the layer lines, not from a date."),
    ("iso_icd_bringup_vk0", "KNOWN ISSUE, not by design: smoke_mirror_iso whose only failure is the exact pair 'ICD_BRINGUP FAIL WDB_GPU_A "
                            "matches no physical device vk=0' and 'FAIL: icd_bringup (iso) printed no result line (exit 1)', with the "
                            "isolation fallback logged, is shown as KNOWN-ISSUE (the run is at most PASS WITH WARNINGS). Any other "
                            "icd_bringup failure text or exit code stays FAIL."),
    ("chaos_report_only", "MIRROR_FALLBACK reason=chaos_report_only is logged at ERROR by design in the chaos report step (B differs from A, "
                          "report only, B does not execute)."),
    ("gpu_write_reclassified", "MIRROR_ASSERT shadow_gpu_write with reclassified=1 is expected: only WDB_TEST_MEM=shadow_cached sets it."),
    ("gpu_write_mem_shadow", "MIRROR_ASSERT shadow_gpu_write inside the mem_shadow test program is expected: those tests write shadowed "
                             "memory with the GPU on purpose to exercise the detector."),
    ("wb_fullcopy", "MIRROR_WB fallback=all_pages in a process whose dirty backend is fullcopy is expected: fullcopy has no dirty "
                    "tracking, every pass is an all-pages pass."),
    ("chaos_shared_queue_wait", "MIRROR_B_DEGRADED reason=chaos_shared_queue_wait in the ladder's mirror step (c2_mirror, TWOCARD_RUNBOOK.md "
                                "section 7, CHAOS_EXEC.md) is expected once per process: the timeline scenario waits on a semaphore across "
                                "two queues of one family, which a mismatched pair's B cannot do. A second one in the same process, or the "
                                "same reason in any other step, is not excused."),
    ("afr_off_one_card_game", "AFR_OFF reason=record_only in a manual game run directory is expected on a one-card machine "
                              "(NEXT_STEPS.txt of the Stage 2 kit says so)."),
])


class Finding:
    __slots__ = ("step", "tag", "level", "key", "text", "count", "rule", "proc")

    def __init__(self, step, tag, level, key, text, rule, proc):
        self.step, self.tag, self.level, self.key, self.text, self.rule, self.proc = step, tag, level, key, text, rule, proc
        self.count = 1

    def as_dict(self):
        return {"step": self.step, "tag": self.tag, "level": self.level, "count": self.count,
                "classification": ("expected:" + self.rule) if self.rule else "unexplained", "example": self.text}


def _normalise(s):
    s = re.sub(r"0x[0-9a-fA-F]+", "0xN", s)
    s = re.sub(r"\d+", "N", s)
    return s[:120]


def classify_finding(tag, level, rest, fields, ctx):
    """-> rule id or None. ctx: proc (program name), backend (dirty backend of the process), manual (manual game run dir)."""
    if tag == "MIRROR_ISOLATE" and fields.get("result") == "fallback" and fields.get("reason") == "no_slot" \
            and "stub" in (fields.get("detail") or ""):
        return "isolation_stub"
    if tag == "MIRROR_FALLBACK" and fields.get("reason") == "chaos_report_only":
        return "chaos_report_only"
    if tag == "MIRROR_ASSERT" and rest.startswith("shadow_gpu_write"):
        if fields.get("reclassified") == "1":
            return "gpu_write_reclassified"
        if ctx.get("proc") == "mem_shadow":
            return "gpu_write_mem_shadow"
    if tag == "MIRROR_WB" and fields.get("fallback") == "all_pages" and ctx.get("backend") == "fullcopy":
        return "wb_fullcopy"
    if tag == "AFR_OFF" and fields.get("reason") == "record_only" and ctx.get("manual"):
        return "afr_off_one_card_game"
    if tag == "MIRROR_B_DEGRADED" and fields.get("reason") == "chaos_shared_queue_wait" and ctx.get("step") in ("chaos_ladder", "c2_mirror") \
            and "c2" in re.split(r"[\\/]", ctx.get("path") or ""):
        ctx["shared_wait"] = ctx.get("shared_wait", 0) + 1
        if ctx["shared_wait"] == 1:        # documented: exactly one per process (the timeline scenario)
            return "chaos_shared_queue_wait"
    return None


# --------------------------------------------------------------------------------------------------------------------
# Layer log scanning
# --------------------------------------------------------------------------------------------------------------------

def proc_from_name(path):
    m = re.match(r"^layer-(.+)-(\d+)\.log$", os.path.basename(path))
    if m:
        return m.group(1)
    for i, ln in enumerate(read_lines(path, 1 << 16)):      # a differently named layer log: the first thread's name is the program
        mm = LINE_RE.match(ln)
        if mm:
            return mm.group(3)
        if i > 400:
            break
    return "?"


def looks_like_layer_log(path):
    for i, ln in enumerate(read_lines(path, 1 << 16)):
        if LINE_RE.match(ln):
            return True
        if i > 400:
            break
    return False


def scan_layer_log(path, step, manual):
    """One pass over a layer log -> dict of what the report needs. Never raises on garbage."""
    r = {"path": path, "proc": proc_from_name(path), "topology": None, "mem_init": None, "dirty": None, "mirror_stats": None,
         "afr_init": [], "afr_stats": None, "pack_stats": None, "bufw": None, "afr_off": [], "swapchains": [], "verify": collections.Counter(), "verify_bad": [],
         "frame_total_us": [], "xfer_bench": [],
         "findings": [], "warn": collections.Counter(), "degraded": [], "lines": 0, "hud_extents": [],
         "pt": [], "pace": None, "lat": None, "gate": None, "late": collections.Counter(), "xfer": None, "replay_probes": [], "xreplay_probes": [],
         "mem": None, "budget": None, "tolerated": [], "dep_sync": None, "audit": None,
         "gpu_select": None, "screen": None, "xfer_blocks": [], "pace_init": None,
         "vsync": []}
    ctx = {"proc": r["proc"], "backend": None, "manual": manual, "step": step, "path": path}
    for ln in read_lines(path):
        r["lines"] += 1
        if r["lines"] == 1:
            t0 = ln.split(" ", 1)[0]
            r["t0"] = int(t0) if t0.isdigit() else None  # the first record's monotonic time: the order of a step's processes
        if not any(p in ln for p in WANTED_PREFILTER):
            continue
        m = LINE_RE.match(ln)
        if not m:
            continue
        level, tag, rest = m.group(4), m.group(5), m.group(6) or ""
        if tag == "MIRROR_TOPOLOGY" and r["topology"] is None:
            r["topology"] = kv(rest)
        elif tag == "MIRROR_GPU_SELECT" and r["gpu_select"] is None:  # ruling 53: how=connected_display|boot_vga_discrete|... connectors=
            r["gpu_select"] = kv(rest)
        elif tag == "AFR_SCREEN":           # on-screen timing (WDB_AFR_SCREEN): the last line; wait_* appended
            r["screen"] = kv(rest)
        elif tag == "MIRROR_VSYNC" and " sc=0x" in " " + rest:  # ruling 55: one per swapchain creation (WDB_VSYNC)
            r["vsync"].append(kv(rest))
        elif tag == "AFR_XFER_BLOCKS":      # ruling 50 (a): a shared rung that blocks, passed over (skipped=1) or forced
            r["xfer_blocks"].append(kv(rest))
        elif tag == "MIRROR_ICD_DIAG" and rest.startswith("probe name=bda_replay "):
            r["replay_probes"].append(kv(rest))
        elif tag == "MIRROR_ICD_DIAG" and rest.startswith("probe name=bda_replay_x "):  # ruling 42 (WDB_TEST_XREPLAY=probe)
            r["xreplay_probes"].append(kv(rest))
        elif tag == "MIRROR_MEM" and " rebar_shared=" in rest or tag == "MIRROR_MEM" and " shadows_created=" in rest:
            r["mem"] = kv(rest)            # the last one: the pre-mortem counters are cumulative
        elif tag == "MIRROR_BUDGET" and r["budget"] is None:
            r["budget"] = kv(rest)
        elif tag == "MIRROR_ICD_TOLERATED":
            r["tolerated"].append(kv(rest).get("diff", rest[:80]))
        elif tag == "MIRROR_MEM_INIT" and r["mem_init"] is None:
            r["mem_init"] = kv(rest)
        elif tag == "MIRROR_DIRTY" and r["dirty"] is None:
            r["dirty"] = kv(rest)
            ctx["backend"] = r["dirty"].get("backend")
        elif tag == "MIRROR_STATS":
            r["mirror_stats"] = kv(rest)
        elif tag == "AFR_INIT":
            r["afr_init"].append(kv(rest))
        elif tag == "AFR_STATS":
            r["afr_stats"] = kv(rest)
        elif tag == "AFR_XFER_PACK_STATS":  # ruling 58 (WDB_AFR_XFER_PACK set): its own line after AFR_STATS
            r["pack_stats"] = kv(rest)
        elif tag == "AFR_BUFW":  # ruling 60: its own line after AFR_STATS (the last one: cumulative)
            r["bufw"] = kv(rest)
        elif tag == "AFR_PRESENT_THREAD":
            r["pt"].append(kv(rest))
        elif tag == "AFR_PACE":
            r["pace"] = kv(rest)
        elif tag == "AFR_PACE_INIT" and r["pace_init"] is None:  # ruling 51 appends phase= phase_site= phase_mover= phase_mode=
            r["pace_init"] = kv(rest)
        elif tag == "AFR_LAT":
            r["lat"] = kv(rest)
        elif tag == "AFR_GATE":
            r["gate"] = kv(rest)
        elif tag == "AFR_DEP_SYNC_TOTAL":   # Stage 2b P6 (first cut, then the second cut's appended counters)
            r["dep_sync"] = kv(rest)
        elif tag == "AFR_AUDIT_STATS":      # Stage 2b P6 audit
            r["audit"] = kv(rest)
        elif tag == "AFR_LATE_RESULT":
            r["late"][kv(rest).get("delivered_by", "?")] += 1
        elif tag == "AFR_XFER" and r["xfer"] is None:
            r["xfer"] = kv(rest)
        elif tag == "AFR_SWAPCHAIN":
            r["swapchains"].append(kv(rest))
        elif tag == "AFR_FRAME":
            f = kv(rest)
            if f.get("owner") == "b" and f.get("total_us", "").isdigit():
                r["frame_total_us"].append(int(f["total_us"]))
        elif tag == "AFR_XFER_BENCH":
            r["xfer_bench"].append(kv(rest))
        elif tag == "HUD_SWAPCHAIN":
            r["hud_extents"].append(kv(rest).get("extent", ""))
        elif tag == "AFR_VERIFY":
            res = kv(rest).get("result", "?")
            r["verify"][res] += 1
            if res != "ok" and len(r["verify_bad"]) < 3:
                r["verify_bad"].append(rest[:160])
        if tag == "AFR_OFF":
            r["afr_off"].append(kv(rest))
        if level in ("WARN", "WARNING"):
            if tag == "config" or ln.split(" ", 4)[-1].startswith("config:"):
                continue
            r["warn"][tag] += 1
        if level in ("ERROR", "FATAL") or tag in SPECIAL_TAGS:
            fields = kv(rest)
            if tag == "MIRROR_B_DEGRADED":
                r["degraded"].append(fields)
            rule = classify_finding(tag, level, rest, fields, ctx)
            key = (tag, fields.get("reason") or fields.get("fallback") or fields.get("result") or _normalise(rest), rule)
            r["findings"].append((key, tag, level, rest, rule))
    return r


def log_files(d):
    """Layer-format logs below d (not through symlinks)."""
    out = []
    for dp, dns, fns in os.walk(d, followlinks=False):
        dns[:] = sorted(x for x in dns if not os.path.islink(os.path.join(dp, x)))
        for fn in sorted(fns):
            full = os.path.join(dp, fn)
            if not fn.endswith(".log") or fn.startswith("wdb_smoke-") or not is_regular(full):
                continue
            # layer-<program>-<pid>.log, and other layer-format logs such as shadow_uffd/<flavour>/<backend>-<mode>.log
            if fn.startswith("layer-") or looks_like_layer_log(full):
                out.append(full)
    return out


# --------------------------------------------------------------------------------------------------------------------
# Step data
# --------------------------------------------------------------------------------------------------------------------

class Step:
    def __init__(self, name, status="?", exit_code=None, secs=None, note=""):
        self.name, self.status, self.exit, self.secs, self.note = name, status, exit_code, secs, note
        self.verdict = "?"
        self.reasons = []
        self.signals = []
        self.smoke = None
        self.shadow = None
        self.mirror = None
        self.afr = None
        self.findings = []
        self.caveats = []
        self.manual = False
        self.sub = False        # a second directory of a step (the full-size run of a transport step, ...): its own row, not counted as a step
        self.w2 = None          # Stage 2b statistics (analyse_w2)
        self.dirs = []
        self.rules_hit = collections.Counter()

    def metrics(self):
        m = {}
        if self.smoke:
            for k in ("pass", "fail", "skip"):
                m["smoke.%s" % k] = self.smoke["totals"][k]
        if self.afr:
            for k in ("frames", "frames_a", "frames_b", "handovers", "handover_fail", "verify_ok", "verify_mismatch",
                      "handover_us_p50", "handover_us_p99", "handover_us_max", "bytes_per_frame"):
                if self.afr.get(k) is not None:
                    m["afr.%s" % k] = self.afr[k]
        if self.mirror:
            for k in ("drops_unexpected", "drops_after_degrade", "degrade_events", "b_failures", "a_submits", "b_submits", "device_lost"):
                if self.mirror.get(k) is not None:
                    m["mirror.%s" % k] = self.mirror[k]
        if self.shadow:
            m["shadow.pass"], m["shadow.fail"] = self.shadow["pass"], self.shadow["fail"]
            for k in ("scan_us_max", "diff_us_max", "init_zero_us_max"):
                m["shadow.%s" % k] = self.shadow["worst"].get(k, {}).get("value", 0)
        m["findings.unexplained"] = sum(f.count for f in self.findings if not f.rule)
        m["findings.expected"] = sum(f.count for f in self.findings if f.rule)
        m["signals"] = len(self.signals)
        return m

    def as_dict(self):
        return {"name": self.name, "status": self.status, "exit": self.exit, "secs": self.secs, "verdict": self.verdict,
                "reasons": self.reasons, "signals": self.signals, "note": self.note, "smoke": self.smoke, "shadow": self.shadow,
                "mirror": self.mirror, "afr": self.afr, "stage2b": self.w2, "caveats": self.caveats, "metrics": self.metrics(),
                "findings": [f.as_dict() for f in self.findings]}


STEP_DIR_ALIASES = {
    "smoke_mirror_iso": ["smoke-iso", "icd_bringup-iso"],
    "afr_alive": ["smoke-afr-alive"],       # run_stage3.sh: run_afr_smoke afr-alive
    "chaos_knobs": ["layer-knobs"],         # kit_afr_steps.sh kit_step_knobs
}


def step_dirs(rundir, name):
    cands = [name, name.replace("_", "-")] + STEP_DIR_ALIASES.get(name, [])
    out = []
    for c in cands:
        p = os.path.join(rundir, c)
        if c not in [os.path.basename(x) for x in out] and os.path.isdir(p) and not os.path.islink(p):
            out.append(p)
    return out


# Directories a kit step writes besides its own (named after the step): reported as rows of their own, "<step> [<what>]", so that
# they are neither merged into the step (a verify run and a full-size run have nothing to average) nor mistaken for a game run.
SUB_DIRS = {
    "smoke_afr_tp_dmabuf": [("smoke-afr-tp-dmabuf-full", "full-size run")],
    "smoke_afr_tp_hostptr": [("smoke-afr-tp-hostptr-full", "full-size run")],
    "smoke_afr_tp_memcpy": [("smoke-afr-tp-memcpy-full", "full-size run")],
    "smoke_mirror_iso": [("smoke-iso-fullcopy", "fullcopy"), ("smoke-iso-uffd_sync", "uffd_sync"), ("smoke-iso-win", "windowed")],
    "dep_recon": [("dep-recon-mirror", "mirror"), ("dep-recon-owner-ab", "owner ab")],
    "vkcheck_host": [("vkcheck-abort", "abort controls")],
    "hud_pv": [("hud-fdinfo-smoke", "fdinfo smoke")],
    "xfer_bench": [("xfer-bench-cached", "cached exporter"), ("xfer-bench-wc", "write-combined exporter")],
}


def extent_mismatches(dirs):
    """SMOKE_EXTENT lines flagged MISMATCH in the wdb_smoke output of these directories."""
    out = []
    for d in dirs:
        for ln in read_lines(os.path.join(d, "stdout.txt")):
            if ln.startswith("SMOKE_EXTENT ") and " MISMATCH" in ln:
                f = kv(ln)
                out.append("%s asked %s, surface %s" % (f.get("scenario", "?"), f.get("requested", "?"), f.get("surface", "?")))
    return out


def parse_summary(text):
    """-> (header dict, rows list of dicts, sections dict title -> lines, stage name or None)."""
    header, rows, stage = {}, [], None
    in_table = False
    lines = text.split("\n")
    for ln in lines:
        m = re.match(r"^WDB Stage (\S+) summary", ln)
        if m:
            stage = "stage" + m.group(1).lower().replace("stage", "")
            continue
        if not in_table:
            if re.match(r"^step\s+status\s+exit\s+secs", ln):
                in_table = True
                continue
            m = re.match(r"^([A-Za-z_][\w ]*?):\s*(.*)$", ln)
            if m and m.group(1) not in header:
                header[m.group(1)] = m.group(2)
            continue
        m = ROW_RE.match(ln)
        if not m and STEP_INTERJECTION_RE.match(ln):
            # a line run_stage3.sh writes between two step rows ("AFR ON TWO CARDS (first check): ALIVE -- ..."): the table goes on
            # (kit 2616904: the rows after it, probe_p2p's SKIPPED row among them, were lost and the run read as INCOMPLETE)
            continue
        if not m:
            # the table ends at the first line that is not a row (a stage 0 summary has no blank line before its
            # "Display" block); the line itself may still be a header line such as "finished:"
            in_table = False
            m2 = re.match(r"^([A-Za-z_][\w ]*?):\s*(.*)$", ln)
            if m2 and m2.group(1) not in header:
                header[m2.group(1)] = m2.group(2)
            continue
        if m:
            rows.append({"name": m.group(1), "status": m.group(2), "exit": int(m.group(3)), "secs": int(m.group(4)),
                         "note": (m.group(5) or "").strip()})
    return header, rows, stage


DT_HEAD_RE = re.compile(r"^=== Decision table \((.*), mode (\w+)\) ===")
DT_ROW_RE = re.compile(r"^(.*?)\s+((?:r:)?(?:PASS|FAIL|WARN)|NOT RUN|INFO|SKIPPED|UNAVAILABLE)(?:\s+(.*))?$")
# Gates whose NOT RUN leaves a two-card run without its answer (run_stage3.sh decision_table).
DT_CORE = ("AFR alive on two cards", "cards on CPU lanes", "B's slot", "transfer route", "AFR verified exact", "AFR exec=owner")


def parse_decision_table(text):
    """The LAST '=== Decision table (..., mode X) ===' block of a stage3 summary -> (mode, [(gate, result, detail)]) or (None, [])."""
    mode, gates, on, hdr = None, [], False, False
    for ln in text.split("\n"):
        m = DT_HEAD_RE.match(ln)
        if m:
            mode, gates, on, hdr = m.group(2), [], True, False
            continue
        if not on:
            continue
        if not hdr:
            hdr = bool(re.match(r"^gate\s+result\s+detail", ln))
            continue
        if not ln.strip() or ln.startswith("==="):
            on = False
            continue
        r = DT_ROW_RE.match(ln)
        if r:
            gates.append((r.group(1).strip(), r.group(2), (r.group(3) or "").strip()))
    return mode, gates


def parse_console(text):
    rows, total = [], None
    for ln in text.split("\n"):
        m = CONSOLE_RE.match(ln)
        if m:
            total = int(m.group(2))
            rows.append({"name": m.group(3), "status": m.group(4), "exit": int(m.group(5)), "secs": int(m.group(6)),
                         "note": m.group(7).strip()})
            continue
        m = CONSOLE_SKIP_RE.match(ln)
        if m:
            total = int(m.group(2))
            rows.append({"name": m.group(3), "status": "SKIPPED", "exit": 77, "secs": 0, "note": m.group(4).strip()})
    return rows, total


SMOKE_SCEN_RE = re.compile(r'^SMOKE scenario=(\S+) result=(\S+)(?: reason=("[^"]*"|\S*))?')
SMOKE_RES_RE = re.compile(r"^SMOKE_RESULT pass=(\d+) fail=(\d+) skip=(\d+)")
SHADOW_RE = re.compile(r"^(\w+)\s+requested=(\S+)\s+exit=(-?\d+)\s+mode=(\S+)\s+backend=(\S+)\s+result=(\S+)(.*)$")


def scan_step_log(path):
    """step-<name>.log -> dict: fail_lines, skip_reason, smoke, shadow rows, signal lines, mangohud flag, iso evidence, machine bits."""
    r = {"fail_lines": [], "skip": None, "smoke_res": [0, 0, 0], "smoke_seen": False, "scen": [], "shadow": [], "signal_lines": [],
         "mangohud": False, "iso_stub": False, "icd_fail": [], "timeout": None, "mach": {}, "exists": is_regular(path)}
    mism = []
    cur = None
    dev_by_idx = {}
    for ln in read_lines(path):
        if ln.startswith("FAIL"):
            if len(r["fail_lines"]) < 12:
                r["fail_lines"].append(ln[:260])
            if cur is not None and len(cur["fail_lines"]) < 3 and ln.startswith("FAIL /"):
                cur["fail_lines"].append(ln[:200])
        elif ln.startswith("SKIP: "):
            r["skip"] = ln[6:].strip()
        if ln.startswith("ICD_BRINGUP FAIL") and len(r["icd_fail"]) < 6:
            r["icd_fail"].append(ln[:260])
        if "[MANGOHUD]" in ln:
            r["mangohud"] = True
        if "isolation fell back (reason=no_slot" in ln:
            r["iso_stub"] = True
        m = SIGNAL_LINE_RE.search(ln)
        if m:
            r["signal_lines"].append(m.group(1))
        if ln.startswith("  mismatch:"):
            if len(mism) < 2:
                mism.append(ln.strip()[:200])
            continue
        m = SMOKE_SCEN_RE.match(ln)
        if m:
            reason = (m.group(3) or "-").strip('"')
            if m.group(2) == "fail":
                r["scen"].append({"name": m.group(1), "result": "fail", "reason": reason, "mismatch": list(mism)})
            elif m.group(2) == "skip":
                r["scen"].append({"name": m.group(1), "result": "skip", "reason": reason, "mismatch": []})
            mism = []
            continue
        m = SMOKE_RES_RE.match(ln)
        if m:
            r["smoke_seen"] = True
            for i in range(3):
                r["smoke_res"][i] += int(m.group(i + 1))
            continue
        m = SHADOW_RE.match(ln)
        if m:
            f = kv(ln)
            f["flavour"] = m.group(1)
            f["fail_lines"] = []
            cur = f
            r["shadow"].append(f)
            continue
        # machine facts that only show up in step logs. vkcheck lists every device it enumerated: remember which one sits at which address
        mi = re.match(r'^device (\d+): name="([^"]*)"', ln)
        if mi:
            dev_by_idx[mi.group(1)] = mi.group(2)
        mi = re.match(r'^device (\d+): pci=([0-9a-fA-F:.]+)', ln)
        if mi and mi.group(1) in dev_by_idx:
            r["mach"].setdefault("device_pci", {})[dev_by_idx[mi.group(1)]] = mi.group(2).lower()
        for pat, key in ((r'^DIAG driver name="([^"]*)" info="([^"]*)"', "driver"), (r'^DIAG device name="([^"]*)"', "device"),
                         (r'^DIAG mesa=(\S+)', "mesa"), (r'^DIAG api instance=(\S+) device=(\S+)', "api"),
                         (r'^vkcheck: loader instance version (\S+)', "loader"),
                         (r'^device \d+: driver id=\S+ name="([^"]*)" info="([^"]*)"', "driver"),
                         (r'^device \d+: name="([^"]*)"', "device")):
            mm = re.match(pat, ln)
            if mm:
                if key == "api":
                    r["mach"].setdefault("api_instance", mm.group(1))
                    r["mach"].setdefault("api_device", mm.group(2))
                elif key == "driver":
                    r["mach"].setdefault(key, " ".join(mm.groups()))
                elif key == "device":
                    r["mach"].setdefault("devices", [])
                    if mm.group(1) not in r["mach"]["devices"]:
                        r["mach"]["devices"].append(mm.group(1))
                else:
                    r["mach"].setdefault(key, mm.group(1))
                break
    return r


def exit_signal(code):
    if code is not None and 128 < code < 192:
        try:
            return signal.Signals(code - 128).name
        except ValueError:
            return "signal %d" % (code - 128)
    return None


# --------------------------------------------------------------------------------------------------------------------
# Per-step analysis
# --------------------------------------------------------------------------------------------------------------------

def _sum(items, key):
    return sum(num(i.get(key), 0) for i in items if i is not None)


def forced_note(m):
    """", FORCED by ..." when B's execution was set by the kit's test knob (WDB_TEST_B_EXEC), not chosen by the layer."""
    f = m.get("b_exec_forced") or {}
    if not f:
        return ""
    return " (FORCED: b_exec=%s set by the kit's test knob WDB_TEST_B_EXEC in %d of %d processes, not chosen by the layer)" % (
        ",".join(sorted(f)), sum(f.values()), m.get("with_mirror", 0))


def analyse_mirror(logs):
    stats = [l["mirror_stats"] for l in logs if l["mirror_stats"]]
    topo = [l["topology"] for l in logs if l["topology"]]
    if not topo and not stats:
        return None
    m = {"processes": len(logs), "with_mirror": max(len(topo), len(stats))}
    m["topology"] = dict(collections.Counter(t.get("topology", "?") for t in topo))
    execs = collections.Counter()
    for l in logs:
        t, s = l["topology"], l["mirror_stats"]
        v = (s or {}).get("b_exec") or (t or {}).get("b_exec")
        if v:
            execs[v] += 1
    m["b_exec"] = dict(execs)
    # MIRROR_TOPOLOGY b_exec_forced: "auto" when the layer chose b_exec, else the value of the kit's test knob WDB_TEST_B_EXEC.
    forced = collections.Counter(t.get("b_exec_forced") for t in topo if t.get("b_exec_forced") not in (None, "", "auto", "-"))
    m["b_exec_forced"] = dict(forced)
    rungs = collections.Counter(t.get("host_rung", "?") for t in topo)
    m["host_rung"] = dict(rungs)
    m["host_rung_ceiling"] = dict(collections.Counter(l["mem_init"].get("host_rung_ceiling", "?") for l in logs if l["mem_init"]))
    m["dirty_backend"] = dict(collections.Counter(l["dirty"].get("backend", "?") for l in logs if l["dirty"]))
    m["b_state"] = dict(collections.Counter(s.get("b_state", "?") for s in stats))
    m["a_submits"], m["b_submits"] = _sum(stats, "a_submits"), _sum(stats, "b_submits")
    m["stat_procs"] = len(stats)                                             # processes whose log has a MIRROR_STATS line
    m["procs_no_stats"] = sum(1 for l in logs if l["topology"] and not l["mirror_stats"])  # mirror processes that ended before the first one
    active = [l for l in logs if l["mirror_stats"] and num(l["mirror_stats"].get("a_submits")) > 0]
    ran = [l for l in active if l["mirror_stats"].get("b_exec") == "full" and num(l["mirror_stats"].get("b_submits")) > 0]
    m["active_procs"], m["b_executed_procs"] = len(active), len(ran)
    if not stats:
        m["b_executed"] = "unknown"
    elif not active:
        m["b_executed"] = "no submits seen"
    elif len(ran) == len(active):
        m["b_executed"] = "yes (%d of %d submitting processes)" % (len(ran), len(active))
    elif ran:
        rec = sum(1 for l in active if l["mirror_stats"].get("b_exec") == "record_only")
        m["b_executed"] = "partly (ran in %d of %d submitting processes; %d record only%s)" % (
            len(ran), len(active), rec, "" if rec == len(active) - len(ran) else ", %d other" % (len(active) - len(ran) - rec))
    elif all(l["mirror_stats"].get("b_exec") == "record_only" for l in active):
        m["b_executed"] = "no (record only)"
    else:
        m["b_executed"] = "no (b_exec=full but B ran nothing)"
    drops = collections.Counter()
    for s in stats:
        for k, v in s.items():
            if k.startswith("drop_") and not k.startswith("drop_present_") and num(v) > 0:
                drops[k[5:]] += num(v)
    m["drops_total"] = _sum(stats, "drops_total")
    m["drops_by_reason"] = dict(drops)
    # Mirror mode drops every command on a presentation image on B by design (B has no swapchain): drop_present_image /
    # drop_present_scope count those, drops_unexpected the rest. An older layer has no split: everything counts as unexpected.
    m["drops_present"] = _sum(stats, "drop_present_image") + _sum(stats, "drop_present_scope")
    split = [s for s in stats if s.get("drops_unexpected") is not None]
    m["drops_unexpected"] = _sum(split, "drops_unexpected") + _sum([s for s in stats if s.get("drops_unexpected") is None], "drops_total")
    # drops_after_degrade (appended, kit-f): b_not_active / b_out_of_use once B was degraded, expected, already out of
    # drops_unexpected. An older layer has no field: those drops stay in drops_unexpected.
    m["drops_after_degrade"] = _sum(stats, "drops_after_degrade")
    m["degrade_events"] = _sum(stats, "degrade_events")
    # The one documented degrade (classify_finding: chaos_shared_queue_wait, the mismatched-pair ladder's c2) is expected, and so are
    # the drops that follow it in that process (drop_b_not_active: B is no longer active): neither is a warning nor an unexpected drop.
    exp_logs = [l for l in logs if any(f[4] == "chaos_shared_queue_wait" for f in l["findings"])]
    m["degrade_events_expected"] = len(exp_logs)
    m["degrade_events_unexpected"] = max(0, int(m["degrade_events"]) - len(exp_logs))
    m["degraded_lines_unexpected"] = max(0, sum(len(l["degraded"]) for l in logs) - len(exp_logs))
    after = 0
    for l in exp_logs:
        st = l["mirror_stats"] or {}
        if st.get("drops_after_degrade") is not None:
            continue  # this layer already took the drops after a degrade out of drops_unexpected (drops_after_degrade)
        after += min(int(num(st.get("drop_b_not_active"))), int(num(st.get("drops_unexpected"))) if st.get("drops_unexpected") is not None
                     else int(num(st.get("drops_total"))))
    m["drops_expected_after_degrade"] = after
    m["drops_unexpected"] = max(0, int(m["drops_unexpected"]) - after)
    m["b_failures"] = _sum(stats, "b_failures")
    m["device_lost"] = _sum(stats, "device_lost_a") + _sum(stats, "device_lost_b")
    m["degraded"] = [d.get("reason", "?") + "/" + d.get("what", "?") for l in logs for d in l["degraded"]][:6]
    m["vm_basis"] = dict(collections.Counter(t.get("vm_basis", "?") for t in topo))
    m["replay"] = analyse_replay(logs)
    # Pre-mortem fields (MIRROR_LOG_FORMAT.md): what each memory class really got, the shadow totals, the host-heap budget on two
    # cards and the identity differences B's gate tolerated. Absent (None / empty) with an older layer.
    mems = [l["mem"] for l in logs if l.get("mem")]
    m["mem_classes"] = ({k: int(_sum(mems, k)) for k in MEM_CLASS_KEYS} if mems else None)
    if mems:
        m["mem_classes"]["shadow_mib_hwm"] = int(max(num(x.get("shadow_mib_hwm")) for x in mems))
        m["mem_classes"]["init_zero_b_us_max"] = int(max(num(x.get("init_zero_b_us_max")) for x in mems))
    # Appended after the pre-mortem fields (w3-kitrun-fixes): the rung each process's upload allocations really got.
    m["host_rung_used"] = dict(collections.Counter(x["host_rung_used"] for x in mems if x.get("host_rung_used")))
    # MIRROR_STATS live= (w4-toggle-layer, last field): the WDB_LIVE switch; absent with an older layer.
    m["live"] = dict(collections.Counter(s["live"] for s in stats if s.get("live")))
    # Ruling 48: why the ceiling (host_rung_basis, e.g. hostptr_probe / dmabuf_serialises) and the upload allocations by what they got
    # (MIRROR_STATS upload_*, appended; None with an older layer). Ruling 53: which rule chose device A (MIRROR_GPU_SELECT how=).
    m["host_rung_basis"] = dict(collections.Counter(l["mem_init"].get("host_rung_basis", "?") for l in logs if l["mem_init"]))
    up = [s for s in stats if "upload_shadow_allocs" in s]
    m["upload"] = ({k: round(sum(float(num(s.get(k))) for s in up), 1) for k in UPLOAD_KEYS} if up else None)
    m["gpu_a_how"] = dict(collections.Counter(l["gpu_select"].get("how", "?") for l in logs if l.get("gpu_select")))
    m["pct_host"] = sorted({b.get("pct_host") for l in logs for b in [l.get("budget")] if b and b.get("pct_host")})
    m["tolerated"] = sorted({t for l in logs for t in l.get("tolerated", [])})
    return m


UPLOAD_KEYS = ("upload_dmabuf_allocs", "upload_dmabuf_mib", "upload_hostptr_allocs", "upload_hostptr_mib", "upload_hostptr_relaxed",
               "upload_shadow_allocs", "upload_shadow_mib")


def upload_cell(m):
    """Ruling 48 (c): upload allocations by what they got, summed over the step's processes; '' with an older layer."""
    u = (m or {}).get("upload")
    if not u:
        return ""
    return ("upload allocations: dma-buf %d (%.1f MiB), host pointer %d (%.1f MiB, relaxed %d), shadowed %d (%.1f MiB)" % (
        u["upload_dmabuf_allocs"], u["upload_dmabuf_mib"], u["upload_hostptr_allocs"], u["upload_hostptr_mib"],
        u["upload_hostptr_relaxed"], u["upload_shadow_allocs"], u["upload_shadow_mib"]))


MEM_CLASS_KEYS = ("rebar_shared", "rebar_shadowed", "rebar_fallbacks", "rebar_other", "host_shared", "host_shadowed",
                  "host_fallbacks", "host_other", "shadows_created", "shadow_created_mib")


def live_cell(live):
    """MIRROR_STATS / AFR_STATS live= (the WDB_LIVE switch): '' when every process was on (or the layer has no such field)."""
    if not live or set(live) == {"on"}:
        return ""
    return "WDB_LIVE switch: %s" % fmt_counter(live)


def mem_class_cell(m):
    """One line: rebar / host allocations by what they really got, and the shadow totals; '' with an older layer."""
    c = (m or {}).get("mem_classes")
    if not c:
        return ""
    return ("rebar shared/shadowed/fallbacks/other %d/%d/%d/%d; host %d/%d/%d/%d; shadows created %d (%d MiB, high water %d MiB); "
            "B zeroing max %d us" % tuple([c[k] for k in MEM_CLASS_KEYS] + [c["shadow_mib_hwm"], c["init_zero_b_us_max"]]))


def analyse_replay(logs):
    """The bda_replay probe lines (MIRROR_ICD_DIAG probe name=bda_replay, docs/MIRROR_LOG_FORMAT.md): which address-space answer the
    layer got. 'confirmed_shared' counts NVIDIA's answer (OUT_OF_DEVICE_MEMORY while A's block held the range, then B got exactly A's
    address once A freed it: one shared VA space); 'cached' counts devices that reused their process's first verdict. None without a
    probe line."""
    probes = [p for l in logs for p in l.get("replay_probes", [])]
    xprobes = [p for l in logs for p in l.get("xreplay_probes", [])]
    if not probes and not xprobes:
        return None
    notes = [(p.get("note") or "").strip('"') for p in probes]
    return {"lines": len(probes), "result": dict(collections.Counter(p.get("result", "?") for p in probes)),
            # ruling 42's cross-driver probe (bda_replay_x): its answers, counted apart from the same-driver probe's
            "xreplay": dict(collections.Counter(p.get("result", "?") for p in xprobes)),
            "confirmed_shared": sum(1 for n in notes if "one shared VA space" in n and "driver rule" not in n),
            # ruling 32: NVIDIA proprietary with one physical device is not probed (result no/not_probed, vm_basis=driver_rule)
            "driver_rule": sum(1 for p, n in zip(probes, notes) if str(p.get("result", "")).endswith("/not_probed") or "driver rule" in n),
            "cached": sum(1 for n in notes if n.startswith("cached from this process")),
            "plain_elsewhere": sum(1 for n in notes if "plain buffer on B's replayed memory lands elsewhere" in n)}


def replay_reading(rp):
    """One sentence on what the run's bda_replay answers mean."""
    res = rp["result"]
    if rp.get("driver_rule") and not rp["confirmed_shared"]:
        return ("one GPU virtual address space shared by A and B, by driver rule (ruling 32: NVIDIA's proprietary driver with one physical "
                "device; the probe is not run, so no 'NVRM: ... VA Space alloc failed' kernel line is expected from it)")
    if rp["confirmed_shared"]:
        return ("one GPU virtual address space shared by A and B, confirmed by the probe (the NVIDIA answer: VK_ERROR_OUT_OF_DEVICE_MEMORY "
                "while A's block held the range, then B landed exactly on A's address once A freed it). Each process logs one "
                "'NVRM: ... VA Space alloc failed' kernel line for it; that line is this probe, not a fault")
    if any(k.startswith("yes") for k in res) and not any(k.startswith("no") for k in res):
        return "separate address spaces: B can take A's buffer addresses (SameIso without isolation)"
    if any(k.startswith("no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS") for k in res):
        return "one shared address space (the RADV answer: B's replay at A's address is refused)"
    if rp["plain_elsewhere"]:
        return "not usable: a plain buffer on B's replayed memory lands elsewhere, so B would see other addresses than A"
    return "not decided by the probe (unknown is treated as shared)"


def speed_cell(a):
    """MB/s from exact times only: AFR_FRAME total_us median (n frames), else AFR_XFER_BENCH gbps; never a histogram edge."""
    if not a:
        return "-"
    if a.get("mb_per_s_frame") is not None:
        return "%s (median of %d AFR_FRAME)" % (a["mb_per_s_frame"], a.get("frame_total_us_n", 0))
    b = [x for x in a.get("xfer_bench", []) if x.get("gbps")]
    if b:
        return "bench " + ", ".join("%s %s %s GB/s" % (x.get("rung", "?"), x.get("extent", "?"), x.get("gbps")) for x in b[:3])
    return "-"


HANDOVER_EXTRA_KEYS = ("handover_diag_us_p50", "handover_diag_us_p99", "handover_diag_us_max", "handover_host_leg_us_p50",
                       "handover_host_leg_us_p99", "handover_host_leg_us_max", "stage2a_held_us_p50", "stage2a_held_us_p99",
                       "stage2a_held_us_max")


# AFR.md 12.9 (AFR_STATS, appended 2026-11-18): the deferred handover's legs, each averaged over the handovers its count names
# (handover_split: deferred handovers; handover_ts: those with B's GPU timestamps). B still rendering is not a handover cost; the
# transfer itself = B's copy-out + B's fence to A's copy-in submit + A's copy-in (own queue).
HANDOVER_SPLIT_KEYS = (("handover_us_avg", "handover_split"), ("handover_queued_us_avg", "handover_split"),
                       ("handover_b_render_us_avg", "handover_ts"), ("handover_b_copyout_us_avg", "handover_ts"),
                       ("handover_after_b_us_avg", "handover_split"), ("handover_copyin_us_avg", "handover_split"),
                       ("handover_xfer_us_avg", "handover_ts"))


def handover_split(stats):
    """{key: weighted average over the processes that logged it, or None; handover_split / handover_ts: sums or None}."""
    out = {}
    have = [s for s in stats if s.get("handover_split") is not None]
    for c in ("handover_split", "handover_ts"):
        out[c] = int(sum(num(s.get(c)) for s in have)) if have else None
    for k, c in HANDOVER_SPLIT_KEYS:
        w = [(num(s.get(k)), num(s.get(c))) for s in have if s.get(k) is not None]
        n = sum(x[1] for x in w)
        out[k] = round(sum(v * c_ for v, c_ in w) / n) if n else (0 if w else None)
    return out


PACK_CLIENTS = ("handover", "dep")


def pack_summary(stats):
    """Ruling 58 (AFR_XFER_PACK_STATS, docs/AFR.md 21): per client the sums over the processes (n, packed, raw and sent bytes), the
    ratio sent / raw and the GPU legs averaged over the transfers with timestamps; {} when no process logged the line."""
    if not stats:
        return {}
    out = {"knob": sorted({s.get("pack", "?") for s in stats})}
    for c in PACK_CLIENTS:
        g = lambda k, s: num(s.get("pack_%s_%s" % (c, k)))  # noqa: E731
        n = int(sum(g("n", s) for s in stats))
        raw, sent = sum(g("raw_bytes", s) for s in stats), sum(g("sent_bytes", s) for s in stats)
        legs = {}
        for leg, idx in (("out", 0), ("in", 1)):
            w = []
            for s in stats:
                ts = (s.get("pack_%s_ts" % c) or "0/0").split("/")
                cnt = num(ts[idx]) if len(ts) == 2 else 0
                w.append((g("%s_us_avg" % leg, s), cnt))
            tot = sum(x[1] for x in w)
            legs[leg] = round(sum(v * k for v, k in w) / tot) if tot else None
        why = collections.Counter()
        for s in stats:
            for part in (s.get("pack_%s_raw_why" % c) or "-").split(","):
                if ":" in part:
                    k, v = part.split(":", 1)
                    why[k] += int(num(v))
        out[c] = {"n": n, "packed": int(sum(g("packed", s) for s in stats)), "raw_bytes": int(raw), "sent_bytes": int(sent),
                  "ratio": round(sent / raw, 3) if raw else None, "out_us_avg": legs["out"], "in_us_avg": legs["in"], "raw_why": dict(why)}
    return out


def pack_cell(p):
    """'packed transfers (knob auto): handover ratio 0.561 (packed 300/300; GPU out/in avg 120/140 us), dep ...' or ''."""
    if not p:
        return ""
    parts = []
    for c in PACK_CLIENTS:
        x = p.get(c)
        if not x or not x["n"]:
            continue
        why = ",".join("%s:%d" % kv_ for kv_ in sorted(x["raw_why"].items())) or "-"
        parts.append("%s ratio %s (packed %d/%d; GPU out/in avg %s/%s us; raw why %s)" % (
            c, "-" if x["ratio"] is None else "%.3f" % x["ratio"], x["packed"], x["n"], "-" if x["out_us_avg"] is None else x["out_us_avg"],
            "-" if x["in_us_avg"] is None else x["in_us_avg"], why))
    return "packed transfers (WDB_AFR_XFER_PACK=%s): %s" % ("/".join(p["knob"]), "; ".join(parts) if parts else "no transfer")


BUFW_KEYS = ("cbs_submitted", "cbs_render", "cbs_owner_only", "cbs_both", "bufw_both", "bufw_only", "bufw_storage", "bufw_unreflected",
             "bufw_bda", "bufw_xfer", "frames")


def bufw_summary(stats):
    """Ruling 60 (AFR_BUFW, docs/AFR.md 5.4): the counts summed over the processes, the knob(s), and the share of render command
    buffers that ran on the owner only; {} when no process logged the line (an older layer)."""
    if not stats:
        return {}
    out = {"knob": sorted({s.get("bufwrite", "?") for s in stats})}
    for k in BUFW_KEYS:
        out[k] = int(sum(num(s.get(k)) for s in stats))
    out["owner_only_pct"] = round(100.0 * out["cbs_owner_only"] / out["cbs_render"], 1) if out["cbs_render"] else None
    out["render_per_frame"] = round(out["cbs_render"] / out["frames"], 1) if out["frames"] else None
    return out


def bufw_cell(b):
    """'render command buffers ... on the owner only ...; on both devices for a GPU buffer write ...' or '' without the line."""
    if not b:
        return ""
    pct = "-" if b["owner_only_pct"] is None else "%.1f%%" % b["owner_only_pct"]
    per = "-" if b["render_per_frame"] is None else "%.1f" % b["render_per_frame"]
    return ("buffer writes (WDB_AFR_BUFWRITE=%s): %d render command buffers (%s per frame), %d on the owner only (%s), %d on both devices; "
            "%d of them for a GPU buffer write, %d for that alone (storage %d, unreflected %d, bda %d, xfer %d)" % (
                "/".join(b["knob"]), b["cbs_render"], per, b["cbs_owner_only"], pct, b["cbs_both"], b["bufw_both"], b["bufw_only"],
                b["bufw_storage"], b["bufw_unreflected"], b["bufw_bda"], b["bufw_xfer"]))


def handover_extra_cell(a):
    """'diagnostics left out p50/p99/max ...; host leg ...; Stage 2a held ...; legs ...' for the fields the layer logged; '' if none."""
    out = []
    for key, label in (("handover_diag_us", "diagnostics left out of the handover"), ("handover_host_leg_us", "host leg"),
                       ("stage2a_held_us", "Stage 2a held A's queue")):
        v = [a.get("%s_%s" % (key, p)) for p in ("p50", "p99", "max")]
        if any(x is not None for x in v):
            out.append("%s p50/p99/max %s us" % (label, " / ".join("-" if x is None else str(x) for x in v)))
    if a.get("handover_split") is not None:
        g = lambda k: "-" if a.get(k) is None else str(a[k])  # noqa: E731
        out.append("legs (avg us over %s handovers, B timestamps on %s): total %s = queued %s + B still rendering %s + B copy-out %s "
                   "+ fence to copy-in %s; A copy-in %s; transfer itself %s" % (
                       a["handover_split"], g("handover_ts"), g("handover_us_avg"), g("handover_queued_us_avg"),
                       g("handover_b_render_us_avg"), g("handover_b_copyout_us_avg"), g("handover_after_b_us_avg"),
                       g("handover_copyin_us_avg"), g("handover_xfer_us_avg")))
    if a.get("pack"):
        out.append(pack_cell(a["pack"]))
    return "; ".join(out)


def scenario_names(paths_t0):
    """[(path, t0)] of one step's processes that presented frames -> {path: scenario} from the step's stdout.txt, or {}.
    wdb_smoke runs its scenarios in order, one forked child (one layer log) each: the k-th log by start time is the k-th
    `SMOKE scenario=<s> result=pass|fail` line. Counts that differ (a skipped scenario) give {} (named by process then)."""
    if not paths_t0 or any(t is None for _, t in paths_t0):
        return {}
    d = os.path.dirname(paths_t0[0][0])
    scen = [m.group(1) for ln in read_lines(os.path.join(d, "stdout.txt"))
            for m in [re.match(r"^SMOKE scenario=(\S+) result=(?:pass|fail)\b", ln)] if m]
    order = sorted(paths_t0, key=lambda x: (x[1], x[0]))
    return {p: n for (p, _), n in zip(order, scen)} if len(scen) == len(order) else {}


def per_process_legs(a):
    """[(name, legs dict)] for a step whose handovers were split in more than one process; [] otherwise."""
    pp = a.get("per_proc_split") or []
    if not pp:
        return []
    # every process that presented frames takes part in the order, not only those with handovers
    names = scenario_names(a.get("proc_t0") or [])
    return [(names.get(p) or "process %s" % os.path.basename(p), legs) for p, _, legs in pp]


def analyse_afr(logs):
    inits = [i for l in logs for i in l["afr_init"]]
    stats = [l["afr_stats"] for l in logs if l["afr_stats"]]
    if not inits and not stats:
        return None
    a = {"processes": len([l for l in logs if l["afr_init"] or l["afr_stats"]])}
    states = collections.Counter()
    reasons = collections.Counter()
    for l in logs:
        if not (l["afr_init"] or l["afr_stats"]):
            continue
        s = l["afr_stats"]
        if s:
            st, rs = s.get("state", "?"), s.get("off_reason", "none")
        else:
            st, rs = l["afr_init"][-1].get("state", "?"), l["afr_init"][-1].get("reason", "none")
        if l["afr_off"]:
            st, rs = "off", l["afr_off"][-1].get("reason", rs)
        states[st] += 1
        if st == "off":
            reasons[rs] += 1
    a["state_procs"] = dict(states)
    a["off_reasons"] = dict(reasons)
    a["state"] = "on" if list(states) == ["on"] else "off" if list(states) == ["off"] else "mixed"
    a["pattern"] = sorted({s.get("pattern", "?") for s in stats} or {i.get("pattern", "?") for i in inits})
    a["exec"] = sorted({s.get("exec", "?") for s in stats} or {i.get("exec", "?") for i in inits})
    a["handover"] = sorted({i.get("handover", "?") for i in inits})
    for k in ("frames", "frames_a", "frames_b", "handovers", "handover_fail", "handover_bytes", "verify_ok", "verify_mismatch",
              "owner_forced_a", "a_cbs_skipped", "b_cbs_skipped", "cbs_both", "cbs_b_incomplete"):
        a[k] = int(_sum(stats, k))
    for k in ("handover_us_p50", "handover_us_p99", "handover_us_max"):
        a[k] = int(max([num(s.get(k)) for s in stats] or [0]))
    # Pre-mortem 5, 7, 8 (AFR.md): the diagnostics left out of handover_us, the transport's host leg alone, and how long Stage 2a holds
    # A's queue in the application's present. Worst process; None when no process logged the field (an older layer).
    for k in HANDOVER_EXTRA_KEYS:
        v = [num(s.get(k)) for s in stats if s.get(k) is not None]
        a[k] = int(max(v)) if v else None
    a.update(handover_split(stats))  # AFR.md 12.9; None on a layer without the fields
    a["proc_t0"] = [(l["path"], l.get("t0")) for l in logs if l["afr_stats"] and num(l["afr_stats"].get("frames")) > 0]
    # The same legs per process when more than one process split handovers (smoke_afr_big_owner runs afr_fullsize, afr_gpuload and
    # afr_gamelike: their legs differ by an order of magnitude, and TWO_CARD_DAY row 11 reads afr_fullsize's alone).
    split_logs = [l for l in logs if l["afr_stats"] and num(l["afr_stats"].get("handover_split")) > 0]
    a["per_proc_split"] = [(l["path"], l.get("t0"), handover_split([l["afr_stats"]])) for l in split_logs] if len(split_logs) > 1 else []
    a["pack"] = pack_summary([l["pack_stats"] for l in logs if l.get("pack_stats")])  # ruling 58; {} when the knob was off
    a["bufw"] = bufw_summary([l["bufw"] for l in logs if l.get("bufw")])  # ruling 60; {} on an older layer
    n = a["handovers"]
    for k, src in (("wait_us_avg", "handover_wait_us_avg"), ("copy_us_avg", "handover_copy_us_avg")):
        a[k] = round(sum(num(s.get(src)) * num(s.get("handovers")) for s in stats) / n, 1) if n else 0
    a["bytes_per_frame"] = a["handover_bytes"] // n if n else None
    bpfs = sorted({num(s.get("handover_bytes")) // num(s.get("handovers")) for s in stats if num(s.get("handovers")) > 0})
    a["bytes_per_frame_range"] = [bpfs[0], bpfs[-1]] if bpfs else None
    ext = collections.Counter()
    for l in logs:
        for sc in l["swapchains"]:
            ext[sc.get("extent", "?")] += 1
    a["extents"] = dict(ext)
    vc = collections.Counter()
    bad = []
    for l in logs:
        vc.update(l["verify"])
        bad += l["verify_bad"]
    a["verify_enabled"] = any(num(i.get("verify")) for i in inits)
    a["verify_lines"] = dict(vc)
    a["verify_bad"] = bad[:3]
    a["afr_off_events"] = [o.get("reason", "?") for l in logs for o in l["afr_off"]][:6]
    bpf = a["bytes_per_frame"]
    # Transfer speed only from exact per-frame times: the median of AFR_FRAME total_us (DEBUG lines, owner=b), or the layer's own
    # AFR_XFER_BENCH. Never from handover_us_p50 / p99: those are histogram bucket edges (a lower bound on the speed, up to 2x low).
    tot = sorted(t for l in logs for t in l.get("frame_total_us", []))
    a["frame_total_us_n"] = len(tot)
    a["frame_total_us_p50"] = tot[(len(tot) - 1) // 2] if tot else None
    a["xfer_bench"] = [b for l in logs for b in l.get("xfer_bench", [])]
    a["mb_per_s_frame"] = None
    if bpf:
        mb = bpf / 1e6
        a["mb_per_frame"] = round(mb, 3)
        # No MB/s from the handover percentiles: they are upper edges of log2 buckets (2048 means [1024, 2048) us, clamped to the
        # maximum) and time the whole handover (B wait, verification, queueing behind earlier records), not the transfer. A frame
        # size over that edge would be a lower bound off by up to 2x and read as a link speed it is not (AFR.md section 13).
        if a["frame_total_us_p50"]:
            a["mb_per_s_frame"] = round(bpf / a["frame_total_us_p50"], 1)     # bytes per microsecond == MB (10^6 bytes) per second
        if bpf < SMALL_FRAME_BYTES:
            a["frame_warning"] = ("handover frame is %.3f MB: too small to mean anything. The time is fixed per-handover latency, "
                                  "not copy bandwidth; do not read these percentiles as a cost per real frame (%s)." % (mb, REAL_FRAME_NOTE))
        elif bpf < LOW_FRAME_BYTES:
            a["frame_warning"] = ("handover frame is %.2f MB, smaller than 1280x720 (3.7 MB): extrapolate to real frames with care (%s)."
                                  % (mb, REAL_FRAME_NOTE))
    elif n == 0 and states.get("on") and a["frames_b"] > 0:
        a["frame_warning"] = "no handover happened in this step, so there is no handover time or frame size to report."
    # Stage 2b P6 (docs/AFR.md 17 and 18): summed over the step's processes; None when no process logged the line.
    ds = [l["dep_sync"] for l in logs if l.get("dep_sync")]
    a["dep_sync"] = {k: int(_sum(ds, k)) for k in DEP_SYNC_SUM} if ds else None
    if ds:
        a["dep_sync"]["us_max"] = int(max(num(x.get("us_max")) for x in ds))
        a["dep_sync"]["rules"] = sorted(set(x.get("rule") for x in ds if x.get("rule")))
        a["dep_sync"]["waits"] = sorted(set(x.get("wait") for x in ds if x.get("wait")))  # ruling 57: cpu / gpu
        # ruling 67 (review R7), 67a: auto_radv_pair / auto_unverified_driver / auto_same_device (auto_two_devices before 67a) say why
        # WDB_AFR_DEPSYNC_WAIT=auto chose; they are not fallbacks
        a["dep_sync"]["wait_whys"] = sorted(set(x.get("wait_why") for x in ds
                                                if x.get("wait_why") not in (None, "none") and not str(x.get("wait_why")).startswith("auto_")))
        a["dep_sync"]["present_us_max"] = int(max(num(x.get("present_us_avg")) for x in ds))
    au = [l["audit"] for l in logs if l.get("audit")]
    a["audit"] = {k: int(_sum(au, k)) for k in AUDIT_SUM} if au else None
    # Rulings 46 / 50: the present queue and why (present_queue_why=auto_radv_nonblocking | auto_route_blocks | ...), the transport's
    # route with the blocking test (AFR_XFER two_phys / dmabuf_blocks / hostptr_blocks) and the rungs passed over (AFR_XFER_BLOCKS).
    a["present_queue"] = dict(collections.Counter("%s (%s)" % (i.get("present_queue", "?"), i.get("present_queue_why", "-"))
                                                  for i in inits if i.get("present_queue")))
    a["xfer_route"] = dict(collections.Counter(
        "rung=%s two_phys=%s dmabuf_blocks=%s hostptr_blocks=%s" % (x.get("rung", "?"), x.get("two_phys", "-"), x.get("dmabuf_blocks", "-"),
                                                                   x.get("hostptr_blocks", "-"))
        for l in logs for x in [l.get("xfer")] if x))
    a["xfer_blocks"] = dict(collections.Counter("%s skipped=%s" % (b.get("rung", "?"), b.get("skipped", "?"))
                                                for l in logs for b in l.get("xfer_blocks", [])))
    # On-screen timing (AFR_SCREEN, the last line per process): worst process for the alternation and the tail; wait_* summed.
    sc = [l["screen"] for l in logs if l.get("screen")]
    if sc:
        a["screen"] = {k: int(max(num(x.get(k)) for x in sc)) for k in SCREEN_MAX}
        a["screen"].update({k: int(_sum(sc, k)) for k in SCREEN_SUM})
        a["screen"]["procs"] = len(sc)
        a["screen"]["wait_err"] = sorted({x.get("wait_err") for x in sc if x.get("wait_err") not in (None, "", "0")})
        jd = [x for x in sc if x.get("anim_n") not in (None, "")]
        if jd:
            a["screen"]["judder"] = {k: int(max(num(x.get(k)) for x in jd)) for k in SCREEN_JUDDER_MAX}
    else:
        a["screen"] = None
    # WDB_VSYNC (ruling 55): "knob requested->used why" per swapchain creation, with the surface's modes
    a["vsync"] = dict(collections.Counter("%s %s->%s %s (surface: %s)" % (v.get("knob", "?"), v.get("requested", "?"), v.get("used", "?"),
                                                                          v.get("why", "?"), v.get("supported", "?"))
                                          for l in logs for v in l.get("vsync", [])))
    return a


SCREEN_MAX = ("alt_pm", "int_us_p50", "int_us_p95", "int_us_p99", "age_a_us_p50", "age_b_us_p50")
# Ruling 59 (judder, appended to AFR_SCREEN; docs/AFR.md 19.5): worst process, shown only when a line carried them (anim_n).
SCREEN_JUDDER_MAX = ("anim_err_us_p50", "anim_err_us_p95", "anim_err_us_p99", "anim_pm_p50", "anim_pm_p95", "lat_a_us_p50", "lat_a_us_p95",
                     "lat_b_us_p50", "lat_b_us_p95", "lat_ab_diff_us", "start_alt_pm")
SCREEN_SUM = ("released", "reported", "missed", "wait_timeouts", "wait_errors", "wait_retired")


def two_card_cells(a):
    """Lines for the present queue, the transport's route (ruling 50) and the on-screen timing; [] with an older layer."""
    out = []
    if a.get("present_queue"):
        out.append("present queue: %s" % fmt_counter(a["present_queue"]))
    if a.get("xfer_route"):
        out.append("transport: %s%s" % (fmt_counter(a["xfer_route"]),
                                         ("; passed over / forced (AFR_XFER_BLOCKS): %s" % fmt_counter(a["xfer_blocks"]))
                                         if a.get("xfer_blocks") else ""))
    if a.get("vsync"):
        out.append("present mode (MIRROR_VSYNC, knob requested->used why): %s" % fmt_counter(a["vsync"]))
    c = a.get("screen")
    if c:
        out.append("on screen (worst of %d processes): alternation %d per mille, interval us p50 / p95 / p99 %d / %d / %d, age A / B "
                   "us p50 %d / %d; released %d reported %d missed %d; present waits: timeouts %d errors %d%s retired %d" % (
                       c["procs"], c["alt_pm"], c["int_us_p50"], c["int_us_p95"], c["int_us_p99"], c["age_a_us_p50"], c["age_b_us_p50"],
                       c["released"], c["reported"], c["missed"], c["wait_timeouts"], c["wait_errors"],
                       (" (err %s)" % ",".join(c["wait_err"])) if c["wait_err"] else "", c["wait_retired"]))
        j = c.get("judder")
        if j:
            out.append("judder (worst of the processes; start = the previous present's return): animation error us p50 / p95 / p99 %d / %d / "
                       "%d (per mille of the mean interval p50 / p95 %d / %d), start-to-screen latency us A p50 / p95 %d / %d, B p50 / p95 "
                       "%d / %d, |mean A - mean B| %d us, start alternation %d per mille" % (
                           j["anim_err_us_p50"], j["anim_err_us_p95"], j["anim_err_us_p99"], j["anim_pm_p50"], j["anim_pm_p95"],
                           j["lat_a_us_p50"], j["lat_a_us_p95"], j["lat_b_us_p50"], j["lat_b_us_p95"], j["lat_ab_diff_us"], j["start_alt_pm"]))
    return out


# AFR_DEP_SYNC_TOTAL: the first cut's fields, then the second cut's (skip_current .. dropped; absent from an older layer: 0).
DEP_SYNC_SUM = ("tracked", "refused", "syncs", "images", "bytes", "fails", "skip_layout", "skip_cap", "skip_current", "syncs_none",
                "diverged", "candidates", "promotions", "promo_refused", "learning", "dropped",
                # rulings 41, 43, 44 (appended): blind and measure count processes; the rest are counters
                "blind", "sel_reads", "sel_conservative", "measure", "would_owner_changes", "would_syncs", "would_images", "would_bytes",
                "presented_skipped", "presented_saved_syncs", "presented_bytes_saved",
                # ruling 56 (appended): images the exact rule's proof left out, and those promoted after it broke
                "proof_left", "proof_promoted",
                # ruling 57 (appended): the overlapped copy (WDB_AFR_DEPSYNC_WAIT=gpu)
                "overlapped", "backpressure", "second_queue_waits", "ahead_n", "unsignalled", "fallback_syncs")
AUDIT_SUM = ("audits", "ok", "mismatch", "tolerated", "incomplete", "claim_broken", "images_compared", "refused_cap")


def p6_cells(a):
    """One line each for the P6 dependency sync and audit totals of a step; [] when neither ran."""
    out = []
    d = (a or {}).get("dep_sync")
    if d:
        out.append("dependency sync (AFR_DEP_SYNC_TOTAL): tracked %d, syncs %d, bytes %d, fails %d, max %d us; current skipped %d, "
                   "owner changes with nothing to copy %d, diverged %d; auto: candidates %d, promotions %d (refused %d), learning %d, "
                   "dropped %d" % (d["tracked"], d["syncs"], d["bytes"], d["fails"], d["us_max"], d["skip_current"], d["syncs_none"],
                                   d["diverged"], d["candidates"], d["promotions"], d["promo_refused"], d["learning"], d["dropped"]))
        if d.get("rules"):  # rulings 41, 43, 44
            out.append("dependency selection: rule %s, %d process(es) blind to descriptor reads; selected on a seen read %d, by the "
                       "conservative rule %d; presented images skipped %d (%d syncs, %d bytes saved)" % (
                           "/".join(d["rules"]), d["blind"], d["sel_reads"], d["sel_conservative"], d["presented_skipped"],
                           d["presented_saved_syncs"], d["presented_bytes_saved"]))
        if d.get("proof_left") or d.get("proof_promoted"):  # ruling 56
            out.append("dependency proof (rule exact): %d image(s) left out, %d promoted after the proof broke" % (
                d["proof_left"], d["proof_promoted"]))
        if "gpu" in d.get("waits", []) or d.get("wait_whys"):  # ruling 57
            out.append("dependency copy waited on the GPU (wait %s): %d of %d syncs overlapped, present part up to %d us on average, "
                       "back-pressure %d, second-queue waits %d, submits ahead of the copy %d, unsignalled %d, syncs that fell back to cpu %d%s" % (
                           "/".join(d["waits"]) or "-", d["overlapped"], d["syncs"], d["present_us_max"], d["backpressure"],
                           d["second_queue_waits"], d["ahead_n"], d["unsignalled"], d["fallback_syncs"],
                           (" (fell back: %s)" % ",".join(d["wait_whys"])) if d.get("wait_whys") else ""))
        if d.get("measure"):
            out.append("measure only (would sync): %d of %d owner changes, %d images, %d bytes" % (
                d["would_syncs"], d["would_owner_changes"], d["would_images"], d["would_bytes"]))
    u = (a or {}).get("audit")
    if u:
        out.append("dependency audit (AFR_AUDIT_STATS): %d audits, %d ok, %d mismatch, %d tolerated, %d incomplete, %d claim broken, "
                   "%d images compared" % (u["audits"], u["ok"], u["mismatch"], u["tolerated"], u["incomplete"], u["claim_broken"],
                                           u["images_compared"]))
    return out


W2_SUM = ("presents_stage2a", "presents_inline", "presents_deferred_b", "presents_deferred_a", "presents_stale", "present_blocked",
          "depth_overflow", "late_results", "acquire_polls", "drains", "b_submit_watch_trips", "pt_present_errors", "presents_not_deferrable",
          "xfer_cbs", "xfer_empty", "xfer_bad", "xfer_partial", "xfer_cmds", "a_cbs_xfer", "b_cbs_xfer", "cbs_xfer_partial", "cbs_xfer_full",
          "cbs_xfer_lost", "xfer_misuse", "xfer_channels", "xfer_channel_fail", "xfer_fallbacks", "xfer_bytes")
W2_MAX = ("pt_wait_b_us_p50", "pt_wait_b_us_p99", "pt_wait_b_us_max", "release_lat_us_p50", "release_lat_us_p99", "release_lat_us_max",
          "app_present_us_p50", "app_present_us_p99", "app_present_us_max", "aq_wait_app_us_p99", "aq_wait_app_us_max",
          "aq_wait_pt_us_p99", "aq_wait_pt_us_max", "drain_us_max", "xfer_host_us_avg")
PACE_SUM = ("releases", "held", "late", "runts", "img_held_a")
PACE_MAX = ("hold_us_p50", "hold_us_p99", "ft_us_p50", "ft_us_p95", "ft_us_p99", "alt_pm", "I_us", "svc_a_us", "svc_b_us",
            "hr_I_us", "hr_svc_a_us", "hr_svc_b_us", "hr_c_app_us", "img_ft_us_p95", "img_ft_us_max", "bimg_iv_us")
# hr_* (2026-11-18): the estimator as the last hard reset of a non-empty one found it. The gauges (I_us, svc_*, samples_*) are current, so
# the why=destroy line, written after the swapchain's destroy reset them, reads 0 there; hr_* keep what the pacer had learnt.
PACE_HR_SUM = ("hr_samples_a", "hr_samples_b", "img_n")
# img_* (wave 2): the cadence of the completed images on screen (img_alt_pm 0 = even); the GPU-bound step smoke_afr_gpuload meters.
PACE_IMG_MAX = ("img_ft_us_p50", "img_ft_us_p99", "img_alt_pm")
# AFR_GATE (P8 token site, appended fields): summed over the processes of a step.
GATE_SUM = ("decisions", "gated", "token_waits", "token_held", "token_warmup")
LAT_SUM = ("frames", "rec_a", "rec_b", "unready")
LAT_MAX = ("k2rel_a_us_p50", "k2rel_a_us_p99", "k2rel_b_us_p50", "k2rel_b_us_p99", "added_a_us_p50", "added_a_us_p99",
           "added_b_us_p50", "added_b_us_p99", "ahead_avg_pm")


PHASE_SUM = ("phase_samples", "phase_holds", "phase_holds_a", "phase_holds_b", "phase_held_us")


def phase_cell(pa):
    """Ruling 51's phase offset in the pacer cell; '' when the layer printed no phase fields."""
    p = (pa or {}).get("phase")
    if not p:
        return ""
    s = "; phase offset (ruling 51): phase=%s mode=%s mover=%s" % ("/".join(p["knob"]) or "-", "/".join(p["mode"]) or "-",
                                                                 "/".join(p["mover"]) or "-")
    if p["pm_p50"]:
        s += ", phase_pm_p50 %s, %d samples, phase_holds %d (A %d, B %d), phase_held_us %d, longest hold %d us" % (
            "/".join(str(x) for x in p["pm_p50"]), p["phase_samples"], p["phase_holds"], p["phase_holds_a"], p["phase_holds_b"],
            p["phase_held_us"], p["hold_us_max"])
    return s


def analyse_w2(logs):
    """Stage 2b statistics of one step from the last AFR_STATS / AFR_PACE / AFR_LAT of every process (None for a layer that has none)."""
    stats = [l["afr_stats"] for l in logs if l["afr_stats"] and "depth" in l["afr_stats"]]
    if not stats:
        return None
    w = {"depth": sorted({s.get("depth", "?") for s in stats}), "pt": sorted({s.get("pt", "?") for s in stats}),
         "transport": sorted({s.get("transport", "-") for s in stats}), "xfer": sorted({s.get("xfer", "-") for s in stats})}
    for k in W2_SUM:
        w[k] = int(_sum(stats, k))
    for k in W2_MAX:
        w[k] = int(max([num(s.get(k)) for s in stats] or [0]))
    h = [0, 0, 0, 0]
    for s in stats:
        parts = (s.get("depth_hist") or "").split("/")
        if len(parts) == 4:
            for i in range(4):
                h[i] += int(num(parts[i]))
    w["depth_hist"] = h
    pts = [p for l in logs for p in l["pt"]]
    w["pt_started"] = len([p for p in pts if p.get("state") == "started"])
    w["pt_stopped"] = len([p for p in pts if p.get("state") == "stopped"])
    w["pt_records_left"] = int(sum(num(p.get("records_left")) for p in pts if p.get("state") == "stopped"))
    w["pt_bad"] = len([p for p in pts if p.get("state") in ("stuck", "start_failed")])
    late = collections.Counter()
    for l in logs:
        late.update(l["late"])
    w["late_lines"] = dict(late)
    w["live"] = dict(collections.Counter(s["live"] for s in stats if s.get("live")))  # AFR_STATS live= (last field)
    pace = [l["pace"] for l in logs if l["pace"]]
    if pace:
        w["pace"] = {"mode": sorted({p.get("mode", "?") for p in pace})}
        for k in PACE_SUM:
            w["pace"][k] = int(_sum(pace, k))
        for k in PACE_MAX:
            w["pace"][k] = int(max([num(p.get(k)) for p in pace] or [0]))
        for k in PACE_HR_SUM:
            w["pace"][k] = int(_sum(pace, k))
        w["pace"]["has_hr"] = any("hr_I_us" in p for p in pace)
        for k in PACE_IMG_MAX:
            w["pace"][k] = int(max([num(p.get(k)) for p in pace] or [0]))
        w["pace"]["has_img"] = any("img_n" in p for p in pace)
        # Ruling 51 (WDB_AFR_PHASE, off by default): the knob and mode from AFR_PACE_INIT, the phase_* statistics from AFR_PACE
        # (summed; the completion phase's p50 the worst process's distance from the target). None with a layer without them.
        inits = [l["pace_init"] for l in logs if l.get("pace_init") and l["pace_init"].get("phase")]
        ph = [p for p in pace if "phase_pm_p50" in p]
        w["pace"]["phase"] = ({"knob": sorted({i.get("phase", "?") for i in inits}) or sorted({p.get("phase", "?") for p in ph}),
                               "mode": sorted({i.get("phase_mode", "?") for i in inits}),
                               "mover": sorted({i.get("phase_mover", "?") for i in inits}),
                               "pm_p50": sorted({int(num(p.get("phase_pm_p50"))) for p in ph}),
                               **{k: int(_sum(ph, k)) for k in PHASE_SUM},
                               "hold_us_max": int(max([num(p.get("phase_hold_us_max")) for p in ph] or [0]))}
                              if inits or ph else None)
    gate = [l["gate"] for l in logs if l.get("gate")]
    if gate:
        w["gate"] = {"site": sorted({p.get("site", "?") for p in gate}), "fend": sorted({p.get("fend", "-") for p in gate})}
        for k in GATE_SUM:
            w["gate"][k] = int(_sum(gate, k))
    lat = [l["lat"] for l in logs if l["lat"]]
    if lat:
        w["lat"] = {}
        for k in LAT_SUM:
            w["lat"][k] = int(_sum(lat, k))
        for k in LAT_MAX:
            w["lat"][k] = int(max([num(p.get(k)) for p in lat] or [0]))
    xf = [l["xfer"] for l in logs if l["xfer"]]
    if xf:
        w["xfer_line"] = {k: xf[0].get(k) for k in ("rung", "basis", "handle", "export_mem", "dmabuf", "hostptr")}
    return w


def degenerate_extents(logs):
    out = set()
    for l in logs:
        exts = list(l["hud_extents"]) + [s.get("extent", "") for s in l["swapchains"]]
        for e in exts:
            m = re.match(r"^(\d+)x(\d+)$", e or "")
            if m and (int(m.group(1)) < 16 or int(m.group(2)) < 16):
                out.add(e)
    return sorted(out)


def analyse_shadow(rows):
    if not rows:
        return None
    s = {"total": len(rows), "pass": 0, "fail": 0, "by_config": {}, "worst": {}, "failures": [], "flavours": {}}
    for f in rows:
        ok = f.get("result", "").startswith("PASS")
        s["pass" if ok else "fail"] += 1
        key = "%s %s" % (f["flavour"], f.get("requested", "?"))
        c = s["by_config"].setdefault(key, [0, 0])
        c[0 if ok else 1] += 1
        label = "%s %s -> %s %s" % (f["flavour"], f.get("requested", "?"), f.get("backend", "?"), f.get("mode", "?"))
        for k in ("scan_us", "diff_us", "init_zero_us_max"):
            if f.get(k) is None:
                continue
            v = num(f.get(k), 0)
            w = s["worst"].get(k + ("" if k.endswith("max") else "_max"))
            kk = k if k.endswith("max") else k + "_max"
            if w is None or v > w["value"]:
                s["worst"][kk] = {"value": v, "config": label}
        if not ok:
            why = f.get("result", "FAIL")
            if num(f.get("exit"), 0) > 128:
                why += " (%s)" % exit_signal(num(f.get("exit")))
            s["failures"].append({"config": label, "why": why, "lines": f.get("fail_lines", [])[:2]})
    return s


def analyse_smoke(sl, step):
    if not sl["smoke_seen"] and not sl["scen"]:
        return None
    p, f, k = sl["smoke_res"]
    sm = {"totals": {"pass": p, "fail": f, "skip": k}, "failed": [s for s in sl["scen"] if s["result"] == "fail"],
          "skipped": [s["name"] for s in sl["scen"] if s["result"] == "skip"]}
    return sm


def classify_step(step, sl, logs, run_ctx):
    """Fill step.verdict / reasons / signals / findings / caveats."""
    st = step.status
    base = {"ok": "OK", "FAIL": "FAIL", "SKIPPED": "SKIPPED", "TIMEOUT": "TIMEOUT", "INCOMPLETE": "INCOMPLETE",
            "manual": "OK", "CRASHED": "FAIL"}.get(st, "UNKNOWN")
    reasons = []
    sig = exit_signal(step.exit)
    # one event per death: the step's own exit, else the shadow matrix rows, else what the shell printed (the same deaths, seen twice)
    if sig:
        step.signals.append("%s (step exit %d)" % (sig, step.exit))
    for row in sl["shadow"]:
        e = num(row.get("exit"), 0)
        if e > 128:
            step.signals.append("%s: %s %s %s" % (exit_signal(e), row["flavour"], row.get("requested", "?"), row.get("mode", "?")))
    if not step.signals:
        for nm in sl["signal_lines"]:
            step.signals.append("%s (reported by the shell)" % SIGNAL_NAMES.get(nm, nm))
    if st == "CRASHED":
        reasons.append("the machine hung or rebooted, or the kit was killed, while this step ran (run_stage3.sh --finish / --resume marked it)")
    if base == "TIMEOUT":
        reasons.append("hit the step time limit (exit %s)" % step.exit)
    elif base == "SKIPPED":
        reasons.append("skipped: %s" % (sl["skip"] or step.note or "no reason logged"))
    elif base == "UNKNOWN":
        reasons.append("unrecognised step status %r (exit %s): treated as a failure to be safe" % (st, step.exit))
    if base in ("FAIL", "UNKNOWN"):
        if step.smoke and step.smoke["failed"]:
            for s in step.smoke["failed"]:
                extra = ("; " + s["mismatch"][0].replace("mismatch:", "").strip()) if s["mismatch"] else ""
                reasons.append("scenario %s failed: %s%s" % (s["name"], s["reason"], extra))
        if step.shadow and step.shadow["failures"]:
            f = step.shadow["failures"]
            reasons.append("shadow matrix: %d of %d configurations failed (e.g. %s: %s)" % (
                step.shadow["fail"], step.shadow["total"], f[0]["config"], f[0]["why"]))
        for fl in sl["fail_lines"]:
            if not any(fl[:60] in r for r in reasons):
                reasons.append(fl)
        if sig:
            reasons.insert(0, "died with %s (exit %d)" % (sig, step.exit))
        if not reasons:
            note = step.note or ""
            reasons.append(("no reason in the log" if re.match(r"^\d{6,} T\d+/", note) or not note else note)[:240])
    if sl["mangohud"] and step.signals and sig:
        reasons.append("known cause: MangoHud exit-time abort (DESIGN.md: MangoHud 0.8.4 crashes at exit in its amdgpu thread); "
                       "kits built after commit ad78c96 run the kit's own programs without MangoHud, so this run used an older kit "
                       "or MangoHud was loaded some other way")
    # findings from the layer logs of this step
    groups = collections.OrderedDict()
    for l in logs:
        for key, tag, level, rest, rule in l["findings"]:
            gk = (step.name,) + key
            g = groups.get(gk)
            if g is None:
                groups[gk] = Finding(step.name, tag, level, key, rest[:240], rule, l["proc"])
            else:
                g.count += 1
    step.findings = list(groups.values())
    for f in step.findings:
        if f.rule:
            step.rules_hit[f.rule] += f.count
    # smoke_mirror_iso: the one known kit issue (see the iso_icd_bringup_vk0 rule); anything else stays FAIL
    iso_evidence = sl["iso_stub"] or any(f.rule == "isolation_stub" for f in step.findings)
    if base == "FAIL" and iso_evidence and step.name == "smoke_mirror_iso" and step.exit == 1 \
            and not (step.smoke and step.smoke["failed"]):
        known_fail = re.compile(r"^FAIL: icd_bringup \(iso\) printed no result line \(exit 1\)$")
        known_icd = "ICD_BRINGUP FAIL WDB_GPU_A matches no physical device vk=0"
        others = [fl for fl in sl["fail_lines"] if not known_fail.match(fl.strip())]
        icd_ok = sl["icd_fail"] and all(l.strip() == known_icd for l in sl["icd_fail"])
        has_known = any(known_fail.match(fl.strip()) for fl in sl["fail_lines"])
        if not others and icd_ok and has_known and not step.signals:
            base = "KNOWN-ISSUE"
            step.rules_hit["iso_icd_bringup_vk0"] += 1
            reasons = ["known issue, not by design (run_stage1.sh accepts fallback:no_slot): icd_bringup -iso enumerated no device. "
                       "Logged: %s; FAIL: icd_bringup (iso) printed no result line (exit 1)" % sl["icd_fail"][0]]
    unexplained = [f for f in step.findings if not f.rule]
    if base == "OK" and (unexplained or step.signals):
        base = "WARN"
        if unexplained:
            reasons.append("%d unexplained ERROR/assert line(s): %s" % (sum(f.count for f in unexplained),
                                                                         ", ".join(sorted({f.tag for f in unexplained}))))
        if step.signals:
            reasons.append("%d signal death(s) inside an ok step: %s" % (len(step.signals), "; ".join(step.signals[:2])))
    if base == "OK" and step.afr and step.afr["state"] != "on" and not step.manual:
        base = "WARN"
        reasons.append("AFR state %s (%s)" % (step.afr["state"], ", ".join(sorted(step.afr["off_reasons"])) or "no reason logged"))
    if base == "OK" and step.afr and (step.afr["handover_fail"] or step.afr["verify_mismatch"]):
        base = "WARN"
        reasons.append("handover_fail=%d verify_mismatch=%d on a step that reported ok" % (step.afr["handover_fail"], step.afr["verify_mismatch"]))
    if base == "OK" and step.mirror and (step.mirror["degrade_events_unexpected"] or step.mirror["degraded_lines_unexpected"]):
        base = "WARN"
        reasons.append("B degraded (%d event(s)) on a step that reported ok" % max(step.mirror["degrade_events_unexpected"],
                                                                                 step.mirror["degraded_lines_unexpected"]))
    if step.afr and step.afr.get("frame_warning"):
        step.caveats.append(step.afr["frame_warning"])
    w2 = step.w2
    if w2 and base == "OK":
        if w2["pt_records_left"] or w2["pt_bad"] or w2["b_submit_watch_trips"] or w2["pt_present_errors"]:
            base = "WARN"
            reasons.append("present thread: records_left=%d stuck/start_failed=%d b_submit_watch_trips=%d pt_present_errors=%d on a step that "
                           "reported ok" % (w2["pt_records_left"], w2["pt_bad"], w2["b_submit_watch_trips"], w2["pt_present_errors"]))
        if w2["xfer_bad"] or w2["xfer_misuse"] or w2["xfer_channel_fail"]:
            base = "WARN"
            reasons.append("xfer_bad=%d xfer_misuse=%d xfer_channel_fail=%d on a step that reported ok" % (
                w2["xfer_bad"], w2["xfer_misuse"], w2["xfer_channel_fail"]))
    mism = extent_mismatches([os.path.join(run_ctx.dir, d) for d in step.dirs])
    if mism:
        step.caveats.append("THE SURFACE DID NOT GIVE THE REQUESTED SIZE (%s): every handover figure of this step is for a smaller or "
                            "odd-shaped frame" % "; ".join(sorted(set(mism))[:3]))
    deg = degenerate_extents(logs)
    if deg:
        step.caveats.append("degenerate swapchain extent(s) %s: a window this thin renders almost nothing, so timings from it say "
                            "nothing about a real frame" % ", ".join(deg))
    step.verdict = base
    step.reasons = reasons[:8]


def base_status_verdict(status):
    return {"SKIPPED": "SKIPPED", "TIMEOUT": "TIMEOUT", "INCOMPLETE": "INCOMPLETE"}.get(status, "UNKNOWN")


def build_run(rundir, label, source):
    """Parse one run directory into a dict-like Run."""
    run = Run(rundir, label, source)
    stext = read_text(os.path.join(rundir, "summary.txt"))
    header, rows, stage = parse_summary(stext) if stext else ({}, [], None)
    console = ""
    for fn in sorted(os.listdir(rundir)):
        if re.match(r"^stage\w*-console\.log$", fn):
            console = read_text(os.path.join(rundir, fn))
            break
    crows, ctotal = parse_console(console) if console else ([], None)
    base = os.path.basename(rundir.rstrip("/"))
    m = re.match(r"^(stage\w+?)-(.+)-(\d{8})-(\d{6})$", base)
    if stage is None and m:
        stage = m.group(1)
    if stage is None and console:
        mm = re.match(r"^WDB Stage (\S+)", console)
        stage = "stage" + mm.group(1) if mm else None
    run.stage = stage or "unknown"
    run.header = header
    run.host = m.group(2) if m else None
    km = re.match(r"^wdb (\S+) built (\S+)(?: vulkan-headers (\S+))?", header.get("kit", ""))
    run.kit = {"version": km.group(1), "built": km.group(2), "vulkan_headers": km.group(3)} if km else {"raw": header.get("kit")}
    run.finished = header.get("finished")
    run.has_summary = bool(stext)
    run.dt_mode, run.gates = parse_decision_table(stext) if stext else (None, [])
    if stext:
        m = re.search(r"^CHAOS MODE SKIPPED: (.*)$", stext, re.M)
        run.chaos_off = m.group(1).strip() if m else None
        sec, on = [], False
        for ln in stext.split("\n"):
            if ln.startswith("On two identical cards (the second column set"):
                on = True
                continue
            if on:
                if not ln.strip() or ln.startswith("chaos gates exercised"):
                    break
                sec.append(ln.rstrip())
        run.chaos_second = sec
    # steps: summary rows first, then rows only in the console, then step logs with no row
    names = []
    rowmap = {}
    for r_ in rows:
        rowmap[r_["name"]] = r_
        names.append(r_["name"])
    for r_ in crows:
        if r_["name"] not in rowmap:
            rowmap[r_["name"]] = r_
            names.append(r_["name"])
    try:
        files = sorted(os.listdir(rundir))
    except OSError:
        files = []
    for fn in files:
        m2 = re.match(r"^step-(.+)\.log$", fn)
        if m2 and m2.group(1) not in rowmap:
            names.append(m2.group(1))
            rowmap[m2.group(1)] = {"name": m2.group(1), "status": "NO-ROW", "exit": None, "secs": None,
                                   "note": "step log without a summary row (the run stopped before this step finished?)"}
    run.expected_total = ctotal
    used_dirs = set()
    for nm in names:
        r_ = rowmap[nm]
        step = Step(nm, r_["status"], r_["exit"], r_["secs"], r_["note"])
        if r_["status"] == "NO-ROW":
            step.status = "INCOMPLETE"
        dirs = step_dirs(rundir, nm)
        step.dirs = [os.path.basename(d) for d in dirs]
        used_dirs.update(step.dirs)
        sl = scan_step_log(os.path.join(rundir, "step-%s.log" % nm))
        logs = [scan_layer_log(p, nm, False) for d in dirs for p in log_files(d)]
        run.machine_bits(sl["mach"])
        step.smoke = analyse_smoke(sl, step)
        rows_sh = sl["shadow"]
        for d in dirs:
            res = os.path.join(d, "results.txt")
            if is_regular(res):
                rs = []
                for ln in read_lines(res):
                    mm = SHADOW_RE.match(ln)
                    if mm:
                        f = kv(ln)
                        f["flavour"] = mm.group(1)
                        f["fail_lines"] = []
                        rs.append(f)
                if rs:
                    by = {(x["flavour"], x.get("requested"), x.get("mode")): x for x in rows_sh}
                    for x in rs:                       # keep the step log's FAIL detail lines
                        old = by.get((x["flavour"], x.get("requested"), x.get("mode")))
                        if old:
                            x["fail_lines"] = old["fail_lines"]
                    rows_sh = rs
        step.shadow = analyse_shadow(rows_sh)
        step.mirror = analyse_mirror(logs)
        step.afr = analyse_afr(logs)
        step.w2 = analyse_w2(logs)
        classify_step(step, sl, logs, run)
        run.steps.append(step)
        # directories of this step that have a row of their own
        for sd, what in SUB_DIRS.get(nm, []):
            full = os.path.join(rundir, sd)
            if not os.path.isdir(full) or os.path.islink(full):
                continue
            used_dirs.add(sd)
            paths = log_files(full)
            sub = Step("%s [%s]" % (nm, what), "ok" if r_["status"] in ("ok", "FAIL") else r_["status"], None, None, "")
            sub.sub = True
            sub.dirs = [sd]
            slogs = [scan_layer_log(p, sub.name, False) for p in paths]
            sub.mirror, sub.afr, sub.w2 = analyse_mirror(slogs), analyse_afr(slogs), analyse_w2(slogs)
            classify_step(sub, scan_step_log(os.devnull), slogs, run)
            if r_["status"] not in ("ok", "FAIL"):
                sub.verdict = base_status_verdict(r_["status"])
            elif sub.verdict == "OK" and not paths:
                sub.verdict = "OK"
            run.steps.append(sub)
    # manual game run directories with layer logs (e.g. d1-afr after --finish)
    try:
        subdirs = sorted(e.name for e in os.scandir(rundir) if e.is_dir(follow_symlinks=False))
    except OSError:
        subdirs = []
    for d in subdirs:
        if d in used_dirs or d in ("recon", "kernel", "layer-knobs"):
            continue
        full = os.path.join(rundir, d)
        paths = log_files(full)
        if not paths:
            continue
        step = Step("manual:" + d, "manual", None, None, "game / manual run directory")
        step.manual = True
        step.dirs = [d]
        logs = [scan_layer_log(p, step.name, True) for p in paths]
        step.mirror, step.afr = analyse_mirror(logs), analyse_afr(logs)
        classify_step(step, scan_step_log(os.devnull), logs, run)
        step.verdict = "OK" if step.verdict == "OK" else step.verdict
        run.steps.append(step)
    run.finish(files, rundir)
    return run


class Run:
    def __init__(self, rundir, label, source):
        self.dir, self.label, self.source = rundir, label, source
        self.steps = []
        self.mach = {}
        self.machine = {}
        self.notes = []
        self.stage = "unknown"
        self.header = {}
        self.kit = {}
        self.host = None
        self.finished = None
        self.has_summary = False
        self.dt_mode, self.gates = None, []
        self.chaos_off = None      # the reason a --chaos-pair run was skipped as a whole (the layer does not know chaos exec)
        self.chaos_second = []     # the second column set of a chaos decision table: what each gate needs on identical cards
        self.expected_total = None
        self.verdict = "?"
        self.verdict_line = ""
        self.user_notes = []
        self.drv = {}

    def machine_bits(self, bits):
        for k, v in bits.items():
            if k == "device_pci":
                self.mach.setdefault("device_pci", {}).update(v)
            elif k == "devices":
                cur = self.mach.setdefault("devices", [])
                cur += [d for d in v if d not in cur]
            else:
                self.mach.setdefault(k, v)

    def finish(self, files, rundir):
        self.machine = read_machine(rundir, self.header, self.mach)
        self.drv = driver_info(rundir, self.header, self.machine)
        if "notes.txt" in files:
            self.user_notes = [l[:200] for l in read_text(os.path.join(rundir, "notes.txt"), 64 << 10).split("\n") if l.strip()][:10]
        self.compute_verdict()

    def compute_verdict(self):
        c = collections.Counter(s.verdict for s in self.steps if not s.manual and not s.sub)
        problems = []
        if not self.has_summary:
            problems.append("no summary.txt")
        elif not self.finished:
            problems.append("summary has no 'finished:' line")
        if self.expected_total and len([s for s in self.steps if not s.manual and not s.sub]) < self.expected_total:
            problems.append("console announced %d steps, %d found" % (self.expected_total, len([s for s in self.steps if not s.manual and not s.sub])))
        if any(s.verdict == "INCOMPLETE" for s in self.steps):
            problems.append("a step log has no summary row")
        n = len([s for s in self.steps if not s.manual and not s.sub])
        bad = [s.name for s in self.steps if s.verdict in ("FAIL", "TIMEOUT")]
        warn = [s.name for s in self.steps if s.verdict == "WARN"]
        exp = [s.name for s in self.steps if s.verdict == "KNOWN-ISSUE"]
        unk = [s.name for s in self.steps if s.verdict == "UNKNOWN"]
        skipped = [s.name for s in self.steps if s.verdict == "SKIPPED"]
        okc = c.get("OK", 0) + c.get("WARN", 0)
        tail = []
        if exp:
            tail.append("%d known issue(s): %s" % (len(exp), ", ".join(exp)))
        if skipped:
            tail.append("%d skipped: %s" % (len(skipped), ", ".join(skipped)))
        if warn:
            tail.append("%d with warnings: %s" % (len(warn), ", ".join(warn)))
        if unk:
            bad = bad + unk
        if bad:
            self.verdict = "FAIL"
            head = "%d of %d steps failed (%s)" % (len(bad), n, ", ".join(bad))
        elif problems:
            self.verdict = "INCOMPLETE"
            head = "the run looks incomplete (%s); %d of %d steps ok" % ("; ".join(problems), okc, n)
        elif warn or exp:
            self.verdict = "PASS WITH WARNINGS"
            head = "all %d steps passed" % n if not exp and not skipped else "%d of %d steps ok" % (okc, n)
        else:
            self.verdict = "PASS"
            head = "all %d steps passed" % n if not exp and not skipped else "%d of %d steps ok" % (okc, n)
        if self.drv.get("xid"):
            tail.append("NVIDIA Xid reported by the driver (see the top of this report)")
            if self.verdict == "PASS":
                self.verdict = "PASS WITH WARNINGS"
        # A two-card run is judged by its decision table too (run_stage3.sh): the worst gate wins over the step verdicts.
        if self.gates and self.dt_mode == "dual":
            gf = [g for g, r, _ in self.gates if r == "FAIL"]
            gw = [g for g, r, _ in self.gates if r == "WARN"]
            gn = [g for g, r, _ in self.gates if r == "NOT RUN" and any(g.startswith(c) for c in DT_CORE)]
            # A core gate NOT RUN because its step was left out on purpose (WDB_STAGE3_SKIP, e.g. probe_p2p) is not a missing
            # result: it is said, not counted as an incomplete run.
            knob_skipped = [x.name for x in self.steps if x.verdict == "SKIPPED" and KNOB_SKIP_NOTE in (x.note or "")]
            gn_purpose = [g for g, r, d in self.gates if g in gn and knob_skipped and re.search(r"\bSKIPPED\b", d or "")]
            if gn_purpose:
                gn = [g for g in gn if g not in gn_purpose]
                tail.append("gate(s) NOT RUN on purpose (WDB_STAGE3_SKIP=%s): %s" % (",".join(knob_skipped), ", ".join(gn_purpose)))
                if self.verdict == "PASS" and not gn:
                    self.verdict = "PASS WITH WARNINGS"
            if gf:
                self.verdict = "FAIL"
                head = "decision table: %d gate(s) FAIL (%s); %s" % (len(gf), ", ".join(gf), head)
            elif gn and self.verdict in ("PASS", "PASS WITH WARNINGS"):
                self.verdict = "INCOMPLETE"
                head = "decision table: core gate(s) NOT RUN (%s); %s" % (", ".join(gn), head)
            elif gw and self.verdict == "PASS":
                self.verdict = "PASS WITH WARNINGS"
            if gw:
                tail.append("gate(s) WARN: %s" % ", ".join(gw))
        elif self.gates:
            tail.append("two-card gates NOT RUN (mode %s: not a two-card run)" % self.dt_mode)
        if self.dt_mode == "chaos" or (self.header.get("gpu_mode") or "").startswith("chaos"):
            self.chaos_verdict(bad, warn, tail)
            return
        self.verdict_line = "%s: %s%s" % (self.verdict, head, ("; " + "; ".join(tail)) if tail else "")

    def chaos_verdict(self, bad, warn, tail):
        """A --chaos-pair run (run_stage3.sh): a rehearsal on two different GPUs. Never PASS: the verdict names how many two-card gates
        the pair exercised (rows r:PASS / r:WARN / r:FAIL of the chaos decision table); what failed or warned is listed after it."""
        m = len(self.gates)
        n = len([1 for _, r, _ in self.gates if r.startswith("r:")])
        gf = [g for g, r, _ in self.gates if r == "r:FAIL"]
        gw = [g for g, r, _ in self.gates if r == "r:WARN"]
        self.verdict = "REHEARSAL ON A MISMATCHED PAIR"
        extra = []
        if self.chaos_off:
            extra.append("chaos mode skipped as a whole: %s" % self.chaos_off)
        if not self.gates:
            extra.append("no decision table in the run")
        if gf:
            extra.append("%d gate(s) r:FAIL (%s)" % (len(gf), ", ".join(gf)))
        if bad:
            extra.append("%d step(s) FAIL (%s)" % (len(bad), ", ".join(bad)))
        if gw or warn:
            extra.append("warnings: %s" % ", ".join(gw + warn))
        extra.append("never a PASS: the gates that need two identical cards are not judged")
        self.verdict_line = "%s: %d of %d two-card gates exercised; %s" % (self.verdict, n, m, "; ".join(extra + [t for t in tail if t not in extra]))

    def as_dict(self):
        return {"label": self.label, "source": self.source, "stage": self.stage, "host": self.host, "kit": self.kit,
                "started": self.header.get("started"), "finished": self.finished, "verdict": self.verdict,
                "verdict_line": self.verdict_line, "machine": self.machine, "notes": self.user_notes, "driver": self.drv,
                "differences_from_radv": radv_differences(self)[0],
                "steps": [s.as_dict() for s in self.steps], "rules_hit": self.rules_hit()}

    def rules_hit(self):
        c = collections.Counter()
        for s in self.steps:
            c.update(s.rules_hit)
        return dict(c)


# --------------------------------------------------------------------------------------------------------------------
# Vendor, driver and the RADV reference
# --------------------------------------------------------------------------------------------------------------------

VENDOR_NAMES = {"amd": "AMD", "nvidia": "NVIDIA", "intel": "Intel"}
PCI_VENDOR = {"0x1002": "amd", "0x10de": "nvidia", "0x8086": "intel"}

# Verdicts per step of the one real run on an RX 9070 XT (RADV, Mesa 26.2.4, Manjaro). "archive": read from the archives
# stage1-tester-pc-20261117-133056 and stage2-tester-pc-20261117-132858 (kit 943407b; the earlier stage1-tester-pc-20261117-125000 is
# not used: its failures were fixed by the layer and the kit afterwards). "design": a step those archives predate (the Stage 2b
# steps) or that no archive has: the verdict the kit's own checks expect on RADV, the one every step of the kit is written to give.
# stage0 has no archive and stage3 (two cards) never ran: they have no reference.
RADV_REFERENCE_ARCHIVES = "stage1-tester-pc-20261117-133056 and stage2-tester-pc-20261117-132858 (kit 943407b, RX 9070 XT, RADV, Mesa 26.2.4)"
_OK = ("OK",)
RADV_REFERENCE = {
    "stage1": dict(
        [(n, (_OK, "archive")) for n in (
            "recon", "install", "vkcheck_host", "vkcheck_pv", "icd_bringup", "smoke_plain", "smoke_recon", "smoke_mirror", "smoke_mirror_full",
            "smoke_plain_win", "smoke_recon_win", "smoke_mirror_win", "smoke_mirror_full_win", "chaos_report", "vkcube_mirror", "shadow_uffd",
            "hud_fixtures", "hud_pv", "kernel")]
        + [("smoke_mirror_iso", (("OK", "KNOWN-ISSUE"), "archive: KNOWN-ISSUE (icd_bringup -iso enumerated no device, fallback no_slot)"))]),
    "stage2": dict(
        [(n, (_OK, "archive")) for n in (
            "recon", "install", "vkcheck", "smoke_afr_both", "smoke_afr_owner_ab", "smoke_afr_owner_b", "smoke_afr_owner_a",
            "smoke_afr_present_both", "smoke_afr_present_owner", "vkcube_afr", "kernel")]
        + [(n, (_OK, "design")) for n in (
            "layer_knobs", "present_probe", "window_check", "smoke_afr_fullsize_b", "smoke_afr_fullsize_ab", "smoke_afr_deferred_d2",
            "smoke_afr_deferred_d0", "smoke_afr_xfer", "smoke_afr_gpuload", "smoke_afr_tp_dmabuf", "smoke_afr_tp_hostptr", "smoke_afr_tp_memcpy",
            "smoke_afr_pq_app", "smoke_afr_pq_own", "xfer_probe", "xfer_select", "xfer_bench", "dep_recon", "smoke_afr_iso_both",
            "smoke_afr_iso_owner")]
        + [("smoke_mirror_iso", (("OK", "KNOWN-ISSUE"), "archive (stage1 run): KNOWN-ISSUE"))]),
}
# A difference whose reason says one of these is the driver being what it is, not a finding.
DRIVER_EXPECTED_RE = re.compile(r"RADV( / amdgpu)? specific|unavailable on this driver|no AMD device|RADV-specific|cross-driver pair: needs the chaos exec work")
# (the kit's own temporary, documented skip of chaos_report on a pair of different drivers: scripts/kit_gpus.sh chaos_pick_b)
# Ruling 62 (2026-11-20): the one-card isolation mode (WDB_TEST_ISOLATE=got) reset two machines; the kits skip its steps unless started
# with --with-isolation (scripts/kit_gpus.sh kit_iso_off_reason). Such a skip is expected on every driver, never a finding.
ISOLATION_OFF_RE = re.compile(r"isolation mode \(WDB_TEST_ISOLATE=got\) is off by default \(ruling 62")
# A skip the machine explains whatever the driver: no display, fewer than two display devices, a program or the sniper runtime absent.
MACHINE_SKIP_RE = re.compile(r"no (X )?display|fewer than two|[Nn]o discrete|needs a second|\bmissing\b|not found")


def classify_driver(driver_id, name):
    """VK_DRIVER_ID 1/2 AMD, 3 MESA_RADV, 4 NVIDIA_PROPRIETARY (Vulkan spec), else by driverName."""
    i = str(driver_id or "")
    n = (name or "").lower()
    if i == "3" or "MESA_RADV" in i or n.startswith("radv"):
        return "radv"
    if i == "4" or "NVIDIA" in i or n.startswith("nvidia"):
        return "nvidia"
    if i in ("1", "2") or "AMD_PROPRIETARY" in i or "AMD_OPEN_SOURCE" in i or n.startswith(("amd open-source", "amd proprietary", "amdvlk")):
        return "amdvlk"
    return "other" if (i or n) else "unknown"


def read_facts(rundir):
    """facts.txt (key=value lines, the kit writes the driver fact there) -> dict, the last value of a key wins."""
    d = {}
    for ln in read_lines(os.path.join(rundir, "facts.txt")):
        m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$", ln)
        if m:
            d[m.group(1)] = m.group(2).strip()
    return d


def driver_info(rundir, header, machine):
    """What the report says about vendor and driver: facts.txt of the kit, else the summary header, else what the logs show."""
    f = read_facts(rundir)
    info = {"vendor": None, "driver": None, "version": None, "source": None, "driver_name": None, "kernel_driver": None,
            "nvidia_modules": None, "nvidia_smi": None, "nvidia_proc": None, "xid": []}
    if f.get("gpu_driver"):
        info.update(vendor=f.get("gpu_vendor") if f.get("gpu_vendor") not in (None, "-") else None, driver=f["gpu_driver"],
                    version=f.get("gpu_driver_version"), source="kit fact: " + f.get("gpu_driver_source", "?"),
                    driver_name=f.get("gpu_driver_name"), kernel_driver=f.get("gpu_kernel_driver"))
    elif header.get("vulkan_driver"):
        m = re.match(r"^(\S+) \(source: (.*?); driverID (\S+), driverName \"(.*?)\", kernel driver (\S+)\)", header["vulkan_driver"])
        if m:
            info.update(driver=m.group(1), source="kit fact: " + m.group(2), driver_name=m.group(4), kernel_driver=m.group(5))
        else:
            info.update(driver=header["vulkan_driver"].split(" ")[0], source="summary.txt")
        info["vendor"] = header.get("gpu_vendor")
        info["version"] = header.get("driver_version")
    else:
        # an archive from before the driver fact: the step logs have the vkcheck / DIAG driver line
        drv = machine.get("driver") or ""
        name = drv.split(" ")[0] if drv else ""
        info["driver"] = classify_driver("", name) if drv else "unknown"
        info["driver_name"] = name or None
        info["version"] = " ".join(drv.split(" ")[1:]) or None
        info["source"] = "the step logs (this archive has no driver fact)"
    if not info["vendor"] or info["vendor"] == "-":
        v = None
        for g in machine.get("gpus", []) or []:
            if g.get("role", "").startswith("A") or v is None:
                v = PCI_VENDOR.get((g.get("vendor") or "").lower(), v)
        if not v:
            dev = " ".join(machine.get("vulkan_devices", [])).lower()
            v = "nvidia" if "nvidia" in dev else "amd" if ("amd" in dev or "radeon" in dev) else "intel" if "intel" in dev else None
        if not v and info["driver"] in ("radv", "amdvlk"):
            v = "amd"
        if not v and info["driver"] == "nvidia":
            v = "nvidia"
        info["vendor"] = v
    info["nvidia_modules"] = f.get("nvidia_kernel_modules") or header.get("nvidia_kernel_modules")
    info["nvidia_smi"] = f.get("nvidia_smi") or header.get("nvidia_smi")
    info["nvidia_proc"] = f.get("nvidia_proc_version")
    stext = read_text(os.path.join(rundir, "summary.txt"), 4 << 20)
    info["xid"] = [ln.strip() for ln in stext.split("\n") if ln.startswith("!!! NVIDIA Xid")][:3]
    return info


def driver_line(info):
    v = VENDOR_NAMES.get(info.get("vendor") or "", info.get("vendor") or "unknown vendor")
    ver = (" " + info["version"]) if info.get("version") and info["version"] != "-" else ""
    extra = []
    if info.get("driver_name") and info["driver_name"] != "-":
        extra.append("Vulkan driverName \"%s\"" % info["driver_name"])
    if info.get("kernel_driver") and info["kernel_driver"] != "-":
        extra.append("kernel driver %s" % info["kernel_driver"])
    if info.get("nvidia_modules"):
        extra.append("%s kernel modules" % info["nvidia_modules"])
    extra.append("from %s" % (info.get("source") or "?"))
    return "%s, driver %s%s (%s)" % (v, info.get("driver") or "unknown", ver, "; ".join(extra))


def radv_differences(run):
    """-> (rows, same, no_reference, missing). rows: dicts for the steps whose verdict differs from the RADV reference of this stage;
    missing: reference steps this run has no row for (an older kit, or the run stopped early)."""
    ref = RADV_REFERENCE.get(run.stage)
    rows, same, none, missing = [], 0, [], []
    if ref is None:
        return rows, same, [s.name for s in run.steps if not s.manual and not s.sub], missing
    seen = set()
    for s in run.steps:
        if s.manual or s.sub:
            continue
        seen.add(s.name)
        r = ref.get(s.name)
        if r is None:
            none.append(s.name)
            continue
        if s.verdict in r[0]:
            same += 1
            continue
        why = s.reasons[0] if s.reasons else (s.note or "")
        rows.append({"step": s.name, "radv": " or ".join(r[0]), "this": s.verdict, "why": why, "source": r[1],
                     "kind": ("skipped on purpose (WDB_STAGE3_SKIP)" if (s.verdict == "SKIPPED" and KNOB_SKIP_NOTE in why) else
                              "expected: isolation off (ruling 62)" if (s.verdict == "SKIPPED" and ISOLATION_OFF_RE.search(why)) else
                              "expected on this driver" if (s.verdict == "SKIPPED" and DRIVER_EXPECTED_RE.search(why)) else
                              "skipped on this machine" if (s.verdict == "SKIPPED" and MACHINE_SKIP_RE.search(why)) else "REVIEW")})
    missing = [n for n in ref if n not in seen]
    return rows, same, none, missing


# --------------------------------------------------------------------------------------------------------------------
# Machine facts
# --------------------------------------------------------------------------------------------------------------------

def recon_sections(text):
    secs, cur = {}, None
    for ln in text.split("\n"):
        m = re.match(r"^===== (.*?) =====$", ln)
        if m:
            cur = m.group(1)
            secs[cur] = []
        elif cur is not None:
            secs[cur].append(ln)
    return secs


SLOT_LINK_RE = re.compile(r"^\s+SLOT link \(port (\S+), [^)]*\): (\S+) GT/s x(\d+) \(max (\S+) GT/s x(\d+)\)")
INV_CARD_RE = re.compile(r"^\S+\s+([0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7])\s")


def read_slot_links(rundir):
    """run_stage3.sh inventory.txt -> {card bdf: {port, cs, cw, ms, mw}}: the link of the slot (the port above the card's own switch)."""
    out, cur = {}, None
    for ln in read_lines(os.path.join(rundir, "inventory.txt")):
        m = INV_CARD_RE.match(ln)
        if m:
            cur = m.group(1).lower()
            continue
        m = SLOT_LINK_RE.match(ln)
        if m and cur and cur not in out:
            out[cur] = {"port": m.group(1), "cs": m.group(2), "cw": m.group(3), "ms": m.group(4), "mw": m.group(5)}
    return out


def read_machine(rundir, header, mach):
    info = {}
    if os.path.islink(os.path.join(rundir, "recon")):
        return info
    rtext = read_text(os.path.join(rundir, "recon", "recon.txt"), 8 << 20)
    secs = recon_sections(rtext) if rtext else {}
    sysl = secs.get("system", [])
    for i, ln in enumerate(sysl):
        if ln.startswith("$ uname -a") and i + 1 < len(sysl):
            parts = sysl[i + 1].split()
            if len(parts) >= 3:
                info["kernel"] = parts[2]
                info["hostname"] = parts[1]
        m = re.match(r'^PRETTY_NAME="?(.*?)"?$', ln)
        if m:
            info["os"] = m.group(1)
    for ln in secs.get("cpu", []):
        m = re.match(r"^Model name:\s+(.*)$", ln)
        if m:
            info["cpu"] = m.group(1).strip()
            break
    board = {}
    for ln in secs.get("board", []):
        m = re.match(r"^(board_name|product_name|bios_version): (.*)$", ln)
        if m:
            board[m.group(1)] = m.group(2).strip()
    if board:
        info["board"] = board.get("board_name") or board.get("product_name")
        info["bios"] = board.get("bios_version")
    for ln in sysl:
        m = re.search(r"XDG_SESSION_TYPE=(\S+)", ln)
        if m:
            info["session"] = m.group(0)
            break
    ds = read_text(os.path.join(rundir, "recon", "display-summary.txt"), 256 << 10).split("\n")
    for ln in ds:
        if ln.startswith("session:"):
            info["session"] = ln[8:].strip()
    info["displays"] = [ln.split(": ", 1)[1] for ln in ds if ln.startswith("xrandr current: ")][:8]
    # GPU names from lspci -nnk, link from sysfs
    names = {}
    for ln in secs.get("gpus (lspci -nnk)", []):
        m = re.match(r"^(\S+) (?:VGA compatible controller|Display controller|3D controller)[^:]*: (.*)$", ln)
        if m:
            bdf = m.group(1) if m.group(1).count(":") >= 2 else "0000:" + m.group(1)
            names[bdf] = re.sub(r"\s*\(rev [0-9a-f]+\).*$", "", m.group(2))
    gpus = []
    cur = None
    for ln in secs.get("sysfs PCI display devices and their upstream bridges", []):
        m = re.match(r"^--- (\S+)\s+vendor=(\S+) device=(\S+)", ln)
        if m:
            cur = {"bdf": m.group(1), "vendor": m.group(2), "device": m.group(3), "name": names.get(m.group(1))}
            gpus.append(cur)
            continue
        if cur is None:
            continue
        m = re.match(r"^\s+(current_link_speed|max_link_speed|current_link_width|max_link_width|boot_vga|driver): (.*)$", ln)
        if m:
            cur[m.group(1)] = m.group(2).strip()
    if not gpus:
        for bdf, nm in names.items():
            gpus.append({"bdf": bdf, "name": nm})
    slots = read_slot_links(rundir)
    a_bdf = (header.get("gpu_a") or "").split(" ")[0]
    b_bdf = (header.get("gpu_b") or "").split(" ")[0]
    for g in gpus:
        g["role"] = ("A (WDB_GPU_A)" if a_bdf and g["bdf"] == a_bdf else "B (WDB_GPU_B)" if b_bdf and g["bdf"] == b_bdf and b_bdf != a_bdf
                     else ("display/boot" if g.get("boot_vga") == "1" else "other"))
        cw, mw = g.get("current_link_width"), g.get("max_link_width")
        if cw and mw:
            g["link"] = "x%s @ %s (max x%s @ %s)" % (cw, g.get("current_link_speed", "?").replace(" PCIe", ""), mw,
                                                    g.get("max_link_speed", "?").replace(" PCIe", ""))
            g["link_downgraded"] = bool(cw.isdigit() and mw.isdigit() and int(cw) < int(mw))
        sl = slots.get(g["bdf"])
        same = sl and cw and mw and (sl["cw"], sl["mw"]) == (cw, mw) and \
            (sl["cs"], sl["ms"]) == (g.get("current_link_speed", "").split(" ")[0], g.get("max_link_speed", "").split(" ")[0])
        if sl and not same:
            # A card behind its own PCIe switch (RX 9070 XT: 01:00.0 / 02:00.0 above 03:00.0) reports its endpoint link to that
            # switch (x16), not the slot's: the slot is the port above the switch (run_stage3.sh inventory "SLOT link").
            own = (" (endpoint link %s, internal to the card's own switch)" % g["link"]) if g.get("link") else ""
            g["link"] = "slot x%s @ %s GT/s (max x%s @ %s GT/s) at port %s%s" % (sl["cw"], sl["cs"], sl["mw"], sl["ms"], sl["port"], own)
            g["link_downgraded"] = bool(int(sl["cw"]) < int(sl["mw"]))
    info["gpus"] = gpus
    info["driver"] = mach.get("driver")
    mesa = mach.get("mesa")
    if not mesa and mach.get("driver"):
        mm = re.search(r"Mesa (\S+)", mach["driver"])
        mesa = mm.group(1) if mm else None
    info["mesa"] = mesa
    info["vulkan_api_instance"] = mach.get("api_instance")
    info["vulkan_api_device"] = mach.get("api_device")
    info["loader"] = mach.get("loader")
    info["vulkan_devices"] = mach.get("devices", [])
    # The device the steps really used: vkcheck lists every enumerated device (the integrated GPU too); WDB_GPU_A names the one in use.
    ga = (header.get("gpu_a") or "").split(" ")[0].lower()
    used = [n for n in info["vulkan_devices"] if ga and (mach.get("device_pci") or {}).get(n) == ga]
    info["vulkan_devices_used"] = used or info["vulkan_devices"]
    info["lavapipe"] = any("llvmpipe" in d.lower() or "lavapipe" in d.lower() for d in info["vulkan_devices"])
    for k in ("gpu_mode", "igpu present", "gpu_a", "display"):
        if header.get(k):
            info[k.replace(" ", "_")] = header[k]
    return info


# --------------------------------------------------------------------------------------------------------------------
# Compare
# --------------------------------------------------------------------------------------------------------------------

ZERO_SENSITIVE = ("drop", "fail", "mismatch", "degrade", "b_failures", "unexplained", "signals", "device_lost")


def compare_runs(a, b, tol_pct):
    out = {"tolerance_pct": tol_pct, "time_noise_us": TIME_NOISE_US, "status_changes": [], "moved": [], "only_a": [], "only_b": [],
           "header": [], "no_stats": []}
    sa = {s.name: s for s in a.steps}
    sb = {s.name: s for s in b.steps}
    for n in sa:
        if n not in sb:
            out["only_a"].append(n)
    for n, s in sb.items():
        if n not in sa:
            out["only_b"].append(n)
            continue
        if sa[n].verdict != s.verdict:
            out["status_changes"].append({"step": n, "from": sa[n].verdict, "to": s.verdict,
                                          "reason": "; ".join(s.reasons[:2]) if s.verdict not in ("OK",) else ""})
        ma, mb = sa[n].metrics(), s.metrics()
        # The summed submit counters count the processes that logged a MIRROR_STATS line. A process that ends before its first periodic
        # line (thread_exit) has none, so the two sums are over different sets of processes: they are left out of the comparison
        # (both sides), and the report says how many processes had no statistics.
        xa, xb = sa[n].mirror or {}, s.mirror or {}
        nsa, nsb = xa.get("procs_no_stats", 0), xb.get("procs_no_stats", 0)
        skip_sums = (nsa or nsb) and xa.get("stat_procs") != xb.get("stat_procs")
        if nsa or nsb:
            out["no_stats"].append({"step": n, "baseline": nsa, "new": nsb, "left_out": bool(skip_sums)})
        for k in sorted(set(ma) | set(mb)):
            if skip_sums and k in ("mirror.a_submits", "mirror.b_submits"):
                continue
            va, vb = ma.get(k), mb.get(k)
            if va is None or vb is None or va == vb:
                if (va is None) != (vb is None) and (va or vb):
                    out["moved"].append({"step": n, "metric": k, "from": va, "to": vb, "why": "present in only one run"})
                continue
            zs = any(z in k for z in ZERO_SENSITIVE)
            rel = abs(vb - va) / max(abs(va), 1e-9) * 100 if va else float("inf")
            is_time = k.endswith("_us") or "_us_" in k
            if is_time and abs(vb - va) < TIME_NOISE_US:
                continue
            if zs or rel > tol_pct:
                out["moved"].append({"step": n, "metric": k, "from": va, "to": vb,
                                     "why": "failure-type counter changed" if zs else ("%+.0f%%" % ((vb - va) / va * 100) if va else "from zero")})
    for k in ("kit", "kernel", "mesa", "driver"):
        ka = a.kit.get("version") if k == "kit" else a.machine.get(k)
        kb = b.kit.get("version") if k == "kit" else b.machine.get(k)
        if ka != kb:
            out["header"].append({"what": k, "from": ka, "to": kb})
    return out


# --------------------------------------------------------------------------------------------------------------------
# Markdown
# --------------------------------------------------------------------------------------------------------------------

def md(s):
    return str(s).replace("|", "\\|").replace("\n", " ")


def clip(s, n=200):
    s = str(s)
    return s if len(s) <= n else s[:n - 1] + "..."


def table(headers, rows):
    out = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for r in rows:
        out.append("| " + " | ".join(md(c) for c in r) + " |")
    return out


def handover_cell(a, pre=""):
    """p50 / p99 / max of the handover time. When all three are equal the histogram clamped to its maximum inside one bucket: the value
    is a bucket edge, printed once, not three equal numbers that read as 'every frame took exactly this long'."""
    p50, p99, mx = a["handover_us_p50"], a["handover_us_p99"], a["handover_us_max"]
    if p50 == p99 == mx and mx:
        return "%s%s (bucket edge)" % (pre, mx)
    if pre:
        return "%s%s / %s%s" % (pre, p50, pre, p99)
    return "%s / %s / %s" % (p50, p99, mx)


def fmt_counter(d):
    return ", ".join("%s%s" % (k, (" x%d" % v) if len(d) > 1 or v > 1 else "") for k, v in sorted(d.items())) or "-"


PROBE_MEANING = {
    "own_queue_ok": "ruling 22 holds on this driver: a queue of its own on another family presents, and runs while the graphics queue is busy",
    "own_queue_concurrent_but_slowed": "the own queue runs concurrently but its copy is slowed (shader-engine contention): it may not meet a frame budget",
    "own_queue_presents_but_serialised": "the own queue presents but waits for the graphics queue: ruling 22's benefit is not there on this driver",
    "no_second_family": "no queue family besides the graphics one supports transfer: the own-queue path cannot exist here",
    "present_refused": "the driver refused to present from the other family: the own queue is not possible on this surface",
    "fail": "the probe could not decide (see the reason)",
    "skip": "no window surface: not measured",
}
W2_KNOBS = ("WDB_AFR_DEPTH", "WDB_AFR_TRANSPORT", "WDB_AFR_XFER", "WDB_AFR_PACE", "WDB_AFR_PRESENT_QUEUE", "WDB_AFR_REPORT",
            "WDB_AFR_LATENCY", "WDB_TEST_ISOLATE",
            # wave 3 (as kit_afr_steps.sh kit_layer_knob_list)
            "WDB_AFR_PACE_POLICY", "WDB_AFR_DEPSYNC", "WDB_AFR_AUDIT", "WDB_AFR_PROFILE", "WDB_TEST_REPLAY_PROBE",
            # wave 4: the owner's live switch, screen timing
            "WDB_LIVE", "WDB_AFR_SCREEN")


def run_facts(run):
    """Files the Stage 2b kit steps write at the top of the run directory (all optional): knobs, probe, window check, isolation."""
    d = run.dir
    f = {"knobs": None, "probe": None, "window": None, "iso": {}}
    ks = read_text(os.path.join(d, "knobs.txt"), 64 << 10)
    if ks.strip():
        f["knobs"] = set(x.strip() for x in ks.split("\n") if x.strip())
    pp = os.path.join(d, "present-probe", "stdout.txt")
    if is_regular(pp):
        p = {}
        for ln in read_lines(pp):
            m = re.match(r"^(PRESENT_PROBE_(?:VERDICT|VERDICT_REASON|SUMMARY))=(.*)$", ln)
            if m:
                p[m.group(1)] = m.group(2)
        if p:
            f["probe"] = p
    wc = os.path.join(d, "window-check", "stdout.txt")
    if is_regular(wc):
        for ln in read_lines(wc):
            if ln.startswith("SMOKE_EXTENT "):
                x = kv(ln)
                x["mismatch"] = " MISMATCH" in ln
                f["window"] = x
                break
    for ex in ("both", "owner"):
        v = read_text(os.path.join(d, "iso-afr-%s.verdict" % ex), 4096).strip()
        if v:
            f["iso"][ex] = v
    return f


def _w2_steps(run, prefixes):
    return [s for s in run.steps if s.w2 and any(s.name.startswith(p) for p in prefixes)]


def render_w2(run, o):
    """The Stage 2b section: what the steps added since the last kit measured, in the words of the kit's summary.txt."""
    add = o.append
    f = run_facts(run)
    dep = _w2_steps(run, ("smoke_afr_deferred_", "smoke_afr_pq_"))
    tp = [s for s in run.steps if s.name.startswith("smoke_afr_tp_")]
    xf = _w2_steps(run, ("smoke_afr_xfer",))
    pl = [s for s in run.steps if s.w2 and (s.w2.get("pace") or s.w2.get("lat")) and not s.sub]
    if not (f["knobs"] or f["probe"] or f["window"] or f["iso"] or dep or tp or xf or pl):
        return
    add("")
    add("## Stage 2b: the deferred present, transport, xfer variant, own queue and isolation")
    if f["knobs"] is not None:
        add("")
        add("Layer knob list (the layer's own `config:` lines; a step for a knob it does not list is skipped): " + ", ".join(
            "%s %s" % (k, "listed" if k in f["knobs"] else "**NOT listed**") for k in W2_KNOBS))
    if f["probe"]:
        p = f["probe"]
        v = p.get("PRESENT_PROBE_VERDICT", "?")
        add("")
        add("**Present probe (ruling 22): `%s`** - %s. Reason: %s" % (v, PROBE_MEANING.get(v, "unknown verdict"),
                                                                    clip(p.get("PRESENT_PROBE_VERDICT_REASON", "-"), 400)))
        if p.get("PRESENT_PROBE_SUMMARY"):
            add("")
            add("> " + clip(p["PRESENT_PROBE_SUMMARY"], 900))
    w = f["window"]
    if w:
        add("")
        if w["mismatch"]:
            add("**WARNING: the surface did not give the requested size** (window check without the layer: asked %s, window %s, surface %s). "
                "Every full-size handover figure in this report is for a smaller frame than 2560x1440." % (
                    w.get("requested", "?"), w.get("window", "?"), w.get("surface", "?")))
        else:
            add("Window check (without the layer): asked %s, window %s, surface %s: as requested." % (
                w.get("requested", "?"), w.get("window", "?"), w.get("surface", "?")))
    if dep:
        add("")
        add("### Deferred present and the present queue")
        add("")
        rows = []
        for s in dep:
            x = s.w2
            late = ", ".join("%s %d" % (k, v) for k, v in sorted(x["late_lines"].items())) or "none"
            rows.append([s.name, "/".join(x["depth"]), "/".join(x["pt"]), "%d / %d / %d" % (x["presents_deferred_b"], x["presents_deferred_a"], x["presents_inline"]),
                         x["presents_stale"], x["depth_overflow"], "%d (%s)" % (x["late_results"], late), "/".join(str(n) for n in x["depth_hist"]),
                         "%d / %d / %d" % (x["pt_started"], x["pt_stopped"], x["pt_records_left"]),
                         "%d / %d" % (x["pt_wait_b_us_p50"], x["pt_wait_b_us_p99"]), "%d / %d" % (x["release_lat_us_p50"], x["release_lat_us_p99"]),
                         "%d / %d" % (x["app_present_us_p50"], x["app_present_us_p99"]),
                         "%d / %d" % (x["aq_wait_app_us_p99"], x["aq_wait_pt_us_p99"]), x["b_submit_watch_trips"]])
        o += table(["step", "depth", "pt", "presents deferred B / deferred A / inline", "stale", "overflow", "late results (delivered by)",
                    "records queued 1/2/3/4+", "thread started / stopped / left", "wait for B us p50 / p99", "release latency us p50 / p99",
                    "app present us p50 / p99", "A-queue wait us p99 app / thread", "B watchdog trips"], rows)
        for s in dep:
            if live_cell(s.w2.get("live")):
                add("")
                add("> %s: %s" % (s.name, live_cell(s.w2.get("live"))))
        add("")
        add("Depth 2 against depth 0 is the deferred present against Stage 2a's blocking handover. Percentiles are the worst process. "
            "`records queued` counts the FIFO size right after each deferred enqueue. The pq_app / pq_own pair is "
            "WDB_AFR_PRESENT_QUEUE=app against own (ruling 22).")
    if tp:
        add("")
        add("### Transport rungs (each forced with WDB_AFR_TRANSPORT)")
        add("")
        rows = []
        for s in tp:
            a, x = s.afr, s.w2
            if not a or not x:
                rows.append([s.name, s.verdict, "-", "-", "-", "-", "-", "-"])
                continue
            rows.append([s.name, s.verdict, "/".join(x["transport"]), "%d ok / %d bad" % (a["verify_ok"], a["verify_mismatch"]) if a["verify_enabled"] else "off",
                         a["handovers"], ("%.2f" % a["mb_per_frame"]) if a.get("mb_per_frame") is not None else "-",
                         handover_cell(a, "<= ") if a["handovers"] else "-",
                         speed_cell(a),
                         "%d / %d / %d" % (x["xfer_channels"], x["xfer_channel_fail"], x["xfer_fallbacks"])])
        o += table(["step", "verdict", "rung that ran", "verification", "handovers", "MB per frame", "handover us p50 / p99 (bucket edge)",
                    "MB/s (AFR_FRAME median / AFR_XFER_BENCH)", "channels / failed / fallbacks"], rows)
        add("")
        add(HANDOVER_NOTE)
        xs = [s.w2["xfer_line"] for s in run.steps if s.w2 and s.w2.get("xfer_line") and s.name == "xfer_select"]
        if xs:
            add("")
            add("Rung chosen by the device-creation self-test (xfer_select): " + ", ".join("%s=%s" % (k, v) for k, v in sorted(xs[0].items()) if v))
    if xf:
        add("")
        add("### xfer variant (afr_mixed, afr_layout under exec=owner)")
        add("")
        rows = [[s.name, "/".join(s.w2["xfer"]), s.w2["xfer_cbs"], s.w2["xfer_empty"], s.w2["xfer_bad"], s.w2["xfer_partial"], s.w2["xfer_cmds"],
                 "%d / %d" % (s.w2["a_cbs_xfer"], s.w2["b_cbs_xfer"]), "%d / %d / %d" % (s.w2["cbs_xfer_partial"], s.w2["cbs_xfer_full"], s.w2["cbs_xfer_lost"]),
                 s.w2["xfer_misuse"]] for s in xf]
        o += table(["step", "xfer", "xfer cbs", "empty", "bad", "partial", "cmds", "cbs A / B", "partial / full / lost", "misuse"], rows)
    if pl:
        add("")
        add("### Pacer (AFR_PACE) and latency (AFR_LAT) lines")
        add("")
        rows = []
        for s in pl:
            pa, la = s.w2.get("pace"), s.w2.get("lat")
            rows.append([s.name,
                         ("%s: %d releases, %d held, %d late, hold p50 / p99 %d / %d us, frame interval p50 / p95 / p99 %d / %d / %d us, alt_pm %d" % (
                             "/".join(pa["mode"]), pa["releases"], pa["held"], pa["late"], pa["hold_us_p50"], pa["hold_us_p99"], pa["ft_us_p50"],
                             pa["ft_us_p95"], pa["ft_us_p99"], pa["alt_pm"]) + (
                             "; learnt at the last reset (hr_*): I %d us, service A / B %d / %d us, samples A / B %d / %d" % (
                                 pa["hr_I_us"], pa["hr_svc_a_us"], pa["hr_svc_b_us"], pa["hr_samples_a"], pa["hr_samples_b"])
                             if pa.get("has_hr") else "; no hr_* fields (older layer: I / service are 0 at destroy)") + (
                             "; images on screen (img_*): %d, interval p50 / p99 %d / %d us, img_alt_pm %d" % (
                                 pa["img_n"], pa["img_ft_us_p50"], pa["img_ft_us_p99"], pa["img_alt_pm"]) if pa.get("has_img") else "") + (
                             ", images p95 / max %d / %d us, B image interval %d us, A held to B's image %d" % (
                                 pa["img_ft_us_p95"], pa["img_ft_us_max"], pa["bimg_iv_us"], pa["img_held_a"])
                             if pa["img_ft_us_max"] or pa["img_held_a"] else "") + phase_cell(pa) + (
                             "; gate site %s, %d gated, token waits / held %d / %d, frame end %s" % (
                                 "/".join(s.w2["gate"]["site"]), s.w2["gate"]["gated"], s.w2["gate"]["token_waits"],
                                 s.w2["gate"]["token_held"], "/".join(s.w2["gate"]["fend"]))
                             if s.w2.get("gate") else "")) if pa else "no AFR_PACE line",
                         ("%d frames; kick to release A p50 / p99 %d / %d us, B %d / %d us; added by AFR A %d / %d us, B %d / %d us" % (
                             la["frames"], la["k2rel_a_us_p50"], la["k2rel_a_us_p99"], la["k2rel_b_us_p50"], la["k2rel_b_us_p99"],
                             la["added_a_us_p50"], la["added_a_us_p99"], la["added_b_us_p50"], la["added_b_us_p99"])) if la else "no AFR_LAT line"])
        o += table(["step", "pacer", "latency (excludes input sampling, compositor, scan-out)"], rows)
    iso_rows = [s for s in run.steps if s.name in ("smoke_mirror_iso", "smoke_afr_iso_both", "smoke_afr_iso_owner")]
    if f["iso"] or iso_rows:
        add("")
        add("### Single-card isolation of device B: can a D3D12 game run AFR on this one card?")
        add("")
        for s in iso_rows:
            add("- `%s`: %s%s" % (s.name, s.verdict, (" - " + clip(s.reasons[0], 200)) if s.reasons else ""))
        for ex in ("both", "owner"):
            if ex in f["iso"]:
                add("- AFR with WDB_TEST_ISOLATE=got, exec=%s: %s" % (ex, clip(f["iso"][ex], 300)))
        if f["iso"].get("both", "").startswith("yes"):
            add("")
            add("**Answer: a D3D12 game CAN run AFR on this one card** (B has its own VM, exec=both with verification passed on a buffer-device-address scenario).")
        elif f["iso"]:
            add("")
            add("**Answer: a D3D12 game can NOT be shown to run AFR on this one card by this run** (first reason above).")
        elif iso_rows and all(x.verdict == "SKIPPED" and any(ISOLATION_OFF_RE.search(r or "") for r in x.reasons) for x in iso_rows):
            add("")
            add("**Not run, as intended**: the isolation mode is off by default (ruling 62: it reset two machines on 2026-11-20); "
                "the kit runs it only when started with --with-isolation.")
        else:
            add("")
            add("**No verdict**: the AFR isolation steps produced none (skipped or not reached).")


def render_radv_diff(run, o):
    add = o.append
    rows, same, none, missing = radv_differences(run)
    add("")
    add("## Differences from the RADV reference run")
    add("")
    add("Reference: the verdict of every step in %s, embedded in this tool (RADV_REFERENCE; a step those archives predate carries the "
        "verdict the kit's own checks expect on RADV, source `design`)." % RADV_REFERENCE_ARCHIVES)
    add("")
    if run.stage not in RADV_REFERENCE:
        add("There is no RADV reference for %s (no archive of it exists); nothing is compared." % run.stage)
        return
    drv = run.drv.get("driver") or "unknown"
    if drv == "radv":
        add("This run is on RADV: the comparison is a regression check against the reference machine. `skipped on this machine` means the "
            "step was skipped for a reason of the machine (no display, fewer than two display devices, a missing program): not a regression. "
            "`expected: isolation off (ruling 62)` means an isolation step the kit skips unless started with --with-isolation.")
    else:
        add("This run is on **%s**: a difference below is what the other driver does, not by itself a defect. `expected on this driver` means "
            "the kit skipped a RADV-specific step with its reason; `expected: isolation off (ruling 62)` means an isolation step the kit "
            "skips unless started with --with-isolation; `skipped on this machine` means the step was skipped for a reason of the "
            "machine (no display, fewer than two display devices, a missing program), not of the driver; `REVIEW` means a verdict that "
            "nothing in the kit explains." % drv)
    add("")
    add("%d step(s) have the same verdict as RADV; %d differ; %d have no row in the reference%s." % (
        same, len(rows), len(none), (" (%s)" % ", ".join(none[:8])) if none else ""))
    if missing:
        add("")
        add("Reference steps this run has no row for (a kit older than the reference, or the run stopped early): %s." % ", ".join(missing))
    if rows:
        add("")
        o += table(["step", "RADV reference", "this run", "kind", "why (this run)", "reference source"],
                   [[r["step"], r["radv"], r["this"], r["kind"], clip(r["why"], 220), clip(r["source"], 60)] for r in rows])
    # answers that only this driver can give (information, not verdicts)
    d = run.dir
    facts = run_facts(run)
    info = []
    if facts["probe"] and facts["probe"].get("PRESENT_PROBE_VERDICT"):
        v = facts["probe"]["PRESENT_PROBE_VERDICT"]
        info.append("present_probe verdict `%s` (RADV: not measured in any archive yet): %s" % (v, PROBE_MEANING.get(v, "see the probe output")))
    xl = ""
    for p in log_files(os.path.join(d, "xfer-select")) if os.path.isdir(os.path.join(d, "xfer-select")) else []:
        for ln in read_lines(p):
            if " AFR_XFER dev=" in ln:
                xl = ln
                break
        if xl:
            break
    if xl:
        k = kv(xl)
        info.append("transport chosen by the layer's self-test: rung=%s basis=%s dmabuf=%s hostptr=%s export_mem=%s (RADV: rung=dmabuf, "
                    "dmabuf=ok, hostptr=ok, export_mem=cached)" % (k.get("rung", "?"), k.get("basis", "?"), k.get("dmabuf", "?"),
                                                                  k.get("hostptr", "?"), k.get("export_mem", "?")))
    if info:
        add("")
        add("Answers this driver gives that are new information (not verdicts):")
        for x in info:
            add("- " + x)


def render_run(run):
    o = []
    add = o.append
    add("# Kit report: %s" % run.label)
    add("")
    add("**Verdict: %s**" % run.verdict_line)
    add("")
    if run.gates:
        add("Decision table (mode %s; run_stage3.sh, the last block of summary.txt):" % run.dt_mode)
        add("")
        o += table(["gate", "result", "detail"], [[g, r, d[:220]] for g, r, d in run.gates])
        add("")
        if run.chaos_second:
            add("On two identical cards the same gates read (second column set of the decision table):")
            add("")
            o += table(["gate", "on identical cards"], [[x[:34].strip(), x[34:].strip()] for x in run.chaos_second[1:] if x.strip()])
            add("")
    add("**GPU and driver: %s**" % driver_line(run.drv))
    add("")
    for x in run.drv.get("xid", []):
        add("**%s**" % x)
        add("")
    mach = run.machine
    add("## Machine and kit")
    add("")
    kit = run.kit
    add("- Kit: %s (built %s%s), stage `%s`, run started %s, finished %s" % (
        kit.get("version") or kit.get("raw") or "unknown", kit.get("built", "?"),
        (", vulkan-headers " + kit["vulkan_headers"]) if kit.get("vulkan_headers") else "", run.stage,
        run.header.get("started", "?"), run.finished or "NOT RECORDED"))
    if run.host:
        add("- Host name (from the directory): %s" % run.host)
    if mach.get("lavapipe"):
        add("- **Software renderer (llvmpipe/lavapipe): this is a test-bench run, not real hardware.**")
    add("- GPU in use (Vulkan): %s" % (", ".join(mach.get("vulkan_devices_used") or mach.get("vulkan_devices", [])) or "not recorded"))
    drv = mach.get("driver") or "?"
    add("- Driver: %s%s; Vulkan API instance %s, device %s; loader %s" % (
        drv, "" if "Mesa" in drv or not mach.get("mesa") else "; Mesa " + mach["mesa"],
        mach.get("vulkan_api_instance") or "?", mach.get("vulkan_api_device") or "?", mach.get("loader") or "?"))
    add("- Kernel: %s; OS: %s" % (mach.get("kernel") or "?", mach.get("os") or "?"))
    add("- Session: %s; displays: %s" % (mach.get("session") or "?", "; ".join(mach.get("displays", [])) or "?"))
    if mach.get("cpu") or mach.get("board"):
        add("- CPU: %s; board: %s%s" % (mach.get("cpu") or "?", mach.get("board") or "?", (" (BIOS %s)" % mach["bios"]) if mach.get("bios") else ""))
    if mach.get("gpu_mode"):
        add("- Kit GPU mode: %s; iGPU: %s; GPU A: %s" % (mach.get("gpu_mode"), mach.get("igpu_present", "-"), mach.get("gpu_a", "-")))
    gp = mach.get("gpus", [])
    if gp:
        add("")
        add("PCI display devices and their PCIe link (sysfs at recon time; an idle card may sit below its maximum speed, a lower "
            "width is the real warning; where the inventory names it, the slot's link: the port above the card's own switch):")
        add("")
        rows = []
        for g in gp:
            rows.append([g["bdf"], g.get("name") or ("%s:%s" % (g.get("vendor", "?"), g.get("device", "?"))), g.get("role", ""),
                         (g.get("link", "not recorded") + ("  **WIDTH DOWNGRADED**" if g.get("link_downgraded") else "")), g.get("driver", "-")])
        o += table(["bdf", "device", "role", "PCIe link", "kernel driver"], rows)
    if run.user_notes:
        add("")
        add("Notes the tester wrote (notes.txt):")
        for n in run.user_notes:
            add("> " + n)
    add("")
    add("## Steps")
    add("")
    rows = []
    for s in run.steps:
        det = s.reasons[0] if s.reasons else ""
        rows.append([s.name, s.verdict, "-" if s.exit is None else s.exit, "-" if s.secs is None else s.secs, clip(det, 160)])
    o += table(["step", "verdict", "exit", "secs", "reason (first)"], rows)
    render_radv_diff(run, o)
    cav = collections.OrderedDict()
    for s in run.steps:
        for c in s.caveats:
            cav.setdefault(c, []).append(s.name)
    if cav:
        add("")
        add("## Measurement caveats")
        add("")
        for c, names in cav.items():
            add("- **%s**: %s" % (", ".join(names) if len(names) <= 4 else "%s and %d more" % (", ".join(names[:4]), len(names) - 4), c))
    bad = [s for s in run.steps if s.verdict not in ("OK", "manual") and s.reasons]
    if bad:
        add("")
        add("### Why steps are not ok")
        for s in bad:
            add("")
            add("**%s** (%s, exit %s)" % (s.name, s.verdict, s.exit))
            for r in s.reasons:
                add("- %s" % clip(r, 400))
            if s.signals:
                add("- signal deaths: %s%s" % ("; ".join(s.signals[:3]), " (and %d more)" % (len(s.signals) - 3) if len(s.signals) > 3 else ""))
    rps = [(s.name, s.mirror) for s in run.steps if s.mirror and s.mirror.get("replay")]
    if rps:
        add("")
        add("## Address space of devices A and B (the bda_replay probe)")
        add("")
        tot = collections.Counter()
        basis = collections.Counter()
        agg = {"lines": 0, "confirmed_shared": 0, "driver_rule": 0, "cached": 0, "plain_elsewhere": 0}
        for _, m in rps:
            tot.update(m["replay"]["result"])
            basis.update(m.get("vm_basis", {}))
            for k in agg:
                agg[k] += m["replay"].get(k, 0)
        agg["result"] = dict(tot)
        xtot = collections.Counter()
        for _, m in rps:
            xtot.update(m["replay"].get("xreplay", {}))
        add("- Probe answers: %s over %d device(s) in %d step(s); MIRROR_TOPOLOGY vm_basis: %s; reused from the process's first probe: %d" % (
            fmt_counter(tot), agg["lines"], len(rps), fmt_counter(basis), agg["cached"]))
        if agg["lines"]:
            add("- Reading: %s." % replay_reading(agg))
        if xtot:
            add("- Cross-driver probe (ruling 42, WDB_TEST_XREPLAY=probe, bda_replay_x): %s. Anything but yes keeps B record-only "
                "under an application's buffer device addresses." % fmt_counter(xtot))
    mir = [s for s in run.steps if s.mirror and not s.afr]
    if mir:
        add("")
        add("## Mirror steps")
        add("")
        add("B executed = B ran the recorded work (b_exec=full and b_submits > 0); record only = B recorded but did not run it.")
        add("")
        rows = []
        for s in mir:
            m = s.mirror
            drops = ", ".join("%s %d" % (k, v) for k, v in sorted(m["drops_by_reason"].items())) or "none"
            rows.append([s.name, m["processes"], fmt_counter(m["topology"]), m["b_executed"],
                         "%s (ceiling %s%s)" % (fmt_counter(m["host_rung"]), fmt_counter(m["host_rung_ceiling"]),
                                                ("; used %s" % fmt_counter(m["host_rung_used"])) if m.get("host_rung_used") else ""),
                         fmt_counter(m["dirty_backend"]), "%d unexpected of %d (%s; presentation %d%s)" % (
                             m["drops_unexpected"], m["drops_total"], drops, m["drops_present"],
                             ("; after degrade %d" % m["drops_after_degrade"]) if m.get("drops_after_degrade") else ""),
                         "%d%s%s" % (m["degrade_events"], (" " + ",".join(m["degraded"])) if m["degraded"] else "",
                                     (" (%d expected: chaos_shared_queue_wait%s)" % (
                                         m["degrade_events_expected"], "; %d drops after it not counted" % m["drops_expected_after_degrade"]
                                         if m["drops_expected_after_degrade"] else "")) if m["degrade_events_expected"] else "")])
        o += table(["step", "procs", "topology", "B executed", "host rung", "dirty backend", "drops (by reason)", "degrade events"], rows)
        add("")
        add("Drops: presentation drops (commands on a swapchain image or a view of one, and what their render scope suppressed) "
            "are by design in mirror mode, where B has no swapchain; only the unexpected ones need a look.")
        for s in mir:
            m = s.mirror
            extra = [x for x in (mem_class_cell(m), upload_cell(m),
                                 ("host rung basis %s" % fmt_counter(m["host_rung_basis"])) if m.get("host_rung_basis") else "",
                                 ("device A by %s" % fmt_counter(m["gpu_a_how"])) if m.get("gpu_a_how") else "",
                                 ("host-heap budget pct_host=%s" % "/".join(m["pct_host"])) if m.get("pct_host") else "",
                                 ("identity differences tolerated: %s" % ", ".join(m["tolerated"])) if m.get("tolerated") else "",
                                 live_cell(m.get("live"))) if x]
            if extra:
                add("")
                add("> %s memory: %s" % (s.name, "; ".join(extra)))
    afr = [s for s in run.steps if s.afr]
    if afr:
        add("")
        add("## AFR steps")
        add("")
        rows = []
        for s in afr:
            a = s.afr
            rows.append([s.name, ("on" if a["state"] == "on" else "%s (%s)" % (a["state"], ", ".join(sorted(a["off_reasons"])) or "no reason")),
                         "%s / %s" % ("+".join(a["pattern"]), "+".join(a["exec"])),
                         "%d / %d" % (a["frames_a"], a["frames_b"]), a["handovers"], a["handover_fail"],
                         ("%d ok / %d bad" % (a["verify_ok"], a["verify_mismatch"])) if a["verify_enabled"] else "off",
                         handover_cell(a),
                         ("%.3f" % a["mb_per_frame"]) if a.get("mb_per_frame") is not None else "-",
                         speed_cell(a)])
        o += table(["step", "AFR state", "pattern / exec", "frames A / B", "handovers", "failed", "verify", "handover us p50 / p99 / max",
                    "MB per frame", "MB/s (AFR_FRAME median / AFR_XFER_BENCH)"], rows)
        add("")
        add("Handover times are the worst process; MB = 10^6 bytes. " + HANDOVER_NOTE + " MB/s = frame size over the median "
            "AFR_FRAME total_us (DEBUG lines, owner=b), or the layer's AFR_XFER_BENCH gbps; '-' when the step logged neither "
            "(timed steps run at the default log level).")
        for s in afr:
            a = s.afr
            if a.get("extents"):
                add("")
                add("> %s swapchain extents: %s" % (s.name, fmt_counter(a["extents"])))
            if a["verify_bad"]:
                add("> %s verification failures: %s" % (s.name, " | ".join(a["verify_bad"])))
            if a["afr_off_events"]:
                add("> %s AFR_OFF reasons: %s" % (s.name, ", ".join(a["afr_off_events"])))
            if handover_extra_cell(a):
                add("> %s handover parts (exact; percentiles the worst process, legs averaged over its %s): %s" % (
                    s.name, "processes, per process below" if a.get("per_proc_split") else "handovers", handover_extra_cell(a)))
            for nm, legs in per_process_legs(a):
                add("> %s handover legs, %s: %s" % (s.name, nm, handover_extra_cell(dict(legs))))
            if bufw_cell(a.get("bufw")):
                add("> %s %s" % (s.name, bufw_cell(a["bufw"])))
            for c in p6_cells(a):
                add("> %s %s" % (s.name, c))
            for c in two_card_cells(a):
                add("> %s %s" % (s.name, c))
            if s.mirror and upload_cell(s.mirror):
                add("> %s %s" % (s.name, upload_cell(s.mirror)))
        topo = [(s.name, s.mirror) for s in afr if s.mirror]
        if topo:
            add("")
            add("Topology under AFR: " + "; ".join("%s: %s, B executed %s%s" % (n, fmt_counter(m["topology"]), m["b_executed"], forced_note(m))
                                                   for n, m in topo[:12]))
    render_w2(run, o)
    smoke = [s for s in run.steps if s.smoke]
    if smoke:
        add("")
        add("## wdb_smoke scenarios")
        add("")
        rows = []
        for s in smoke:
            t = s.smoke["totals"]
            fl = "; ".join("%s (%s)" % (x["name"], clip(x["reason"], 90)) for x in s.smoke["failed"]) or "-"
            rows.append([s.name, t["pass"], t["fail"], t["skip"], fl])
        o += table(["step", "pass", "fail", "skip", "failed scenarios"], rows)
    sh = [s for s in run.steps if s.shadow]
    for s in sh:
        x = s.shadow
        add("")
        add("## Shadow-memory matrix (%s)" % s.name)
        add("")
        add("%d configurations: **%d pass, %d fail**. Per flavour and requested backend (pass/fail): %s" % (
            x["total"], x["pass"], x["fail"], "; ".join("%s %d/%d" % (k, v[0], v[1]) for k, v in sorted(x["by_config"].items()))))
        add("")
        add("Worst timings: " + ("; ".join("%s = %d us (%s)" % (k, v["value"], v["config"]) for k, v in sorted(x["worst"].items())) or "-"))
        for f in x["failures"][:10]:
            add("- FAIL %s: %s%s" % (f["config"], f["why"], (" - " + clip(f["lines"][0], 120)) if f["lines"] else ""))
    allf = [(s, f) for s in run.steps for f in s.findings]
    sigs = [s for s in run.steps if s.signals]
    add("")
    add("## Errors, asserts and signals")
    add("")
    if not allf and not sigs:
        add("None: no ERROR line, MIRROR_ASSERT, AFR_OFF, MIRROR_B_DEGRADED or signal in any step.")
    else:
        rows = []
        for s, f in sorted(allf, key=lambda t: (bool(t[1].rule), t[0].name)):
            rows.append([s.name, f.tag, f.count, ("expected: " + f.rule) if f.rule else "**UNEXPLAINED**", clip(f.text, 170)])
        for s in run.steps:
            if s.signals:
                known = "known cause: MangoHud" if "MangoHud" in "".join(s.reasons) else "**UNEXPLAINED**"
                rows.append([s.name, "exit by signal", len(s.signals), known, clip("; ".join(s.signals[:3]), 170)])
        o += table(["step", "tag", "count", "class", "example"], rows)
    warns = collections.Counter()
    add("")
    add("## Known-noise rules")
    add("")
    add("These are the only rules that turn a finding or a failure into 'expected'. Anything else is reported as UNEXPLAINED.")
    add("")
    hit = run.rules_hit()
    add("Matches in this run are in the last column.")
    add("")
    o += table(["rule", "what it excuses", "matched"], [[k, v, hit.get(k, 0)] for k, v in RULES.items()])
    return "\n".join(o)


def render_compare(a, b, cmp_):
    o = ["# What changed", "", "Baseline: **%s** (%s)  ->  new: **%s** (%s)" % (a.label, a.verdict, b.label, b.verdict), ""]
    o.append("Tolerance: counters and timings count as moved above %.0f%%; timings also need a difference of at least %d us; counters "
             "that mean failures (fail, mismatch, degrade, drops, unexplained findings, signals) are reported on any change."
             % (cmp_["tolerance_pct"], cmp_["time_noise_us"]))
    o.append("")
    if cmp_["header"]:
        o.append("### Environment")
        for h in cmp_["header"]:
            o.append("- %s: %s -> %s" % (h["what"], h["from"], h["to"]))
        o.append("")
    o.append("### Steps that changed status")
    o.append("")
    if cmp_["status_changes"]:
        o += table(["step", "was", "now", "reason now"], [[c["step"], c["from"], c["to"], clip(c["reason"], 200)] for c in cmp_["status_changes"]])
    else:
        o.append("None.")
    if cmp_["only_a"] or cmp_["only_b"]:
        o.append("")
        o.append("Only in the baseline: %s. Only in the new run: %s." % (", ".join(cmp_["only_a"]) or "-", ", ".join(cmp_["only_b"]) or "-"))
    if cmp_.get("no_stats"):
        o.append("")
        for x in cmp_["no_stats"]:
            o.append("- %s: %d processes without statistics (baseline %d, new run %d; no MIRROR_STATS line: the process ended before "
                     "the first periodic one)%s" % (x["step"], max(x["baseline"], x["new"]), x["baseline"], x["new"],
                                                    "; the summed a_submits / b_submits are left out of this comparison" if x["left_out"] else ""))
    o.append("")
    o.append("### Counters that moved")
    o.append("")
    if cmp_["moved"]:
        o += table(["step", "counter", "was", "now", "change"], [[m["step"], m["metric"], m["from"], m["to"], m["why"]] for m in cmp_["moved"]])
    else:
        o.append("None above the tolerance.")
    return "\n".join(o)


# --------------------------------------------------------------------------------------------------------------------
# Driver
# --------------------------------------------------------------------------------------------------------------------

def load_inputs(paths, max_mb, tmproot, errors):
    """-> list of Run. Archives are unpacked into fresh directories below tmproot."""
    runs = []
    for i, p in enumerate(paths):
        if os.path.islink(p):
            errors.append("%s: refusing a symbolic link as input" % p)
            continue
        if os.path.isdir(p):
            dirs, src = find_run_dirs(p), p
        elif os.path.isfile(p):
            dest = os.path.join(tmproot, "a%d" % i)
            os.makedirs(dest, mode=0o700)
            try:
                extract_archive(p, dest, max_mb << 20)
            except ArchiveRefused as e:
                errors.append("%s: REFUSED: %s" % (p, e))
                continue
            except Exception as e:  # never let one bad input stop the others
                errors.append("%s: unreadable: %s: %s" % (p, type(e).__name__, e))
                continue
            dirs, src = find_run_dirs(dest), p
        else:
            errors.append("%s: no such file or directory" % p)
            continue
        if not dirs:
            errors.append("%s: no run directory found (expected summary.txt or step-*.log)" % p)
            continue
        for d in list(dirs):
            if is_chaos_archive(d):
                errors.append("%s: REFUSED: a standalone run_chaos.sh archive (the ladder's own run, TWOCARD_RUNBOOK.md section 7): "
                              "kit_report reads the stage scripts' runs; read its summary.txt (one yes / no / n/a per rung), or run "
                              "run_stage3.sh --chaos-pair, whose report carries the ladder as the step chaos_ladder" % p)
                dirs.remove(d)
        if not dirs:
            continue
        for d in dirs:
            label = os.path.basename(d.rstrip("/"))
            if os.path.isfile(p):
                label = "%s (%s)" % (label, os.path.basename(p))
            runs.append(build_run(d, label, src))
    return runs


def main(argv=None):
    ap = argparse.ArgumentParser(description="Turn WDB kit archives or run directories into a verdict.")
    ap.add_argument("inputs", nargs="+", help="archive (.tar.gz/.tgz/.tar/.zip), run directory, or a directory of runs")
    ap.add_argument("--out", "-o", help="write the report here instead of stdout")
    ap.add_argument("--json", action="store_true", help="JSON instead of Markdown")
    ap.add_argument("--compare", action="store_true", help="two runs of the same stage: add a 'what changed' section")
    ap.add_argument("--tolerance", type=float, default=TOL_DEFAULT, help="percent a counter may move before --compare reports it (default %(default)s)")
    ap.add_argument("--max-mb", type=int, default=DEFAULT_MAX_MB, help="refuse an archive that unpacks to more than this (default %(default)s)")
    a = ap.parse_args(argv)
    errors = []
    tmproot = tempfile.mkdtemp(prefix="kit_report_")
    try:
        runs = load_inputs(a.inputs, a.max_mb, tmproot, errors)
        for e in errors:
            print("kit_report: " + e, file=sys.stderr)
        if not runs:
            print("kit_report: nothing to report", file=sys.stderr)
            return 3
        cmp_ = None
        if a.compare:
            if len(runs) != 2:
                print("kit_report: --compare needs exactly two runs, found %d" % len(runs), file=sys.stderr)
                return 2
            if runs[0].stage != runs[1].stage:
                print("kit_report: --compare needs two runs of the same stage (%s vs %s)" % (runs[0].stage, runs[1].stage), file=sys.stderr)
                return 2
            cmp_ = compare_runs(runs[0], runs[1], a.tolerance)
        if a.json:
            text = json.dumps({"tool": "kit_report", "version": TOOL_VERSION, "runs": [r.as_dict() for r in runs], "compare": cmp_,
                               "refused": [e for e in errors if "REFUSED" in e]}, indent=1, sort_keys=True) + "\n"
        else:
            parts = []
            if cmp_:
                parts.append(render_compare(runs[0], runs[1], cmp_))
            parts += [render_run(r) for r in runs]
            if errors:
                parts.append("## Inputs that were not read\n\n" + "\n".join("- " + e for e in errors))
            text = "\n\n---\n\n".join(parts) + "\n"
        if a.out:
            with open(a.out, "w", encoding="utf-8") as f:
                f.write(text)
        else:
            sys.stdout.write(text)
        return 3 if errors and any("REFUSED" in e for e in errors) else 0
    finally:
        shutil.rmtree(tmproot, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
