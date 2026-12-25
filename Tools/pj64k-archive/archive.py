#!/usr/bin/env python3
"""Batch workflow: Project64k krec -> RMG-K krec -> .rmgr, at two counter factors.

For each source krec this
  1. converts it at every counter factor (default 1 and 2),
  2. exports each converted krec to .rmgr files headlessly,
  3. scores each export with check.py,
  4. picks the counter factor that stayed in sync, or flags the session
     (both plausible / neither plausible / a step failed) for a human,
  5. writes a per-session report and a summary under the output directory.

Resumable: a step whose ``.ok`` marker exists is skipped; failed steps are
retried on the next run. ``--force`` redoes everything.

Output layout (everything stays under --out):
    sessions/<name>/cf<N>/convert/        converter output (<name>.krec, .krec.json)
    sessions/<name>/cf<N>/rmgr/           exported <name>-1.rmgr, -2, ...
    sessions/<name>/cf<N>/check.json      check.py result for that counter factor
    sessions/<name>/report.json, report.md
    index.json, REPORT.md

Both external commands are templates, split like a shell command line and
then formatted; placeholders:
    --convert-cmd   {python} {convert} {src} {cf} {out_dir}
    --export-cmd    {rmg} {krec} {rom} {out_rmgr}
``{out_rmgr}`` is ``<dir>/<krec name>.rmgr``; the exporter writes
``<krec name>-1.rmgr``, ``-2``, ... next to it.

Python 3 standard library only.
"""

import argparse
import glob
import json
import os
import shlex
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import check  # noqa: E402
import players  # noqa: E402

DEFAULT_CONVERT_CMD = "{python} {convert} {src} --cf {cf} --cheats {cheats} --out {out_dir}"
DEFAULT_EXPORT_CMD = ("{rmg} --export-krec {krec} --export-rom {rom} "
                      "--export-rmgr-output {out_rmgr}")


# --- helpers -----------------------------------------------------------------

def run_cmd(template, values, log_path, timeout):
    """Run a command template; always write its output to log_path."""
    argv = [tok.format(**values) for tok in shlex.split(template)]
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    try:
        p = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout)
        out, code = p.stdout.decode("utf-8", "replace"), p.returncode
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode("utf-8", "replace") + "\n[timed out after %ss]" % timeout
        code = -1
    except OSError as e:
        out, code = "[could not run %s: %s]" % (argv[0], e), -2
    with open(log_path, "w") as f:
        f.write("$ %s\n[exit %d]\n%s" % (" ".join(shlex.quote(a) for a in argv), code, out))
    return code, out


def write_json(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f, indent=1)
    os.replace(tmp, path)


def find_sources(paths):
    out = []
    for p in paths:
        if os.path.isdir(p):
            for root, _, files in os.walk(p):
                out += [os.path.join(root, f) for f in files if f.lower().endswith(".krec")]
        else:
            out.append(p)
    return sorted(out)


def session_name(src):
    return os.path.splitext(os.path.basename(src))[0]


# --- one counter factor ------------------------------------------------------

def candidate_label(cf, cheats):
    """Directory/report name of a candidate: cf2 (the file's cheats), cf2-settei, cf1-none."""
    return "cf%d" % cf if cheats == "file" else "cf%d-%s" % (cf, cheats)


def parse_candidates(text):
    """"2,1,2:settei,2:none" -> [(2, "file"), (1, "file"), (2, "settei"), (2, "none")]."""
    out = []
    for tok in text.split(","):
        tok = tok.strip()
        if not tok:
            continue
        cf, _, cheats = tok.partition(":")
        cheats = cheats or "file"
        if cheats not in ("file", "none", "settei"):
            raise ValueError("unknown cheats mode %r in candidate %r" % (cheats, tok))
        out.append((int(cf), cheats))
    return out


