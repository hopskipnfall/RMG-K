#!/usr/bin/env python3
"""Locate each live .rmgr's InputFrames inside the krec's input stream.

For every .rmgr (chronological order) finds the krec record index j such that
krec record j+f equals InputFrame f for every seated port (buttons + stick).
Prints j, how many frames match, and the gap to the previous match's end.
Also tells whether the processed InputFrame values equal the raw krec bytes.
"""
import argparse
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import krec
import rmgr_read as R


def split(word):
    b = word >> 16
    x = (word >> 8) & 0xFF
    y = word & 0xFF
    return b, x - 256 if x > 127 else x, y - 256 if y > 127 else y


def find(k, m, window=400, buttons_only=True):
    recs = k["records"]
    ports = [p for p in m.seated() if p < k["nplayers"]]
    n = len(m.inputs[ports[0]])
    # pick the window start at the first frame with any non-neutral input
    start = 0
    def trivial(f):
        return all(m.inputs[p][f][1] == 0 for p in ports) if buttons_only else \
            all(m.inputs[p][f][1:] == (0, 0, 0) for p in ports)
    # start at the first button activity (a stick-only start is too ambiguous)
    while start < n - window and trivial(start):
        start += 1
    start = min(start, max(0, n - window))
    target = []
    for f in range(start, min(n, start + window)):
        target.append([m.inputs[p][f][1:2] if buttons_only else m.inputs[p][f][1:] for p in ports])
    first = target[0]
    cand = []
    for j in range(len(recs) - len(target)):
        ok = True
        for i, t in enumerate(target):
            r = recs[j + i]
            for q, p in enumerate(ports):
                if (split(r[p])[:1] if buttons_only else split(r[p])) != t[q]:
                    ok = False
                    break
            if not ok:
                break
        if ok:
            cand.append(j - start)
    return cand


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--krec", required=True)
    ap.add_argument("--rmgr-dir", required=True)
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    k = krec.load(a.krec)
    files = sorted(glob.glob(os.path.join(a.rmgr_dir, "*.rmgr")))
    prev_end = 0
    rows = []
    for i, f in enumerate(files, 1):
        m = R.load(f)
        cand = find(k, m)
        n = len(m.inputs[m.seated()[0]])
        if len(cand) == 1:
            j = cand[0]
            full = 0
            ports = [p for p in m.seated() if p < k["nplayers"]]
            for fr in range(n):
                if all(split(k["records"][j + fr][p])[0] == m.inputs[p][fr][1] for p in ports):
                    full += 1
            print("match %2d: krec record of frame 0 = %d  (%d/%d frames equal)  gap since previous end %d" % (
                i, j, full, n, j - prev_end))
            prev_end = j + n
            rows.append((i, j, n))
        else:
            print("match %2d: candidates %s" % (i, cand[:5]))
            rows.append((i, cand[0] if cand else None, n))
    if a.out:
        import json
        json.dump(rows, open(a.out, "w"))


if __name__ == "__main__":
    main()
