#!/usr/bin/env python3
"""Resumable batch runner for rewind.py across a directory of Project64k .krec files.

Skips non-vanilla-J files (Remix, 19XXTE, MK64, US), empty files, and unreadable files,
recording every skipped file with its reason. Runs at most --workers (default 2)
emulator processes in parallel, logs progress to <out>/progress.log, and writes
<out>/summary.csv and <out>/summary.md.

Python 3 standard library only.
"""

import argparse
import collections
import concurrent.futures
import csv
import datetime
import json
import os
import signal
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import convert  # noqa: E402
import players  # noqa: E402

VANILLA_J_GAME = "Nintendo All-Star! Dairantou Smash Brothers (J)"


def classify_krec(path):
    """Return (keep_bool, reason_or_None, info_dict_or_None)."""
    try:
        sz = os.path.getsize(path)
    except OSError as e:
        return False, "unreadable: %s" % e, None
    if sz == 0:
        return False, "empty (0 bytes)", None
    try:
        raw = open(path, "rb").read()
        info, recs = convert.parse_pj64k(raw)
    except Exception as e:
        return False, "unreadable: %s" % e, None
    game = info.get("game", "")
    gl = game.lower()
    if "remix" in gl:
        return False, "Remix (%s)" % game, info
    if "19xx" in gl:
        return False, "19XXTE (%s)" % game, info
    if "mario kart" in gl or "mk64" in gl:
        return False, "MK64 (%s)" % game, info
    if "(u)" in gl or "(usa)" in gl or "(e)" in gl:
        return False, "US/non-J (%s)" % game, info
    if game != VANILLA_J_GAME and "dairantou" not in gl:
        return False, "other game (%s)" % game, info
    n_inputs = sum(1 for t, _ in recs if t == 0x01)
    if n_inputs == 0:
        return False, "empty (0 input frames)", info
    info["n_inputs"] = n_inputs
    return True, None, info


def _format_players(man):
    """Return player names as recorded in the krec (drop records / header), preserving exact strings."""
    pl = man.get("players") or {}
    nd = pl.get("names_from_drops") or {}
    if nd:
        items = sorted(((int(k), v) for k, v in nd.items()), key=lambda kv: kv[0])
        return "; ".join("P%d:%s" % (k, v) for k, v in items)
    return ""


