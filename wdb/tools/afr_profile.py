#!/usr/bin/env python3
"""Write and check WDB AFR dependency profiles (WDB_AFR_PROFILE, docs/stage2b/P6-depsync-audit.md section 4).

Usage:
  afr_profile.py make --log LAYER.log [--log ...] [--profile OLD.prof] --out NEW.prof
  afr_profile.py check --profile P.prof
  afr_profile.py dump --profile P.prof          (canonical dump, identical to tools/wdb_profile_check)

make turns one run's layer log into the next run's profile: the audit's AFR_PROFILE_SUGGEST lines become rules (first,
so they override older rules: the first matching rule wins), the old profile's rules follow unchanged, and the recon's
image table (AFR_DEP_TOP kind=img, or AFR_DEP kind=image) becomes "recon" lines, with a rule
"image recon=persistent policy=transfer" when no rule says what to do with them.

The parser is a line-for-line mirror of src/layer/mirror/afr_dep_profile.h; tests/tools/test_afr_profile.py runs both
over the same fixtures. Files are handled as bytes (latin-1), as the layer does, so a glob's '?' is one byte in both.
Stdlib only; runs on the analyst's machine, not the target.
"""
from __future__ import annotations

import argparse
import os
import re
import sys

MAX_BYTES = 1 << 20
MAX_RULES = 4096
MAX_RECON = 65535
USAGE_NAMES = {
    "transfer_src": 0x1,
    "transfer_dst": 0x2,
    "sampled": 0x4,
    "storage": 0x8,
    "color_attachment": 0x10,
    "depth_stencil_attachment": 0x20,
    "input_attachment": 0x80,
}
POLICIES = ("transfer", "replicate", "tolerate", "discard", "own", "own_pair")  # own: ruling 66; own_pair: ruling 68.10
WHENS = ("written", "always")
RECON_SEL = ("persistent", "unknown", "any")
RECON_CLASS = ("persistent", "unknown", "transient")


# ---- glob (afr_dep_profile.h glob_match) ---------------------------------------------------------------------------
def _glob_class(p, i, c):
    """-> (index after ']', hit) or (None, False) when the class at p[i] == '[' is not closed."""
    j = i + 1
    neg = False
    if j < len(p) and p[j] == "!":
        neg = True
        j += 1
    start = j
    if j < len(p) and p[j] == "]":
        j += 1
    while j < len(p) and p[j] != "]":
        j += 1
    if j >= len(p):
        return None, False
    m = False
    k = start
    while k < j:
        lo = p[k]
        if k + 2 < j and p[k + 1] == "-":
            if lo <= c <= p[k + 2]:
                m = True
            k += 3
        else:
            if c == lo:
                m = True
            k += 1
    return j + 1, (not m) if neg else m


def glob_match(p, s):
    pi = si = 0
    star = None
    mark = 0
    while si < len(s):
        if pi < len(p):
            pc = p[pi]
            if pc == "*":
                pi += 1
                star = pi
                mark = si
                continue
            if pc == "?":
                pi += 1
                si += 1
                continue
            if pc == "[":
                nx, hit = _glob_class(p, pi, s[si])
                if (s[si] == "[") if nx is None else hit:
                    pi = pi + 1 if nx is None else nx
                    si += 1
                    continue
            elif pc == s[si]:
                pi += 1
                si += 1
                continue
        if star is None:
            return False
        pi = star
        mark += 1
        si = mark
    while pi < len(p) and p[pi] == "*":
        pi += 1
    return pi == len(p)


def glob_escape(s):
    return "".join("[%s]" % c if c in "*?[" else c for c in s)


# ---- the profile (afr_dep_profile.h parse_profile) -----------------------------------------------------------------
class Selector:
    def __init__(self):
        self.name_glob = ""
        self.sig_glob = ""
        self.format = ""
        self.ord = -1
        self.w = self.h = self.d = self.mips = self.layers = self.samples = 0
        self.usage_has = 0
        self.recon = "off"
        self.count = 0


SUBSET_MAX_INDEX = 65535
SUBSET_MAX_RANGES = 64


class Rule:
    def __init__(self, line):
        self.sel = Selector()
        self.policy = "none"
        self.when = "written"
        self.line = line
        self.uncertain = False  # ruling 64: evidence=uncertain
        self.mips = []          # ruling 65: need_mips= as [(lo, hi)], [] = all
        self.layers = []        # need_layers=


