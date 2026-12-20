#!/usr/bin/env python3
"""Sorts AddressSanitizer / LeakSanitizer / UndefinedBehaviorSanitizer / ThreadSanitizer reports into the layer's and the
rest (scripts/test-sanitize-lavapipe.sh).

    classify.py --run <label> --layer <module basename> [--rules <driver rules>] [--findings <file>] <report files...>

A report is the layer's ("class=layer") when a frame of one of its relevant stacks is in the layer's module (or, for a frame
the symbolizer printed without a module, in src/layer/). The relevant stacks:
  - ThreadSanitizer: the stacks of the accesses / lock acquisitions; not the "Location is ... allocated by", "Thread T<n>
    created by" or "Mutex M<n> created at" stacks (an allocation or a thread start in the layer does not make a race the
    layer's).
  - AddressSanitizer errors, UndefinedBehaviorSanitizer: every stack of the report.
  - LeakSanitizer: the allocation stack.
Every application Vulkan call passes through the layer, so "has a layer frame" also catches a driver bug reached through the
layer's forwarding: each such report is a finding to be analysed, never dropped here.

A report without a layer frame is "class=suppressed rule=<rule>" when it matches a rule of --rules (ThreadSanitizer only:
a runtime TSan suppression matches any frame of any stack of a report, so it would also hide a race between the layer and
the driver; the rules are therefore applied here, and only to reports that have no layer frame), else "class=other" (the
test tool's own, or a driver report no rule names yet). A ThreadSanitizer report one of whose access stacks could not be
restored ("[failed to restore the stack]", or an access section without frames) is never suppressed: the missing access
may be the layer's; it is "class=other note=unrestored-stack". LeakSanitizer reports are suppressed at run time
(scripts/sanitize/lsan.supp: those entries name allocations that cannot come from the layer); what remains is classified as
above.

Output, one line per report and one summary line:
    SAN_REPORT run=<label> kind=<kind> class=<class> [rule=<rule> | note=unrestored-stack] sig=<signature> layer_frame=<func@file:line|-> file=<file>
    SAN_SUMMARY run=<label> reports=<n> layer=<n> suppressed=<n> other=<n>
--findings appends the full text of every class=layer report to <file>. Exit status 0 (the caller reads the summary).
"""
import argparse
import os
import re
import sys

FRAME = re.compile(r"^\s*#(\d+)\s+0x[0-9a-fA-F]+\s*(.*)$")
TSAN_HEAD = re.compile(r"^WARNING: ThreadSanitizer: (.+?)(?: \(pid=\d+\))?\s*$")
ASAN_HEAD = re.compile(r"^==\d+==ERROR: (AddressSanitizer|LeakSanitizer): (.+?)(?: on address .*)?$")
LEAK_HEAD = re.compile(r"^(Direct|Indirect) leak of (\d+) byte\(s\) in (\d+) object\(s\) allocated from:")
UBSAN_HEAD = re.compile(r"^(\S+?):(\d+):(\d+): runtime error: (.+)$")
SUMMARY = re.compile(r"^SUMMARY: (\w+): ")
# TSan section titles whose stacks are not an access (allocation, thread creation, mutex creation).
TSAN_NOT_ACCESS = re.compile(r"^\s*(Location is|Thread T\d+|Mutex M\d+ \(.*\) created at|Mutex M\d+ created at|As if synchronized)")
# A TSan access section ("Write of size 8 at ... by thread T3:", "Previous atomic read of size 1 ... by main thread ...:").
TSAN_ACCESS = re.compile(r"^\s*(Previous )?(atomic )?(read|write)\b.* by (main )?thread", re.IGNORECASE)
RUNTIME_MODULES = ("libasan", "libtsan", "libubsan", "liblsan", "libc.so", "libstdc++", "libgcc_s", "ld-linux")


def parse_frame(text):
    """`in func file:line:col {module}` or `(module+0x..)`: returns (func, loc, module)."""
    module = ""
    m = re.search(r"\{([^}]*)\}\s*$", text)
    if m:
        module = m.group(1)
        text = text[: m.start()].rstrip()
    func = ""
    loc = ""
    m = re.match(r"in (.+?) (\S+:\d+(?::\d+)?|\(.*\))\s*$", text)
    if m:
        func, loc = m.group(1), m.group(2)
    else:
        m = re.match(r"in (.+)$", text)
        if m:
            func = m.group(1)
        else:
            loc = text.strip()
    if not module:
        m = re.search(r"\(([^()+]+)\+0x[0-9a-fA-F]+\)", text)
        if m:
            module = m.group(1)
    if loc.startswith("(") and "BuildId" in loc:
        loc = re.sub(r"\s*\(BuildId: [0-9a-f]+\)", "", loc)
    return func, loc, module


class Report:
    def __init__(self, kind, path):
        self.kind = kind
        self.path = path
        self.lines = []
        self.sections = []  # [title, [frames]]

    def add(self, line):
        self.lines.append(line)
        m = FRAME.match(line)
        if m:
            if not self.sections:
                self.sections.append(["", []])
            self.sections[-1][1].append(parse_frame(m.group(2)))
        elif line.strip():
            self.sections.append([line.rstrip(), []])

    def unrestored(self):
        """ThreadSanitizer could not show an access stack ("[failed to restore the stack]": the access is older than its
        history; or an access section with no frames). The missing access may be the layer's, so the report must not be
        suppressed by a rule that matches the other access's frames."""
        if not self.kind.startswith("tsan:"):
            return False
        if any("failed to restore the stack" in l for l in self.lines):
            return True
        return any(TSAN_ACCESS.match(t) and not frames for t, frames in self.sections)

    def relevant(self):
        if self.kind.startswith("tsan:"):
            return [s for s in self.sections if s[1] and not TSAN_NOT_ACCESS.match(s[0])]
        return [s for s in self.sections if s[1]]


