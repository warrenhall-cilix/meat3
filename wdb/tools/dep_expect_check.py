#!/usr/bin/env python3
"""Stage 2b P5: compares wdb_smoke dep_history's DEP_EXPECT lines with the layer's AFR_DEP lines of the same frame.

    dep_expect_check.py <wdb_smoke stdout> <layer log>...

Every key of a DEP_EXPECT line (but scenario and frame) must equal the same key of `AFR_DEP dev=.. frame=<k>` in the layer log
that has AFR_DEP lines (one process created the scenario's device). Prints the first mismatches and a summary line
`DEP_CHECK frames=<n> keys=<n> bad=<n> missing=<n>`; exit 1 on any mismatch or a missing frame, 2 on unusable input.
Used by scripts/test-afr-lavapipe.sh step 13 and the kit step dep_recon (scripts/run_stage2.sh).
"""
import re
import sys

KV = re.compile(r"(\w+)=(\S+)")


def kv(line):
    return dict(KV.findall(line))


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    expect = {}
    with open(argv[1], errors="replace") as f:
        for line in f:
            if line.startswith("DEP_EXPECT "):
                d = kv(line)
                expect[int(d.pop("frame"))] = {k: v for k, v in d.items() if k != "scenario"}
    got = {}
    for path in argv[2:]:
        with open(path, errors="replace") as f:
            for line in f:
                i = line.find(" AFR_DEP dev=")
                if i < 0:
                    continue
                d = kv(line[i:])
                got[int(d["frame"])] = d
    if not expect:
        print("DEP_CHECK no DEP_EXPECT line", file=sys.stderr)
        return 2
    bad = missing = keys = shown = 0
    for k in sorted(expect):
        if k not in got:
            missing += 1
            if shown < 8:
                print("  frame %d: no AFR_DEP line" % k)
                shown += 1
            continue
        for key, want in expect[k].items():
            keys += 1
            have = got[k].get(key)
            if have != want:
                bad += 1
                if shown < 8:
                    print("  frame %d: %s=%s expected %s" % (k, key, have, want))
                    shown += 1
    print("DEP_CHECK frames=%d keys=%d bad=%d missing=%d" % (len(expect), keys, bad, missing))
    return 1 if bad or missing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