def subset_text(r):
    """afr_dep_profile.h Subset::text."""
    if not r:
        return "*"
    return ",".join(str(a) if a == b else "%d-%d" % (a, b) for a, b in r)


def _subset(v):
    """afr_dep_profile.h detail::parse_subset -> (error or None, ranges)."""
    if v == "*":
        return None, []
    if not v:
        return "bad_value", []
    out = []
    for part in v.split(","):
        dash = part.find("-")
        lo = _num(part if dash < 0 else part[:dash], SUBSET_MAX_INDEX)
        hi = lo if dash < 0 else _num(part[dash + 1:], SUBSET_MAX_INDEX)
        if lo is None or hi is None:
            return "bad_number", []
        if hi < lo or len(out) == SUBSET_MAX_RANGES:
            return "bad_value", []
        out.append((lo, hi))
    return None, out


class ReconEntry:
    def __init__(self, line):
        self.sig = ""
        self.name = ""
        self.ord = -1
        self.bytes = 0
        self.cls = "persistent"
        self.line = line


class Profile:
    def __init__(self):
        self.version = 0
        self.rules = []
        self.recon = []
        self.default = None
        self.errors = []
        self.fatal = False
        self.fatal_reason = ""
        self.has_name_rules = self.has_transfer = self.has_recon_rules = False


class _Tok:
    __slots__ = ("key", "val", "kv")

    def __init__(self):
        self.key = ""
        self.val = ""
        self.kv = False


def _tokenize(ln):
    """-> (tokens, error reason or None). Mirrors detail::tokenize."""
    out = []
    i, n = 0, len(ln)
    while i < n:
        while i < n and ln[i] in " \t":
            i += 1
        if i >= n or ln[i] == "#":
            break
        t = _Tok()
        cur = []
        quoted_any = False
        while i < n and ln[i] not in " \t":
            c = ln[i]
            if c == '"':
                quoted_any = True
                i += 1
                closed = False
                while i < n:
                    if ln[i] == "\\" and i + 1 < n and ln[i + 1] in '"\\':
                        cur.append(ln[i + 1])
                        i += 2
                    elif ln[i] == '"':
                        closed = True
                        i += 1
                        break
                    else:
                        cur.append(ln[i])
                        i += 1
                if not closed:
                    return out, "unterminated_quote"
                continue
            if c == "#":
                break
            if c == "=" and not t.kv and not quoted_any:
                t.kv = True
                t.key = "".join(cur)
                cur = []
                i += 1
                continue
            cur.append(c)
            i += 1
        t.val = "".join(cur)
        out.append(t)
        if i < n and ln[i] == "#":
            break
    return out, None


def _num(s, mx):
    if not s or len(s) > 20 or any(c < "0" or c > "9" for c in s):
        return None
    v = int(s)
    return v if v <= mx else None


def _err(line, reason, text):
    return "line %d: %s: %s" % (line, reason, text)


def _dim(s):
    if s == "*":
        return 0
    v = _num(s, 0xFFFFFFFF)
    return v if v else None


def _apply_kv(t, r, soft=None):
    """-> (error reason or None, is_selector, has_policy). soft: a list that gets "unknown_policy" when an unknown policy
    word is read as transfer (ruling 66)."""
    s = r.sel
    k, v = t.key, t.val
    if k in ("evidence", "need_mips", "need_layers"):
        if k == "evidence":
            if v not in ("uncertain", "needed"):
                return "bad_value", False, False
            r.uncertain = v == "uncertain"
            return None, False, False
        err, rng = _subset(v)
        if err:
            return err, False, False
        if k == "need_mips":
            r.mips = rng
        else:
            r.layers = rng
        return None, False, False
    if k in ("policy", "when"):
        if k == "policy":
            if v not in POLICIES:
                if not v:
                    return "bad_value", False, False
                if soft is not None:
                    soft.append("unknown_policy")
                v = "transfer"
            r.policy = v
            return None, False, True
        if v not in WHENS:
            return "bad_value", False, False
        r.when = v
        return None, False, False
    if k == "name":
        if not v:
            return "bad_value", True, False
        s.name_glob = v
    elif k == "sig":
        if not v:
            return "bad_value", True, False
        s.sig_glob = v
    elif k == "format":
        if not v:
            return "bad_value", True, False
        s.format = "" if v == "*" else v
    elif k == "ord":
        if v == "*":
            s.ord = -1
        else:
            n = _num(v, 0x7FFFFFFFFFFFFFFF)
            if n is None:
                return "bad_number", True, False
            s.ord = n
    elif k == "extent":
        parts = v.split("x")
        if len(parts) > 3:
            # The C++ loop parses the first three parts before it notices the fourth.
            for p in parts[:3]:
                if _dim(p) is None:
                    return "bad_number", True, False
            return "bad_value", True, False
        dims = []
        for p in parts:
            d = _dim(p)
            if d is None:
                return "bad_number", True, False
            dims.append(d)
        if len(dims) < 2:
            return "bad_value", True, False
        s.w, s.h = dims[0], dims[1]
        s.d = dims[2] if len(dims) > 2 else 0
    elif k in ("mips", "layers", "samples"):
        n = _num(v, 0xFFFFFFFF)
        if not n:
            return "bad_number", True, False
        setattr(s, k, n)
    elif k == "usage_has":
        bits = 0
        for f in v.split(","):
            b = USAGE_NAMES.get(f)
            if not b:
                return "bad_value", True, False
            bits |= b
        s.usage_has = bits
    elif k == "recon":
        if v not in RECON_SEL:
            return "bad_value", True, False
        s.recon = v
    else:
        return "unknown_key", False, False
    s.count += 1
    return None, True, False