def split_reports(path):
    """The reports in one sanitizer log file (log_path=<prefix> writes <prefix>.<pid>)."""
    out = []
    cur = None
    leak_block = False
    try:
        with open(path, errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return out
    for line in lines:
        m = TSAN_HEAD.match(line)
        if m:
            cur = Report("tsan:" + m.group(1).replace(" ", "-"), path)
            out.append(cur)
            cur.add(line)
            continue
        m = ASAN_HEAD.match(line)
        if m:
            if m.group(1) == "LeakSanitizer":
                leak_block = True
                cur = None
            else:
                leak_block = False
                cur = Report("asan:" + m.group(2).split()[0], path)
                out.append(cur)
                cur.add(line)
            continue
        m = LEAK_HEAD.match(line)
        if m and leak_block:
            cur = Report("leak:" + m.group(1).lower(), path)
            out.append(cur)
            cur.add(line)
            continue
        m = UBSAN_HEAD.match(line)
        if m:
            # "signed integer overflow: ...", "load of misaligned address ...", "member access within null pointer ...":
            # the words before the first colon or address / value.
            what = re.split(r":| 0x| for type| of type", m.group(4))[0].lower()
            cur = Report("ubsan:" + re.sub(r"[^a-z]+", "-", what).strip("-")[:40], path)
            out.append(cur)
            cur.add(line)
            continue
        if SUMMARY.match(line) or line.startswith("Suppressions used:") or line.startswith("-----------"):
            if cur is not None:
                cur.add(line)
            cur = None
            if line.startswith("Suppressions used:"):
                leak_block = False
            continue
        if cur is not None:
            cur.add(line)
    return out


def is_layer(frame, layer):
    func, loc, module = frame
    if module:
        return os.path.basename(module) == layer
    return "/src/layer/" in loc


def is_runtime(frame):
    func, loc, module = frame
    base = os.path.basename(module) if module else ""
    if any(base.startswith(r) for r in RUNTIME_MODULES):
        return True
    return "libsanitizer" in loc or func.startswith("__interceptor_") or func.startswith("__tsan_") or func.startswith("__asan_")


def fmt(frame):
    func, loc, module = frame
    loc = re.sub(r"^/src/", "", loc)
    func = re.sub(r"\(.*", "", func) or "?"
    return "%s@%s" % (func.replace(" ", ""), loc or os.path.basename(module) or "?")


def load_rules(path):
    """Lines `<type>:<pattern>` (TSan suppression syntax, type `race` | `thread` | `mutex` | `deadlock` | `signal` | `*`);
    comments (#) carry the justification. A rule matches a report of its type when the pattern is a substring of a frame's
    function, location or module in any stack of the report."""
    rules = []
    if not path:
        return rules
    with open(path) as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line or ":" not in line:
                continue
            t, pat = line.split(":", 1)
            rules.append((t.strip(), pat.strip()))
    return rules


def rule_type(kind):
    k = kind.split(":", 1)[1]
    if k.startswith("data-race"):
        return "race"
    if k.startswith("lock-order"):
        return "deadlock"
    if "thread" in k:
        return "thread"
    if "mutex" in k:
        return "mutex"
    if "signal" in k:
        return "signal"
    return k


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", required=True)
    ap.add_argument("--layer", default="libVkLayer_wdb_afr.so")
    ap.add_argument("--rules", default="")
    ap.add_argument("--findings", default="")
    ap.add_argument("files", nargs="*")
    a = ap.parse_args()
    rules = load_rules(a.rules)
    counts = {"layer": 0, "suppressed": 0, "other": 0}
    found = []
    n = 0
    for path in a.files:
        for r in split_reports(path):
            n += 1
            rel = r.relevant()
            layer_frames = [fr for s in rel for fr in s[1] if is_layer(fr, a.layer)]
            first_any = next((fr for s in rel for fr in s[1] if not is_runtime(fr)), None)
            sig_frame = layer_frames[0] if layer_frames else first_any
            sig = "%s|%s" % (r.kind, fmt(sig_frame) if sig_frame else "-")
            cls, rule = "other", ""
            if layer_frames:
                cls = "layer"
            elif r.unrestored():
                cls, rule = "other", "unrestored-stack"
            elif r.kind.startswith("tsan:"):
                t = rule_type(r.kind)
                frames = [fr for s in r.sections for fr in s[1]]
                for rt, pat in rules:
                    if rt not in (t, "*"):
                        continue
                    if any(pat in fr[0] or pat in fr[1] or pat in fr[2] for fr in frames):
                        cls, rule = "suppressed", "%s:%s" % (rt, pat)
                        break
            counts[cls] += 1
            print("SAN_REPORT run=%s kind=%s class=%s%s sig=%s layer_frame=%s file=%s"
                  % (a.run, r.kind, cls, (" note=" if cls == "other" else " rule=") + rule if rule else "", sig.replace(" ", ""),
                     fmt(layer_frames[0]) if layer_frames else "-", path))
            if cls == "layer":
                found.append(r)
    print("SAN_SUMMARY run=%s reports=%d layer=%d suppressed=%d other=%d" % (a.run, n, counts["layer"], counts["suppressed"], counts["other"]))
    if a.findings and found:
        with open(a.findings, "a") as f:
            for r in found:
                f.write("==== run=%s kind=%s file=%s\n" % (a.run, r.kind, r.path))
                f.write("\n".join(r.lines) + "\n\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