def write_summaries(out_dir, total_vanilla, skipped_list):
    """Scan all finished <out_dir>/<session>/manifest.json files and write
    summary.csv, summary.md, and skipped.json."""
    manifests = []
    for name in sorted(os.listdir(out_dir)):
        mp = os.path.join(out_dir, name, "manifest.json")
        if os.path.isfile(mp):
            try:
                with open(mp, encoding="utf-8") as f:
                    manifests.append(json.load(f))
            except (OSError, ValueError):
                pass

    # Write skipped.json
    sk_path = os.path.join(out_dir, "skipped.json")
    with open(sk_path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(skipped_list, f, indent=2, ensure_ascii=False)
    os.replace(sk_path + ".tmp", sk_path)

    # Write summary.csv (one row per match)
    csv_path = os.path.join(out_dir, "summary.csv")
    fieldnames = [
        "session", "match", "players", "user_port", "characters", "stage",
        "frames", "expected_frames", "chosen_rewind", "chosen_poll_shift",
        "verdict", "needs_review", "netplay_desync_likely", "first_incoherent_frame",
        "capped", "opening_sds", "skipped_0x18", "skipped",
        "stop_reason", "krec_coverage", "truncated",
    ]
    rows = []
    by_pos = collections.defaultdict(lambda: [0, 0, 0])  # [total, clean, cpu_skip]
    total_matches = 0
    clean_matches = 0
    review_matches = 0
    cpu_skipped_matches = 0
    netplay_tail_matches = 0
    no_match_sessions = 0
    clean_sessions = 0
    review_sessions = 0
    truncated_sessions = 0
    skip18_sessions = 0
    m1_search_fixed = 0
    twelve_char_sessions = 0
    review_queue = []

    for man in manifests:
        sess = man.get("session", "")
        st = man.get("status", "")
        is_trunc = bool(man.get("truncated"))
        if is_trunc:
            truncated_sessions += 1
        if st == "no_matches":
            no_match_sessions += 1
        elif st == "clean":
            clean_sessions += 1
        elif st == "needs_review":
            review_sessions += 1
        if man.get("skipped_0x18"):
            skip18_sessions += 1
        if (man.get("m1_search") or {}).get("selected"):
            m1_search_fixed += 1
        if man.get("twelve_char_series"):
            twelve_char_sessions += 1

        pl_str = _format_players(man)
        uport = (man.get("players") or {}).get("user_port")
        stop_reason = man.get("stop_reason") or ""
        krec_cov = man.get("krec_coverage")
        ms = man.get("matches") or []
        first_bad_idx = None
        first_bad_reason = None
        for m in ms:
            pos = m.get("match", 0)
            pos_key = pos if pos <= 5 else 6  # 6 -> "M6+"
            # Trust ONLY verified netplay_desync_likely (genuine EOF, not capped, coherent opening).
            is_np_tail = bool(
                (m.get("netplay_desync_likely") or m.get("skipped") == "netplay_desync_likely")
                and not m.get("capped")
            )
            is_cpu_skip = (m.get("skipped") == "cpu")
            if is_np_tail:
                netplay_tail_matches += 1
            else:
                total_matches += 1
                by_pos[pos_key][0] += 1
                if is_cpu_skip:
                    cpu_skipped_matches += 1
                    by_pos[pos_key][2] += 1
                if m.get("needs_review"):
                    review_matches += 1
                    if first_bad_idx is None:
                        first_bad_idx = pos
                        if m.get("skipped"):
                            first_bad_reason = "skipped:%s" % m["skipped"]
                        else:
                            rc = [r["code"] for r in m.get("reasons") or []]
                            first_bad_reason = ",".join(rc) if rc else m.get("verdict", "review")
                elif m.get("verdict") == "ok":
                    clean_matches += 1
                    by_pos[pos_key][1] += 1

            osd = m.get("opening_sds")
            osd_str = ""
            if osd:
                osd_str = "P%d:%dx@%s" % (osd["player"], osd["count"],
                                          "/".join(str(x) for x in osd["frames"]))
            chars = m.get("characters")
            chars_str = "" if chars is None else ",".join("-" if c is None else str(c) for c in chars)
            fic = m.get("first_incoherent_frame")
            rows.append({
                "session": sess,
                "match": pos,
                "players": pl_str,
                "user_port": "" if uport is None else uport,
                "characters": chars_str,
                "stage": "" if m.get("stage") is None else m.get("stage"),
                "frames": m.get("frames", 0),
                "expected_frames": "" if m.get("expected_frames") is None else m.get("expected_frames"),
                "chosen_rewind": m.get("chosen_rewind", 0),
                "chosen_poll_shift": m.get("chosen_poll_shift", 0),
                "verdict": m.get("verdict", ""),
                "needs_review": False if is_np_tail else m.get("needs_review", False),
                "netplay_desync_likely": is_np_tail,
                "first_incoherent_frame": "" if fic is None else fic,
                "capped": bool(m.get("capped")),
                "opening_sds": osd_str,
                "skipped_0x18": m.get("skipped_0x18", False),
                "skipped": m.get("skipped") or "",
                "stop_reason": stop_reason,
                "krec_coverage": "" if krec_cov is None else krec_cov,
                "truncated": is_trunc,
            })

        if first_bad_idx is not None:
            unlock = sum(1 for m in ms if m.get("match", 0) >= first_bad_idx and m.get("needs_review"))
            review_queue.append((unlock, len(ms), sess, first_bad_idx, first_bad_reason, pl_str))
        elif is_trunc:
            cov_s = "%.1f%%" % (100.0 * krec_cov) if krec_cov is not None else "n/a"
            review_queue.append((1, len(ms), sess, len(ms) + 1, "truncated:%s (cov=%s)" % (stop_reason or "unknown", cov_s), pl_str))

    with open(csv_path + ".tmp", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(rows)
    os.replace(csv_path + ".tmp", csv_path)

    # Write summary.md
    skip_counts = collections.Counter()
    for item in skipped_list:
        r = item["reason"].split(" (", 1)[0]
        skip_counts[r] += 1

    review_queue.sort(key=lambda x: (-x[0], -x[1], x[2]))
    md_lines = [
        "# Full Project64k Classification Summary",
        "",
        "Generated: %s" % datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
        "",
        "## Totals",
        "",
        "- Vanilla J sessions completed: **%d / %d**" % (len(manifests), total_vanilla),
        "  - Clean sessions: **%d**" % clean_sessions,
        "  - Needs-review sessions: **%d** (including `%d` truncated, `%d` skip-0x18)" % (
            review_sessions, truncated_sessions, skip18_sessions),
        "  - No-match sessions: **%d**" % no_match_sessions,
        "  - Sessions rescued by M1 CF/cheat search: **%d**" % m1_search_fixed,
        "  - Sessions with detected 12-character battle opening SDs: **%d**" % twelve_char_sessions,
        "- Total matches recorded (excl. likely netplay-desync tails): **%d**" % total_matches,
        "  - Clean matches: **%d** (%.1f%%)" % (
            clean_matches, (100.0 * clean_matches / total_matches) if total_matches else 0.0),
        "  - Needs-review matches: **%d** (of which **%d** are `skipped: \"cpu\"`)" % (
            review_matches, cpu_skipped_matches),
        "  - Likely genuine netplay desyncs (EOF-cut final matches, excluded above): **%d**" % netplay_tail_matches,
        "- Skipped source files: **%d** (%s)" % (
            len(skipped_list),
            ", ".join("%s: %d" % (k, v) for k, v in skip_counts.most_common()) or "none"),
        "",
        "## Clean rate by match position",
        "",
        "| Position | Total | Clean | Clean % | CPU skipped |",
        "| --- | ---: | ---: | ---: | ---: |",
    ]
    for pos_key in sorted(by_pos.keys()):
        tot, cln, cpus = by_pos[pos_key]
        label = "M%d" % pos_key if pos_key <= 5 else "M6+"
        pct = (100.0 * cln / tot) if tot else 0.0
        md_lines.append("| %s | %d | %d | %.1f%% | %d |" % (label, tot, cln, pct, cpus))

    md_lines += [
        "",
        "## Review queue (sorted by matches unlocked)",
        "",
        "| Session | Matches unlocked | Total matches | First blocked match | Reason | Players |",
        "| --- | ---: | ---: | ---: | --- | --- |",
    ]
    for unlock, tot_m, sess, first_m, reason, pl_str in review_queue[:100]:
        md_lines.append("| `%s` | %d | %d | M%d | %s | %s |" % (
            sess, unlock, tot_m, first_m, reason, pl_str.replace("|", "/")))
    if len(review_queue) > 100:
        md_lines.append("")
        md_lines.append("*(Showing top 100 of %d sessions in review queue; see `summary.csv` for all.)*" % len(review_queue))

    md_path = os.path.join(out_dir, "summary.md")
    with open(md_path + ".tmp", "w", encoding="utf-8") as f:
        f.write("\n".join(md_lines) + "\n")
    os.replace(md_path + ".tmp", md_path)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--src-dir", required=True, help="directory of raw Project64k .krec files")
    ap.add_argument("--out", required=True, help="output root (e.g. /home/agent/pj64k-handoff/full-out)")
    ap.add_argument("--rom", required=True, help="vanilla Japanese SSB64 ROM")
    ap.add_argument("--core", required=True, help="path to libmupen64plus.so")
    ap.add_argument("--rsp", required=True, help="path to mupen64plus-rsp-hle.so")
    ap.add_argument("--workers", type=int, default=2, help="parallel workers (max 2 emulator processes)")
    ap.add_argument("--timeout", type=int, default=0,
                    help="per-session timeout in seconds (0 = auto-scale from krec input count)")
    ap.add_argument("--client-name", default="RMG-K vdev-2501-8304090f")
    ap.add_argument("--report-only", action="store_true", help="only regenerate summary.csv and summary.md")
    ap.add_argument("--limit", type=int, default=0, help="optional max sessions to run this invocation")
    a = ap.parse_args(argv)

    if a.workers < 1 or a.workers > 2:
        ap.error("--workers must be 1 or 2 (at most 2 emulator processes)")

    os.makedirs(a.out, exist_ok=True)
    all_files = sorted(f for f in os.listdir(a.src_dir) if f.lower().endswith(".krec"))
    vanilla = []
    skipped = []
    for fn in all_files:
        full = os.path.join(a.src_dir, fn)
        keep, reason, info = classify_krec(full)
        if keep:
            vanilla.append((os.path.splitext(fn)[0], full, info["n_inputs"]))
        else:
            skipped.append({"file": fn, "reason": reason})

    if a.report_only:
        write_summaries(a.out, len(vanilla), skipped)
        print("Reports written to %s (vanilla=%d, skipped=%d)" % (a.out, len(vanilla), len(skipped)))
        return 0

    log_path = os.path.join(a.out, "progress.log")
    log_lock = threading.Lock()
    active_lock = threading.Lock()
    active_pgids = set()
    done_count = [0]
    err_count = [0]

    def _terminate_workers(signum, _frame):
        with active_lock:
            pgids = list(active_pgids)
        for pgid in pgids:
            try:
                os.killpg(pgid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        time.sleep(1.0)
        for pgid in pgids:
            try:
                os.killpg(pgid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        raise SystemExit(128 + signum)

    for _sig in (signal.SIGTERM, signal.SIGINT):
        try:
            signal.signal(_sig, _terminate_workers)
        except (ValueError, OSError):
            pass

    def log(msg):
        ts = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        line = "[%s] %s\n" % (ts, msg)
        with log_lock:
            with open(log_path, "a", encoding="utf-8") as f:
                f.write(line)
                f.flush()
            sys.stdout.write(line)
            sys.stdout.flush()

    todo = []
    already_done = 0
    for sess, full, n_in in vanilla:
        mp = os.path.join(a.out, sess, "manifest.json")
        if os.path.isfile(mp):
            try:
                with open(mp, encoding="utf-8") as f:
                    json.load(f)
                already_done += 1
                continue
            except (OSError, ValueError):
                pass
        todo.append((sess, full, n_in))

    if a.limit > 0:
        todo = todo[:a.limit]

    log("START batch_rewind: total_files=%d vanilla=%d skipped=%d already_done=%d todo=%d workers=%d" % (
        len(all_files), len(vanilla), len(skipped), already_done, len(todo), a.workers))
    write_summaries(a.out, len(vanilla), skipped)

    rewind_py = os.path.join(HERE, "rewind.py")

    def session_timeout_for(n_in):
        if a.timeout and a.timeout > 0:
            return a.timeout
        # Scale generously with krec input count (~16ms/input-frame floor + 600s headroom, min 900s)
        return max(900, int(n_in / 60) + 600)

    def run_one(item):
        sess, full, n_in = item
        s_out = os.path.join(a.out, sess)
        t_limit = session_timeout_for(n_in)
        t0 = time.time()
        cmd = [
            sys.executable, "-I", rewind_py, full,
            "--out", s_out,
            "--rom", a.rom,
            "--core", a.core,
            "--rsp", a.rsp,
            "--client-name", a.client_name,
            "--timeout", str(t_limit),
        ]
        try:
            proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True,
            )
            with active_lock:
                active_pgids.add(proc.pid)
            try:
                stdout_b, _ = proc.communicate(timeout=t_limit + 60)
            except subprocess.TimeoutExpired:
                # Send SIGTERM first so rewind.py's signal handler SIGKILLs its
                # nested rewind_export process group and removes its temp dir,
                # then follow up with SIGKILL.
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                try:
                    proc.communicate(timeout=2.0)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    try:
                        proc.communicate(timeout=5)
                    except Exception:
                        proc.wait()
                raise
            finally:
                with active_lock:
                    active_pgids.discard(proc.pid)
            dt = time.time() - t0
            raw_out = stdout_b.decode("utf-8", "replace")
            out = [ln for ln in raw_out.strip().splitlines() if ln.strip()]
            first = out[0] if out else "(no output)"
            last = out[-1] if out else "(no output)"
            if proc.returncode != 0:
                os.makedirs(s_out, exist_ok=True)
                with open(os.path.join(s_out, "error.log"), "w", encoding="utf-8") as ef:
                    ef.write(raw_out)
                with log_lock:
                    err_count[0] += 1
                log("FAIL %s (%.1fs, n_in=%d, rc=%d): %s" % (sess, dt, n_in, proc.returncode, last))
                return False
            with log_lock:
                done_count[0] += 1
                dc = done_count[0]
            log("OK   %s (%d/%d, %.1fs, n_in=%d): %s" % (
                sess, already_done + dc, len(vanilla), dt, n_in, first))
            if dc % 10 == 0:
                with log_lock:
                    write_summaries(a.out, len(vanilla), skipped)
            return True
        except subprocess.TimeoutExpired:
            dt = time.time() - t0
            with log_lock:
                err_count[0] += 1
            log("TIMEOUT %s (%.1fs, n_in=%d, limit=%ds)" % (sess, dt, n_in, t_limit))
            return False
        except Exception as e:
            with log_lock:
                err_count[0] += 1
            log("ERROR %s: %s" % (sess, e))
            return False

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.workers) as ex:
            list(ex.map(run_one, todo))
    finally:
        write_summaries(a.out, len(vanilla), skipped)
        log("FINISH batch_rewind: newly_done=%d errors=%d total_completed=%d/%d" % (
            done_count[0], err_count[0], already_done + done_count[0], len(vanilla)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