def parse_profile(data):
    """data: bytes or str (str is taken as latin-1 text). -> Profile."""
    if isinstance(data, str):
        data = data.encode("latin-1")
    p = Profile()
    if len(data) > MAX_BYTES:
        p.fatal = True
        p.fatal_reason = "too_big"
        return p
    text = data.decode("latin-1")
    lines = text.split("\n")
    for idx, ln in enumerate(lines):
        line = idx + 1
        if ln.endswith("\r"):
            ln = ln[:-1]
        toks, terr = _tokenize(ln)

        def fatal(reason):
            p.fatal = True
            p.fatal_reason = _err(line, reason, ln)

        if terr:
            if not p.version:
                fatal(terr)
                return p
            p.errors.append(_err(line, terr, ln))
            continue
        if not toks:
            continue
        d0 = toks[0]
        if not p.version:
            if d0.kv or d0.val != "version":
                fatal("missing_version")
                return p
            if len(toks) != 2 or toks[1].kv or toks[1].val != "1":
                fatal("unsupported_version")
                return p
            p.version = 1
            continue
        if d0.kv:
            p.errors.append(_err(line, "unknown_directive", ln))
            continue
        dr = d0.val
        if dr == "version":
            p.errors.append(_err(line, "duplicate_version", ln))
            continue
        if dr == "buffer":
            p.errors.append(_err(line, "unsupported_in_2b", ln))
            continue
        if dr not in ("image", "default", "recon"):
            p.errors.append(_err(line, "unknown_directive", ln))
            continue
        err = None
        for i in range(1, len(toks)):
            if not toks[i].kv or not toks[i].key:
                err = "expected_key_value"
                break
            if any(toks[j].key == toks[i].key for j in range(1, i)):
                err = "duplicate_key"
                break
        if err:
            p.errors.append(_err(line, err, ln))
            continue
        if dr == "recon":
            e = ReconEntry(line)
            has = set()
            for t in toks[1:]:
                k, v = t.key, t.val
                if k == "sig":
                    has.add(k)
                    e.sig = v
                    if not v:
                        err = "bad_value"
                elif k == "ord":
                    has.add(k)
                    if v == "*":
                        e.ord = -1
                    else:
                        n = _num(v, 0x7FFFFFFFFFFFFFFF)
                        if n is None:
                            err = "bad_number"
                        else:
                            e.ord = n
                elif k == "name":
                    e.name = v
                elif k == "bytes":
                    n = _num(v, (1 << 64) - 1)
                    if n is None:
                        err = "bad_number"
                    else:
                        e.bytes = n
                elif k == "class":
                    has.add(k)
                    if v in RECON_CLASS:
                        e.cls = v
                    else:
                        err = "bad_value"
                else:
                    err = "unknown_key"
                if err:
                    break
            if not err and not {"sig", "ord", "class"} <= has:
                err = "missing_key"
            if err:
                p.errors.append(_err(line, err, ln))
                continue
            if len(p.recon) == MAX_RECON:
                fatal("too_many_recon")
                return p
            p.recon.append(e)
            continue
        r = Rule(line)
        has_policy = any_sel = False
        soft = []
        for t in toks[1:]:
            err, is_sel, pol = _apply_kv(t, r, soft)
            has_policy |= pol
            any_sel |= is_sel and not err
            if err:
                break
        if not err and dr == "default" and any_sel:
            err = "selector_in_default"
        if not err and dr == "image" and not any_sel:
            err = "no_selector"
        if not err and not has_policy:
            err = "no_policy"
        if not err and dr == "default" and p.default is not None:
            err = "duplicate_default"
        if err:
            p.errors.append(_err(line, err, ln))
            continue
        if soft:
            p.errors.append(_err(line, soft[0], ln))  # kept: read as policy=transfer
        if r.policy in ("transfer", "own", "own_pair"):
            p.has_transfer = True
        if dr == "default":
            p.default = r
            continue
        if len(p.rules) == MAX_RULES:
            fatal("too_many_rules")
            return p
        if r.sel.name_glob:
            p.has_name_rules = True
        if r.sel.recon != "off":
            p.has_recon_rules = True
        p.rules.append(r)
    if not p.version:
        p.fatal = True
        p.fatal_reason = "missing_version"
    return p