def _finished_without_files(logs, rmgr_dir):
    """True if the export log shows a clean finish and it wrote no .rmgr file."""
    try:
        with open(os.path.join(logs, "export.log"), encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return False
    return ("[exit 0]" in text and "Replay export finished" in text
            and not glob.glob(os.path.join(rmgr_dir, "*.rmgr")))


def process_cf(args, src, name, cand, session_dir):
    """Convert, export and score one session at one candidate (counter factor, cheats)."""
    cf, cheats = cand
    label = candidate_label(cf, cheats)
    cf_dir = os.path.join(session_dir, label)
    conv_dir = os.path.join(cf_dir, "convert")
    rmgr_dir = os.path.join(cf_dir, "rmgr")
    logs = os.path.join(cf_dir, "logs")
    result = {"cf": cf, "cheats": cheats, "label": label, "dir": cf_dir, "status": "ok", "error": None}

    # 1. convert
    marker = os.path.join(conv_dir, ".ok")
    krec = None
    if args.force or not os.path.exists(marker):
        if os.path.isdir(conv_dir):
            for f in glob.glob(os.path.join(conv_dir, "*")):
                if os.path.isfile(f):
                    os.remove(f)
        os.makedirs(conv_dir, exist_ok=True)
        code, out = run_cmd(args.convert_cmd, {
            "python": sys.executable, "convert": args.convert, "src": src,
            "cf": cf, "cheats": cheats, "out_dir": conv_dir}, os.path.join(logs, "convert.log"), args.timeout)
        found = sorted(glob.glob(os.path.join(conv_dir, "*.krec")))
        if code != 0 or not found:
            result.update(status="convert_failed",
                          error="convert exit %d%s (see %s)" % (
                              code, "" if found else ", no .krec written",
                              os.path.join(logs, "convert.log")))
            return result
        open(marker, "w").close()
    found = sorted(glob.glob(os.path.join(conv_dir, "*.krec")))
    krec = os.path.join(conv_dir, name + ".krec")
    if not os.path.exists(krec):
        if len(found) != 1:
            result.update(status="convert_failed", error="cannot tell which .krec is the output")
            return result
        krec = found[0]
    krec_name = os.path.splitext(os.path.basename(krec))[0]
    result["krec"] = krec
    manifest = krec + ".json"
    if os.path.exists(manifest):
        result["manifest"] = manifest

    # 2. export
    marker = os.path.join(rmgr_dir, ".ok")
    if not args.force and not os.path.exists(marker) and _finished_without_files(logs, rmgr_dir):
        open(marker, "w").close()       # a run from before no-match exports got a marker
    if args.force or not os.path.exists(marker):
        if os.path.isdir(rmgr_dir):
            for f in glob.glob(os.path.join(rmgr_dir, "*")):
                if os.path.isfile(f):
                    os.remove(f)
        os.makedirs(rmgr_dir, exist_ok=True)
        code, out = run_cmd(args.export_cmd, {
            "rmg": args.rmg, "krec": krec, "rom": args.rom,
            "out_rmgr": os.path.join(rmgr_dir, krec_name + ".rmgr")},
            os.path.join(logs, "export.log"), args.timeout)
        files = glob.glob(os.path.join(rmgr_dir, "*.rmgr"))
        if code == 0 and not files and "Replay export finished" in out:
            # the export ran to the end of the krec and the recorder saw no VS match
            # (training or another mode, or nothing but menus)
            result.update(status="no_matches", error=None)
            open(marker, "w").close()
            return result
        if code != 0 or not files:
            result.update(status="export_failed",
                          error="export exit %d%s (see %s)" % (
                              code, "" if files else ", no .rmgr written",
                              os.path.join(logs, "export.log")))
            return result
        open(marker, "w").close()
    files = sorted(glob.glob(os.path.join(rmgr_dir, "*.rmgr")))
    if not files:           # a finished export (resumed) that recorded nothing
        result.update(status="no_matches", error=None)
        return result
    result["rmgr_files"] = files

    # 3. score (cheap, always redone so threshold changes show up)
    session_frames = humans = None
    if result.get("manifest"):
        try:
            with open(result["manifest"], encoding="utf-8") as f:
                man = json.load(f)
            session_frames, humans = man.get("frames") or None, man.get("players") or None
        except (OSError, ValueError):
            pass
    res = check.check_session(files, name, args.expect_parsed, session_frames, humans)
    write_json(os.path.join(cf_dir, "check.json"), check.to_json(res))
    result["check"] = res
    result["verdict"] = res["verdict"]
    result["score"] = res["score"]
    return result


# --- choosing and reporting --------------------------------------------------

def yield_of(r):
    """(matches with an ok verdict, their frames): what a candidate got right before it drifted."""
    ms = [m for m in r.get("check", {}).get("matches", []) if m["verdict"] == "ok"]
    return len(ms), sum(m["stats"]["frames"] for m in ms)


def choose(results):
    """Pick the counter factor. Returns (status, chosen_cf, best_guess_cf, note)."""
    good = [r for r in results if r["status"] == "ok"]
    empty = [r for r in results if r["status"] == "no_matches"]
    if not good and empty and len(empty) == len([r for r in results if r["status"] != "export_failed"]):
        return "no_matches", None, None, (
            "the export ran but recorded no VS match (training or another mode, or nothing but menus)")
    if not good:
        return "failed", None, None, "no candidate produced scoreable output"
    oks = [r for r in good if r["verdict"] == "ok"]
    # best first: the most frames in matches that look fine, then the lowest score, then the
    # preference order. A replay that desyncs early gets few frames of good matches.
    ranked = sorted(good, key=lambda r: (-yield_of(r)[1], r["score"], results.index(r)))
    if len(oks) == 1 and len(good) == len(results):
        return "in_sync", oks[0]["label"], oks[0]["label"], "only %s looks in sync" % oks[0]["label"]
    if len(oks) == 1:
        o = oks[0]
        return "single_ok_partial", None, o["label"], (
            "%s looks in sync but another candidate failed to run; "
            "check it before trusting this" % o["label"])
    if len(oks) > 1 and len({r["cf"] for r in oks}) == 1:
        # one counter factor, several cheat variants: the cheats do not matter here
        # (or the variants export the same matches); the file's own cheats come first
        return "in_sync", oks[0]["label"], oks[0]["label"], (
            "%s all look in sync at cf%d; %s (first in preference order) is chosen"
            % (", ".join(r["label"] for r in oks), oks[0]["cf"], oks[0]["label"]))
    if len(oks) > 1:
        return "both_ok", None, ranked[0]["label"], (
            "%s all look in sync; the check cannot tell them apart (%s is first in preference order). "
            "Compare the first match at each" % (", ".join(r["label"] for r in oks), oks[0]["label"]))
    best = ranked[0]
    return "neither_ok", None, best["label"], (
        "no candidate looks in sync; %s scores best (%s, score %d)"
        % (best["label"], best["verdict"], best["score"]))


def spot_checks(status, results, chosen, best_guess):
    """What a human should watch, as dicts."""
    out = []
    def flagged(r, why_prefix):
        for mm in r["check"]["matches"]:
            for rs in mm["reasons"]:
                if rs.level in (check.LEVEL_SUSPECT, check.LEVEL_DESYNC):
                    out.append({"cf": r["label"], "match": mm["index"], "file": mm["file"],
                                "frame": rs.frame if rs.frame is not None else 0,
                                "why": "%s%s: %s" % (why_prefix, rs.code, rs.detail)})
        for u in r["check"]["unreadable"]:
            out.append({"cf": r["label"], "match": None, "file": u["file"], "frame": 0,
                        "why": "%sunreadable export: %s" % (why_prefix, u["error"])})
        for rs in r["check"]["reasons"]:
            out.append({"cf": r["label"], "match": None, "file": None, "frame": 0,
                        "why": "%s%s: %s" % (why_prefix, rs.code, rs.detail)})
    if status == "in_sync":
        r = next(r for r in results if r["label"] == chosen)
        flagged(r, "")
    elif status in ("both_ok", "neither_ok", "single_ok_partial"):
        for r in results:
            if r["status"] != "ok":
                continue
            first = r["check"]["matches"][0] if r["check"]["matches"] else None
            if status == "both_ok" and first:
                out.append({"cf": r["label"], "match": first["index"], "file": first["file"],
                            "frame": 0, "why": "compare the first match's start at each counter factor"})
            else:
                flagged(r, "%s " % r["label"])
    return out


def summarize_cf(r):
    d = {"cf": r["cf"], "cheats": r["cheats"], "label": r["label"], "status": r["status"], "error": r.get("error")}
    if r["status"] == "ok":
        c = r["check"]
        d.update(verdict=c["verdict"], score=c["score"], match_count=c["match_count"],
                 ok_matches=yield_of(r)[0], ok_frames=yield_of(r)[1],
                 total_frames=c["total_frames"], unreadable=len(c["unreadable"]),
                 check=os.path.join(r["dir"], "check.json"))
    return d


def render_session_md(rep):
    L = ["# %s" % rep["name"], "",
         "Source: `%s`" % rep["source"], "",
         "**Result: %s**%s" % (rep["status"],
                               " (%s)" % rep["chosen"] if rep["chosen"] else ""),
         "", rep["note"], "",
         "| candidate | status | verdict | score | matches (ok) | match frames (ok) |", "|---|---|---|---|---|---|"]
    for c in rep["counter_factors"]:
        L.append("| %s | %s | %s | %s | %s | %s |" % (
            c["label"], c["status"], c.get("verdict", "-"), c.get("score", "-"),
            "%s (%s)" % (c["match_count"], c["ok_matches"]) if "ok_matches" in c else "-",
            "%s (%s)" % (c["total_frames"], c["ok_frames"]) if "ok_frames" in c else "-"))
    if rep["spot_checks"]:
        L += ["", "## Spot-check", ""]
        for s in rep["spot_checks"]:
            where = "match %s" % s["match"] if s["match"] else "session"
            fr = ", frame %d" % s["frame"] if s["match"] else ""
            f = " (`%s`)" % os.path.basename(s["file"]) if s["file"] else ""
            L.append("- %s, %s%s%s: %s" % (s["cf"], where, fr, f, s["why"]))
    return "\n".join(L) + "\n"


def process_session(args, src):
    name = session_name(src)
    session_dir = os.path.join(args.out, "sessions", name)
    results = []
    for cand in args.candidates:
        r = process_cf(args, src, name, cand, session_dir)
        results.append(r)
        if args.first_ok and r["status"] == "ok" and r["verdict"] == "ok":
            break       # later candidates are not tried
    status, chosen, best, note = choose(results)
    by_label = {r["label"]: r for r in results}
    rep = {
        "name": name, "source": src, "status": status, "chosen": chosen,
        "chosen_cf": by_label[chosen]["cf"] if chosen else None,
        "chosen_cheats": by_label[chosen]["cheats"] if chosen else None,
        "best_guess": best, "best_guess_cf": by_label[best]["cf"] if best else None,
        "tried": [r["label"] for r in results], "note": note,
        "needs_human": status != "in_sync" or any(
            mm["verdict"] != "ok" for r in results if r["label"] == chosen
            for mm in r["check"]["matches"]),
        "counter_factors": [summarize_cf(r) for r in results],
        "spot_checks": spot_checks(status, results, chosen, best),
        "generated": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    if args.good_dir:
        if name in args.accept_map:        # a reviewer's decision: session=candidate
            write_good(args, src, rep, results, args.accept_map[name], reviewed=True)
        elif status == "in_sync" and not rep["needs_human"]:
            write_good(args, src, rep, results, rep["chosen"])
    write_json(os.path.join(session_dir, "report.json"), rep)
    with open(os.path.join(session_dir, "report.md"), "w") as f:
        f.write(render_session_md(rep))
    return rep


def write_good(args, src, rep, results, label, reviewed=False):
    """Copy the chosen candidate's .rmgr files and write <session>.json beside them."""
    chosen = next((r for r in results if r["label"] == label), None)
    if not chosen:
        return
    os.makedirs(args.good_dir, exist_ok=True)
    with open(src, "rb") as f:
        data = f.read()
    try:
        info = players.analyze(data, src)
    except Exception as e:      # not a Project64k krec (stubs in tests): still write the rest
        info = {"notes": ["players: %s" % e]}
    man = {}
    if chosen.get("manifest"):
        with open(chosen["manifest"], encoding="utf-8") as f:
            man = json.load(f)
    outs = []
    for f in chosen["rmgr_files"]:
        shutil.copy2(f, os.path.join(args.good_dir, os.path.basename(f)))
        outs.append(os.path.basename(f))
    chk = chosen["check"]
    write_json(os.path.join(args.good_dir, rep["name"] + ".json"), {
        "source": man.get("source"),
        "converter": man.get("converter"), "converter_version": man.get("converter_version"),
        "cf": chosen["cf"], "cheats_mode": chosen["cheats"], "accepted_by_review": reviewed,
        "cheats": man.get("cheats"),
        "players": {k: info.get(k) for k in (
            "players", "local", "user_port", "user_port_basis", "local_player_name",
            "names_from_drops", "cheat_ports", "cf_hints", "notes")},
        "rmgr_files": outs,
        "checker": {"verdict": chk["verdict"], "score": chk["score"], "match_count": chk["match_count"],
                    "total_frames": chk["total_frames"], "session_frames": chk["session_frames"],
                    "candidates_tried": rep["tried"], "note": rep["note"],
                    "reasons": [dict(match=mm["index"], **r.to_json()) for mm in chk["matches"]
                                for r in mm["reasons"]] + [r.to_json() for r in chk["reasons"]]},
    })


def render_index_md(reps):
    L = ["# Archive report", "", "%d session(s)." % len(reps), ""]
    counts = {}
    for r in reps:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    L.append("Statuses: " + ", ".join("%s %d" % kv for kv in sorted(counts.items())))
    L += ["", "| session | status | candidate | needs a human |", "|---|---|---|---|"]
    for r in reps:
        L.append("| [%s](sessions/%s/report.md) | %s | %s | %s |" % (
            r["name"], r["name"], r["status"],
            r["chosen"] if r["chosen"] else "(best guess %s)" % r["best_guess"]
            if r["best_guess"] else "-",
            "yes" if r["needs_human"] else "no"))
    todo = [r for r in reps if r["needs_human"]]
    if todo:
        L += ["", "## To spot-check", ""]
        for r in todo:
            L.append("### %s (%s)" % (r["name"], r["status"]))
            L.append(r["note"])
            for s in r["spot_checks"][:12]:
                where = "match %s frame %d" % (s["match"], s["frame"]) if s["match"] else "session"
                L.append("- %s %s: %s" % (s["cf"], where, s["why"]))
            if len(r["spot_checks"]) > 12:
                L.append("- ... %d more in the session report" % (len(r["spot_checks"]) - 12))
            L.append("")
    return "\n".join(L) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("sources", nargs="+", help="Project64k .krec files or directories")
    ap.add_argument("--out", required=True, help="output directory (everything is written here)")
    ap.add_argument("--rom", required=True, help="ROM for the exporter")
    ap.add_argument("--rmg", default="RMG", help="RMG-K binary (default: RMG on PATH)")
    ap.add_argument("--convert", default=os.path.join(HERE, "convert.py"), help="convert.py path")
    ap.add_argument("--convert-cmd", default=DEFAULT_CONVERT_CMD)
    ap.add_argument("--export-cmd", default=DEFAULT_EXPORT_CMD)
    ap.add_argument("--cfs", default="1,2", help="counter factors to try (default 1,2)")
    ap.add_argument("--candidates", help="candidates to try, in preference order, as CF[:CHEATS] "
                    "with CHEATS file (default), none or settei, e.g. 2,1,2:settei,2:none; "
                    "replaces --cfs")
    ap.add_argument("--good-dir", help="copy the .rmgr files of every session that is in_sync with "
                    "nothing flagged here, with a <session>.json manifest each")
    ap.add_argument("--accept", action="append", default=[], metavar="SESSION=CANDIDATE",
                    help="with --good-dir: also write this session's CANDIDATE (e.g. 66e17b850202=cf2) "
                    "after a person has looked at it; recorded as accepted_by_review")
    ap.add_argument("--first-ok", action="store_true",
                    help="stop at the first candidate whose check is ok (saves exports)")
    ap.add_argument("--expect", help="known rules for check.py, e.g. stock:4,items:off")
    ap.add_argument("--timeout", type=int, default=3600, help="seconds per external command")
    ap.add_argument("--force", action="store_true", help="redo finished steps")
    a = ap.parse_args(argv)
    try:
        a.candidates = parse_candidates(a.candidates or a.cfs)
        a.accept_map = dict(x.split("=", 1) for x in a.accept)
        a.expect_parsed = check.parse_expect(a.expect)
    except ValueError as e:
        ap.error(str(e))
    # the exporter resolves a relative output path against its own install
    # directory, so every path handed to a command is made absolute
    a.out = os.path.abspath(a.out)
    a.rom = os.path.abspath(a.rom)
    a.convert = os.path.abspath(a.convert)
    if a.good_dir:
        a.good_dir = os.path.abspath(a.good_dir)
    if os.sep in a.rmg:
        a.rmg = os.path.abspath(a.rmg)
    srcs = find_sources([os.path.abspath(x) for x in a.sources])
    if not srcs:
        ap.error("no .krec files found")
    names = [session_name(s) for s in srcs]
    if len(set(names)) != len(names):
        ap.error("two sources share a file name; session directories would collide")
    os.makedirs(a.out, exist_ok=True)
    reps = []
    for i, src in enumerate(srcs, 1):
        print("[%d/%d] %s" % (i, len(srcs), src), flush=True)
        rep = process_session(a, src)
        print("    %s%s" % (rep["status"],
                            " " + rep["chosen"] if rep["chosen"] else ""), flush=True)
        reps.append(rep)
    write_json(os.path.join(a.out, "index.json"), reps)
    with open(os.path.join(a.out, "REPORT.md"), "w") as f:
        f.write(render_index_md(reps))
    return 0


if __name__ == "__main__":
    sys.exit(main())
