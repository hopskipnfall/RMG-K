#!/usr/bin/env python3
"""Run control comparisons and injection variants for every .rmgr of a session.

For each rmgr (sorted by name == match order):
  control   compare <control-dir>/matchNN.pkl (from control.py) with the rmgr
  negative  inject.py --no-seed  (different route, settings only), capped
  seed      inject.py seed only (after-first-draw), capped
  timers    inject.py seed + Dream Land timers copied from the control run, whole match
Prints one JSON line per result to --results. Runs --jobs processes at a time.
"""
import argparse
import concurrent.futures as cf
import glob
import json
import os
import pickle
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import compare
import rmgr_read as R


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    for line in p.stdout.splitlines():
        if line.startswith("RESULT "):
            return json.loads(line[7:])
    return {"summary": "no result", "stderr": p.stderr[-300:]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rmgr-dir", required=True)
    ap.add_argument("--control-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--results", required=True)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--cap", type=int, default=4000)
    ap.add_argument("--only", default="")
    ap.add_argument("--variants", default="negative,seed,timers,scene")
    ap.add_argument("common", nargs=argparse.REMAINDER, help="-- then the common args plus --krec")
    a = ap.parse_args()
    common = [x for x in a.common if x != "--"]
    files = sorted(glob.glob(os.path.join(a.rmgr_dir, "*.rmgr")))
    only = {int(x) for x in a.only.split(",") if x}
    jobs = []
    rows = {}
    for n, f in enumerate(files, 1):
        if only and n not in only:
            continue
        row = rows[n] = {"match": n, "rmgr": os.path.basename(f)}
        cp = os.path.join(a.control_dir, "match%02d.pkl" % n)
        timers = scene_seed = None
        if os.path.exists(cp):
            m = pickle.load(open(cp, "rb"))
            res = compare.diff(m, R.load(f))
            row["control"] = {"summary": compare.summary_line(res), "frames_differing": res["frames_differing"],
                              "first": res["first"], "nframes": res["nframes"],
                              "seed_changes": [x[0] for x in m["seed_log"]]}
            timers = m.get("f0_timers")
            scene_seed = m.get("scene_seed")
        base = [sys.executable, "-I", os.path.join(HERE, "inject.py")] + common + ["--rmgr", f, "--out", a.out]
        if os.path.exists(cp):
            base += ["--control", cp]
        if n == 1:
            base += ["--route-open", "2"]
        if "negative" in a.variants:
            jobs.append((n, "negative", base + ["--tag", "m%02d_neg" % n, "--no-seed", "--cap", str(a.cap)]))
        if "seed" in a.variants:
            jobs.append((n, "seed", base + ["--tag", "m%02d_seed" % n, "--seed-phase", "after-first-draw",
                                           "--cap", str(a.cap)]))
        if "timers" in a.variants and timers:
            jobs.append((n, "timers", base + ["--tag", "m%02d_timers" % n, "--seed-phase", "after-first-draw",
                                             "--timers", ",".join(str(x) for x in timers)]))
        if "scene" in a.variants and scene_seed is not None:
            ss = scene_seed - (1 << 32) if scene_seed >> 31 else scene_seed
            jobs.append((n, "scene", base + ["--tag", "m%02d_scene" % n, "--scene-seed", str(ss)]))
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        futs = {ex.submit(run, c): (n, v) for n, v, c in jobs}
        for fu in cf.as_completed(futs):
            n, v = futs[fu]
            rows[n][v] = fu.result()
            with open(a.results, "w") as out:
                json.dump([rows[k] for k in sorted(rows)], out)
            print(n, v, rows[n][v].get("summary"), flush=True)


if __name__ == "__main__":
    main()