def quote(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def _dump_rule(d, r):
    s = r.sel
    return ("%s line=%d name=%s sig=%s format=%s ord=%d w=%d h=%d d=%d mips=%d layers=%d samples=%d usage_has=0x%x recon=%s policy=%s "
            "when=%s evidence=%s need_mips=%s need_layers=%s\n") % (
        d, r.line, quote(s.name_glob), quote(s.sig_glob), quote(s.format), s.ord, s.w, s.h, s.d, s.mips, s.layers, s.samples,
        s.usage_has, s.recon, r.policy, r.when, "uncertain" if r.uncertain else "needed", subset_text(r.mips), subset_text(r.layers))


def dump_profile(p):
    """The canonical dump (afr_dep_profile.h dump_profile), as latin-1 text."""
    o = "version %d\n" % p.version
    o += "fatal %s %s\n" % ("1" if p.fatal else "0", quote(p.fatal_reason))
    if p.fatal:
        return o
    o += "flags name_rules=%d transfer=%d recon_rules=%d\n" % (p.has_name_rules, p.has_transfer, p.has_recon_rules)
    for r in p.rules:
        o += _dump_rule("rule", r)
    if p.default is not None:
        o += _dump_rule("default", p.default)
    for e in p.recon:
        o += "recon line=%d sig=%s name=%s ord=%d bytes=%d class=%s\n" % (e.line, quote(e.sig), quote(e.name), e.ord, e.bytes, e.cls)
    for e in p.errors:
        o += "error %s\n" % e
    return o


# ---- reading layer logs ----------------------------------------------------------------------------------------
LINE_RE = re.compile(r"^(?:\d+ T\d+/.*? (?:INFO|WARN|WARNING|ERROR|DEBUG|TRACE|FATAL) )?(AFR_[A-Z0-9_]+)(?: (.*))?$")
KV_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)=("(?:[^"\\]|\\.)*"|\S*)')

# Recon classes (P5 AFR_DEP_TOP class=) as profile recon classes. static: written once, read for many frames, so stale on
# the device that did not write it in every frame of the other parity: a dependency. uav: possibly rewritten by a shader
# without a discard: unknown. xfer_only: replicated writes only, current on both: transient.
CLASS_MAP = {"persistent": "persistent", "static": "persistent", "unknown": "unknown", "uav": "unknown",
             "transient": "transient", "xfer_only": "transient"}


def _kv(rest):
    kv = {}
    for k, v in KV_RE.findall(rest or ""):
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = re.sub(r"\\(.)", r"\1", v[1:-1])
        kv[k] = v
    return kv


def _split_comment(text):
    """Rule text and its '#' comment (the first '#' outside quotes)."""
    q = False
    i = 0
    while i < len(text):
        c = text[i]
        if q and c == "\\" and i + 1 < len(text):
            i += 2
            continue
        if c == '"':
            q = not q
        elif c == "#" and not q:
            return text[:i].rstrip(), text[i + 1:].strip()
        i += 1
    return text.rstrip(), ""


def _sig_from_fields(kv):
    """A signature glob from P5's AFR_DEP_TOP fields when the line carries no sig= (type, flags and tiling unknown)."""
    try:
        fmt = kv["fmt"]
        ext = kv["extent"]
        usage = int(kv["usage"], 0)
        mips, layers, samples = int(kv["mips"]), int(kv["layers"]), int(kv["samples"])
    except (KeyError, ValueError):
        return None
    if fmt in ("", "-") or not re.fullmatch(r"\d+x\d+x\d+", ext):
        return None
    return "*:%s:%s:m%d:l%d:s%d:u0x%x:f*:t*" % (fmt, ext, mips, layers, samples, usage)


