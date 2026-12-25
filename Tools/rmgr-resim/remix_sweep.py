#!/usr/bin/env python3
"""Pick k for a Remix .rmgr: the scene seed is the file's rngSeed stepped back k LCG draws.

Runs inject.py --remix --align-start --scene-k K for K = 0..--max-k with a frame cap and
ranks the K values by the first real divergence frame (later is better). Then optionally runs
the whole match with the winner. Prints one JSON line.

    python3 -I remix_sweep.py --rmgr M.rmgr --out DIR --tag T [--jobs 2] [--full] -- <inject.py common args incl --krec>
"""
import argparse
import concurrent.futures as cf
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
NEVER = 10 ** 9


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    for line in p.stdout.splitlines():
        if line.startswith("RESULT "):
            return json.loads(line[7:])
    return {"summary": "no result", "stderr": p.stderr[-300:]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rmgr", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--max-k", type=int, default=64)
    ap.add_argument("--cap", type=int, default=600)
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--full", action="store_true", help="after the sweep, re-simulate the whole match with the best k")
    ap.add_argument("--extra", default="", help="extra inject.py args, space separated")
    ap.add_argument("common", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    common = [x for x in a.common if x != "--"]
    base = [sys.executable, "-I", os.path.join(HERE, "inject.py")] + common + [
        "--rmgr", a.rmgr, "--out", a.out, "--remix", "--align-start"] + a.extra.split()

    def with_workdir(tag):
        wd = os.path.join(a.out, "wd_" + tag)
        os.makedirs(wd, exist_ok=True)
        cmd = list(base)
        cmd[cmd.index("--workdir") + 1] = wd  # the core config dir is per process
        return cmd

    def one(k):
        tag = "%s_k%d" % (a.tag, k)
        r = run(with_workdir(tag) + ["--tag", tag, "--scene-k", str(k), "--cap", str(a.cap)])
        f = r.get("first")
        return k, (f[0] if f else NEVER)

    with cf.ThreadPoolExecutor(a.jobs) as ex:
        rows = list(ex.map(one, range(a.max_k + 1)))
    ranked = sorted(rows, key=lambda t: (-t[1], t[0]))
    out = {"tag": a.tag, "sweep_cap": a.cap,
           "ranking": [(k, None if f == NEVER else f) for k, f in ranked[:6]],
           "all": {k: (None if f == NEVER else f) for k, f in rows}}
    if a.full:
        best = ranked[0][0]
        out["best_k"] = best
        out["full"] = run(with_workdir(a.tag + "_full") + ["--tag", a.tag, "--scene-k", str(best)])
    print("SWEEP " + json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