class LogData:
    def __init__(self):
        self.suggest = []    # (rule text, comment) in log order
        self.recon = []      # recon line texts, de-duplicated, in table order
        self.skipped = 0     # table rows that could not become a recon line
        self.buffers = 0     # buffer rows (not profiled in Stage 2b)


def read_logs(paths):
    d = LogData()
    tops = {}    # dev -> list of blocks; a block is [why, [kv...]]
    images = []  # P6-form AFR_DEP kind=image rows
    for path in paths:
        with open(path, "rb") as f:
            for raw in f:
                ln = raw.decode("latin-1").rstrip("\r\n")
                m = LINE_RE.match(ln)
                if not m:
                    continue
                tag, rest = m.group(1), m.group(2) or ""
                if tag == "AFR_PROFILE_SUGGEST":
                    d.suggest.append(_split_comment(rest.strip()))
                elif tag == "AFR_DEP_TOP":
                    kv = _kv(rest)
                    dev = kv.get("dev", "")
                    blocks = tops.setdefault(dev, [])
                    rank = int(kv.get("rank", "0") or 0)
                    why = kv.get("why", "")
                    if not blocks or rank <= 1 or blocks[-1][0] != why or rank <= blocks[-1][2]:
                        blocks.append([why, [], 0])
                    blocks[-1][1].append(kv)
                    blocks[-1][2] = rank
                elif tag == "AFR_DEP":
                    kv = _kv(rest)
                    if kv.get("kind") in ("image", "img"):
                        images.append(kv)
    rows = list(images)
    for dev in sorted(tops):
        blocks = tops[dev]
        destroy = [b for b in blocks if b[0] == "destroy"]
        rows.extend((destroy or blocks)[-1][1])
    seen = set()
    for kv in rows:
        if kv.get("kind") not in ("img", "image"):
            d.buffers += kv.get("kind") == "buf"
            continue
        sig = kv.get("sig") or _sig_from_fields(kv)
        cls = CLASS_MAP.get(kv.get("class", ""))
        if not sig or not cls:
            d.skipped += 1
            continue
        ordv = kv.get("ord", "*")
        if ordv != "*" and _num(ordv, 0x7FFFFFFFFFFFFFFF) is None:
            ordv = "*"
        name = kv.get("name", "")
        if name == "-":
            name = ""
        line = "recon sig=%s ord=%s" % (sig, ordv)
        if name:
            line += " name=%s" % quote(name)
        if _num(kv.get("bytes", ""), (1 << 64) - 1) is not None:
            line += " bytes=%s" % kv["bytes"]
        line += " class=%s" % cls
        key = (sig, ordv, name)
        if key in seen:
            continue
        seen.add(key)
        d.recon.append(line)
    return d


HDR_WRITTEN = "# written by afr_profile.py make from "
HDR_SUGGEST = "# Audit suggestions (AFR_PROFILE_SUGGEST). They come first: the first matching rule wins."
HDR_OLD = "# Rules of the previous profile, unchanged."
HDR_RECON_RULE = "# The recon's persistent images are transferred; edit or remove to taste."
HDR_RECON = "# Recon table (images a run reported; data for the recon= selector)."
_OWN_HEADERS = (HDR_SUGGEST, HDR_OLD, HDR_RECON_RULE, HDR_RECON)


def make_profile(logs, old_text=None):
    """-> (profile text, notes). old_text: the previous profile (bytes or str) or None."""
    data = read_logs(logs)
    notes = []
    old_lines = []
    old_recon = []
    old_has_recon_rule = False
    old_rules = set()
    if old_text is not None:
        if isinstance(old_text, str):
            old_text = old_text.encode("latin-1")
        old = parse_profile(old_text)
        if old.fatal:
            raise ValueError("old profile is not usable: %s" % old.fatal_reason)
        old_has_recon_rule = old.has_recon_rules
        version_seen = False
        for ln in old_text.decode("latin-1").split("\n"):
            ln = ln.rstrip("\r")
            toks, _ = _tokenize(ln)
            if toks and not toks[0].kv and toks[0].val == "version" and not version_seen:
                version_seen = True
                continue
            if toks and not toks[0].kv and toks[0].val == "recon":
                old_recon.append(ln)
                continue
            if ln.startswith(HDR_WRITTEN) or ln in _OWN_HEADERS:
                continue  # this tool's own headers: written afresh below
            old_lines.append(ln)
            if toks and not toks[0].kv and toks[0].val == "image":
                old_rules.add(_split_comment(ln.strip())[0])
        # Blank lines left where the headers were: collapse runs, trim the ends.
        squeezed = []
        for ln in old_lines:
            if ln.strip() or (squeezed and squeezed[-1].strip()):
                squeezed.append(ln)
        while squeezed and not squeezed[-1].strip():
            squeezed.pop()
        old_lines = squeezed
    out = ["version 1", HDR_WRITTEN + ", ".join(os.path.basename(x) for x in logs)]
    sugg = {}
    for rule, comment in data.suggest:
        if rule in old_rules:
            continue
        if rule in sugg:
            del sugg[rule]  # keep the last report (its counts are the latest), in its place
        sugg[rule] = comment
    has_recon_rule = old_has_recon_rule
    if sugg:
        out.append("")
        out.append(HDR_SUGGEST)
        for rule, comment in sugg.items():
            if comment:
                out.append("# " + comment)
            out.append(rule)
            has_recon_rule |= " recon=" in " " + rule
    if old_lines:
        out.append("")
        out.append(HDR_OLD)
        out.extend(old_lines)
    recon = data.recon
    if not recon and old_recon:
        recon = old_recon
        notes.append("no recon table in the log: the previous profile's recon lines are kept")
    if recon and not has_recon_rule:
        out.append("")
        out.append(HDR_RECON_RULE)
        out.append("image recon=persistent policy=transfer")
    if recon:
        out.append("")
        out.append(HDR_RECON)
        out.extend(recon)
    if data.skipped:
        notes.append("%d recon row(s) skipped: no signature fields or an unknown class" % data.skipped)
    if data.buffers:
        notes.append("%d buffer row(s) ignored: buffers are not profiled in Stage 2b" % data.buffers)
    if not sugg and not data.recon:
        notes.append("the log has no AFR_PROFILE_SUGGEST and no recon image table")
    text = "\n".join(out) + "\n"
    check = parse_profile(text)
    if check.fatal:
        raise ValueError("generated profile does not parse: %s" % check.fatal_reason)
    for e in check.errors:
        notes.append("generated profile: " + e)
    return text, notes


def summary(p, path):
    """The layer's AFR_PROFILE line for this file."""
    if p.fatal:
        return "AFR_PROFILE state=error path=%s reason=%s" % (path, quote(p.fatal_reason))
    return "AFR_PROFILE state=ok path=%s version=%d rules=%d recon=%d default=%s errors=%d name_rules=%d" % (
        path, p.version, len(p.rules), len(p.recon), p.default.policy if p.default else "-", len(p.errors), p.has_name_rules)


def _read(path):
    if path == "-":
        return sys.stdin.buffer.read()
    with open(path, "rb") as f:
        return f.read()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    mk = sub.add_parser("make", help="write a profile from layer logs")
    mk.add_argument("--log", action="append", required=True, help="layer log (repeatable)")
    mk.add_argument("--profile", help="the previous profile, kept as it is")
    mk.add_argument("--out", required=True, help="output path ('-' for stdout)")
    ck = sub.add_parser("check", help="parse a profile, print its errors")
    ck.add_argument("--profile", required=True)
    dp = sub.add_parser("dump", help="canonical dump (as tools/wdb_profile_check)")
    dp.add_argument("--profile", required=True)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "make":
            text, notes = make_profile(a.log, _read(a.profile) if a.profile else None)
            if a.out == "-":
                sys.stdout.write(text)
            else:
                with open(a.out, "wb") as f:
                    f.write(text.encode("latin-1"))
            for n in notes:
                print("afr_profile: " + n, file=sys.stderr)
            return 0
        p = parse_profile(_read(a.profile))
        if a.cmd == "dump":
            sys.stdout.buffer.write(dump_profile(p).encode("latin-1"))
        else:
            print(summary(p, a.profile))
            for e in p.errors:
                print("AFR_PROFILE_ERROR " + e)
        return 2 if p.fatal else 1 if p.errors else 0
    except (OSError, ValueError) as e:
        print("afr_profile: %s" % e, file=sys.stderr)
        return 3


if __name__ == "__main__":
    sys.exit(main())
