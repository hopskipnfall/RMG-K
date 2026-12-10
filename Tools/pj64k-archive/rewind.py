#!/usr/bin/env python3
"""Automatic 0x18 rewind search selection logic and end-to-end session converter.

For each match after the first in a Project64k krec session:
  1. Re-simulates the match at 0x18 confetti-frame rewinds (default: 0, -1, -2, -3, +1)
     without changing controller poll alignment.
  2. Computes pre-divergence opening SDs (12-character battle handicap) across candidates.
  3. Scores every candidate with check.py and picks the clean ("ok") candidate that plays
     furthest, breaking ties by smallest |rewind| (negative preferred over positive).
  4. Carries the chosen seed forward so subsequent matches start from the clean state.
  5. Writes spec-compliant v6 / familyVersion 3 .rmgr files and manifest.json.

End-to-end CLI (converts a Project64k .krec and exports .rmgr + manifest.json):
    python3 -I Tools/pj64k-archive/rewind.py SRC.krec --out OUT_DIR --rom ROM.n64 \\
        --core /path/to/libmupen64plus.so --rsp /path/to/mupen64plus-rsp-hle.so

Python 3 standard library only.
"""

import argparse
import itertools
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
RESIM_DIR = os.path.join(REPO, "Tools", "rmgr-resim")
sys.path.insert(0, HERE)

import check  # noqa: E402
import convert  # noqa: E402
import players  # noqa: E402
import rmgr  # noqa: E402

DEFAULT_REWINDS = (0, -1, -2, -3, 1)
DEFAULT_POLL_SHIFTS = (0, 1, -1)
VERDICT_RANK = {"ok": 0, "suspect": 1, "desync": 2}
LENGTH_AMBIGUOUS_MARGIN = 120   # 2.0 s between two diverged clean candidates -> ambiguous
LENGTH_DIVERGED_DELTA = 30      # candidates differing by <= 30 f did not meaningfully diverge


def parse_rewinds(text):
    out = []
    for tok in text.split(","):
        tok = tok.strip()
        if tok:
            out.append(int(tok))
    if not out:
        raise ValueError("rewind list cannot be empty")
    return tuple(out)


def score_candidates(cand_entries, exp=None, humans=None, expected_frames=None,
                     expected_mode=None):
    """Score rewind candidates for a single match using check.py + pre-divergence opening SDs
    + krec match-length consistency check.

    cand_entries: list of dicts with keys:
      rewind (int), seed (int), match (rmgr.Match), is_last (bool, default False)

    Returns (diverge_frame, opening_sds, scored_list).
    Each entry in scored_list has:
      rewind, seed, verdict, score, frames, expected_frames, length_diff,
      reasons (list of json dicts), opening_sds, stats, is_last.
    """
    exp = exp or {}
    parsed = [c["match"] for c in cand_entries if c.get("match") is not None]
    diverge_frame = None
    shared_osd = None
    if len(parsed) >= 2:
        diverge_frame, shared_osd = check.consensus_opening_sds(parsed)

    scored = []
    for c in cand_entries:
        m = c.get("match")
        is_last = bool(c.get("is_last", False))
        capped = bool(c.get("capped", False))
        if m is None:
            entry = {
                "rewind": c["rewind"],
                "seed": c.get("seed"),
                "verdict": "desync",
                "score": 100,
                "frames": 0,
                "expected_frames": expected_frames,
                "length_diff": -expected_frames if expected_frames is not None else None,
                "reasons": [{"code": "no_match", "level": "desync", "detail": "candidate did not record a match"}],
                "opening_sds": None,
                "stats": {"frames": 0},
                "is_last": is_last,
                "capped": capped,
            }
            if "poll_shift" in c:
                entry["poll_shift"] = c["poll_shift"]
            scored.append(entry)
            continue
        # Merge multi-candidate pre-divergence opening SDs with single-match opening SDs.
        single_osd = check.detect_opening_sds(m)
        eff_osd = _merge_opening_sds(shared_osd, single_osd)
        reasons, stats = check.analyze_match(
            m, exp=exp, is_last=is_last, humans=humans,
            opening_sds=eff_osd if eff_osd is not None else False,
            expected_frames=expected_frames,
            expected_mode=expected_mode,
            capped=capped,
        )
        verdict = check.verdict_of(reasons)
        score = check.score_of(reasons)
        entry = {
            "rewind": c["rewind"],
            "seed": c.get("seed"),
            "verdict": verdict,
            "score": score,
            "frames": stats["frames"],
            "expected_frames": stats.get("expected_frames"),
            "length_diff": stats.get("length_diff"),
            "reasons": [r.to_json() for r in reasons],
            "opening_sds": stats.get("opening_sds"),
            "stats": stats,
            "is_last": is_last,
            "capped": capped,
        }
        if "poll_shift" in c:
            entry["poll_shift"] = c["poll_shift"]
        scored.append(entry)
    return diverge_frame, shared_osd, scored


def _merge_opening_sds(shared_osd, single_osd):
    """Combine pre-divergence consensus opening SDs and single-match opening SDs."""
    if shared_osd and single_osd:
        if shared_osd["port"] == single_osd["port"]:
            frames = sorted(set(shared_osd["frames"]) | set(single_osd["frames"]))
            return {"player": shared_osd["player"], "port": shared_osd["port"],
                    "count": len(frames), "frames": frames}
        return shared_osd
    return shared_osd or single_osd


def select_candidate(scored_candidates, skipped_0x18=False, skipped_reason=None):
    """Select the winning rewind candidate per Round 3 / Round 4 Task 1 rules.

    Rule:
      - If skipped_0x18 is True or skipped_reason is set (e.g. "cpu"): keep rewind 0
        (do not guess), set needs_review = True (except "netplay_desync_likely", which
        is reported separately rather than as a conversion failure).
      - Among clean candidates (verdict == "ok"):
        - When krec expected_frames (length_diff) is available: choose the candidate
          closest to expected_frames (min |length_diff|), breaking ties by furthest
          frames, then smallest |rewind| (negative over positive). If a diverged
          runner-up (>30f frame difference) is still within 120f (2s) of the winner's
          |length_diff|, mark ambiguous (needs_review = True).
        - Otherwise: choose the clean candidate that plays furthest (max frames),
          breaking ties with smallest |rewind| (negative before positive).
      - If no candidate is clean: set needs_review = True and return the best fallback.

    Returns (chosen_candidate_dict, needs_review_bool).
    """
    if not scored_candidates:
        return None, True
    if skipped_0x18 or skipped_reason:
        c0 = next((c for c in scored_candidates
                   if c["rewind"] == 0 and (c.get("poll_shift") or 0) == 0),
                  scored_candidates[0])
        verified_np = (
            skipped_reason == "netplay_desync_likely"
            and not c0.get("capped")
            and bool((c0.get("stats") or {}).get("netplay_desync_likely"))
        )
        return c0, (not verified_np)

    def tie_key(c):
        r = c["rewind"]
        ps = c.get("poll_shift") or 0
        # Prefer smallest |poll_shift| (negative over positive on tie),
        # then smallest |rewind| (negative over positive on tie).
        return (abs(ps), 0 if ps <= 0 else 1, abs(r), 0 if r <= 0 else 1)

    def coh_key(c):
        st = c.get("stats") or {}
        isc = st.get("incoherence_score")
        if isc is None:
            isc = st.get("cusum_peak")
        isc_val = float(isc) if isc is not None else 0.0
        aim = st.get("aimed_attack_rate")
        aim_val = float(aim) if aim is not None else 0.5
        return (round(isc_val, 2), round(-aim_val, 4))

    clean = [c for c in scored_candidates if c["verdict"] == "ok"]
    if clean:
        have_len = all(c.get("length_diff") is not None for c in clean)
        if have_len:
            ranked = sorted(clean, key=lambda c: (abs(c["length_diff"]), coh_key(c), -c["frames"], tie_key(c)))
            chosen = ranked[0]
            ambiguous = False
            chosen_cp = float((chosen.get("stats") or {}).get("incoherence_score")
                              or (chosen.get("stats") or {}).get("cusum_peak") or 0.0)
            for r2 in ranked[1:]:
                r2_cp = float((r2.get("stats") or {}).get("incoherence_score")
                              or (r2.get("stats") or {}).get("cusum_peak") or 0.0)
                if (abs(r2["frames"] - chosen["frames"]) > LENGTH_DIVERGED_DELTA
                        and abs(r2["length_diff"]) - abs(chosen["length_diff"]) < LENGTH_AMBIGUOUS_MARGIN):
                    # If the winner is clearly coherent and runner-up is noticeably less coherent, not ambiguous.
                    if not (chosen_cp < 3.0 and r2_cp >= 6.0):
                        ambiguous = True
                        break
            return chosen, ambiguous
        # Without a krec length estimate, always keep -frames ahead of coherence so a
        # short diverged candidate cannot beat a longer clean match.
        chosen = min(clean, key=lambda c: (-c["frames"], coh_key(c), tie_key(c)))
        return chosen, False

    def fallback_key(c):
        st = c.get("stats") or {}
        ld = abs(c["length_diff"]) if c.get("length_diff") is not None else 10**9
        fic = st.get("first_incoherent_frame")
        coherent_span = c["frames"] if fic is None else fic
        isc_val = float(st.get("incoherence_score") or st.get("cusum_peak") or 0.0)
        # Keep length_diff ahead of coherent_span so wrong-length matches don't outrank exact-length ones.
        return (VERDICT_RANK.get(c["verdict"], 9), c["score"], ld, -coherent_span,
                round(isc_val, 2), -c["frames"], tie_key(c))

    fallback = min(scored_candidates, key=fallback_key)
    return fallback, True


def build_manifest(session_name, source_path, cf, cheats_mode, rewinds, matches_info,
                   player_info=None, convert_meta=None, session_frames=None,
                   writer="rmgr-resim/rmgr_write.py", m1_search=None,
                   stop_reason=None, last_rr_idx=None, max_matches=None):
    """Assemble manifest.json for a converted session."""
    series_input = []
    clean_count = 0
    review_count = 0
    cpu_skipped_count = 0
    netplay_tail_count = 0
    for m in matches_info:
        is_np_tail = bool(m.get("netplay_desync_likely") and not m.get("capped"))
        if m.get("skipped") == "cpu":
            cpu_skipped_count += 1
        if is_np_tail:
            netplay_tail_count += 1
        elif m.get("needs_review"):
            review_count += 1
        elif m.get("verdict") == "ok":
            clean_count += 1
        st = m.get("stats") or {}
        series_input.append({
            "match": m["match"],
            "characters": st.get("characters"),
            "placements": st.get("placements"),
            "opening_sds": m.get("opening_sds"),
            "stocks": st.get("stocks") or 4,
        })
    twelve_char = check.detect_twelve_char_series(series_input)
    skipped_any = any(m.get("skipped_0x18") for m in matches_info)
    krec_coverage = (
        round(min(1.0, last_rr_idx / session_frames), 4)
        if (last_rr_idx is not None and session_frames and session_frames > 0)
        else None
    )
    intentional_cap = (stop_reason == "max_matches" and max_matches is not None and max_matches < 999)
    genuine_eof = stop_reason in ("eof", "eof_no_open")
    truncated = False
    if stop_reason is not None and not genuine_eof and not intentional_cap:
        truncated = True
    if krec_coverage is not None and krec_coverage < 0.90 and not intentional_cap:
        truncated = True
    if any(m.get("capped") for m in matches_info):
        truncated = True
    needs_review_sess = (review_count > 0) or truncated
    if not matches_info:
        status = "needs_review" if truncated else "no_matches"
    elif needs_review_sess:
        status = "needs_review"
    else:
        status = "clean"
    manifest = {
        "session": session_name,
        "source": os.path.abspath(source_path) if source_path else None,
        "cf": cf,
        "cheats_mode": cheats_mode,
        "writer": writer,
        "rewinds_tested": list(rewinds),
        "status": status,
        "stop_reason": stop_reason,
        "last_rr_idx": last_rr_idx,
        "krec_coverage": krec_coverage,
        "truncated": truncated,
        "match_count": len(matches_info),
        "clean_matches": clean_count,
        "needs_review_matches": review_count,
        "skipped_cpu_matches": cpu_skipped_count,
        "netplay_desync_likely_matches": netplay_tail_count,
        "needs_review": needs_review_sess,
        "skipped_0x18": skipped_any,
        "session_frames": session_frames,
        "twelve_char_series": twelve_char,
        "matches": [
            {
                "match": m["match"],
                "file": m["file"],
                "frames": m["frames"],
                "expected_frames": m.get("expected_frames"),
                "expected_mode": m.get("expected_mode"),
                "length_diff": (m["frames"] - m["expected_frames"]
                                if m.get("expected_frames") is not None else None),
                "capped": bool(m.get("capped")),
                "verdict": m["verdict"],
                "score": m["score"],
                "reasons": m["reasons"],
                "chosen_rewind": m["chosen_rewind"],
                "chosen_poll_shift": m.get("chosen_poll_shift", 0),
                "chosen_seed": m["chosen_seed"],
                "saw_0x18": m["saw_0x18"],
                "skipped_0x18": m["skipped_0x18"],
                "has_cpu": bool(m.get("has_cpu")),
                "netplay_desync_likely": bool(m.get("netplay_desync_likely") and not m.get("capped")),
                "first_incoherent_frame": (
                    m.get("first_incoherent_frame")
                    if m.get("first_incoherent_frame") is not None
                    else (m.get("stats") or {}).get("first_incoherent_frame")
                ),
                "cusum_peak": (m.get("stats") or {}).get("cusum_peak"),
                "aimed_attack_rate": (m.get("stats") or {}).get("aimed_attack_rate"),
                "far_whiff_rate": (m.get("stats") or {}).get("far_whiff_rate"),
                "skipped": m.get("skipped"),
                "needs_review": m["needs_review"],
                "opening_sds": m.get("opening_sds"),
                "diverge_frame": m.get("diverge_frame"),
                "characters": (m.get("stats") or {}).get("characters"),
                "stage": (m.get("stats") or {}).get("stage"),
                "placements": (m.get("stats") or {}).get("placements"),
                "candidates": [
                    {
                        k: v for k, v in {
                            "rewind": c["rewind"],
                            "poll_shift": c.get("poll_shift"),
                            "seed": c["seed"],
                            "verdict": c["verdict"],
                            "score": c["score"],
                            "frames": c["frames"],
                            "length_diff": c.get("length_diff"),
                            "cusum_peak": (c.get("stats") or {}).get("cusum_peak"),
                            "first_incoherent_frame": (c.get("stats") or {}).get("first_incoherent_frame"),
                            "reasons": c["reasons"],
                        }.items() if k != "poll_shift" or v is not None
                    }
                    for c in m["candidates"]
                ],
            }
            for m in matches_info
        ],
    }
    if m1_search is not None:
        manifest["m1_search"] = m1_search
    if player_info is not None:
        manifest["players"] = {
            k: player_info.get(k) for k in (
                "players", "local", "user_port", "user_port_basis",
                "local_player_name", "names_from_drops", "cheat_ports", "cf_hints", "notes"
            )
        }
    if convert_meta is not None:
        manifest["converter"] = {
            "version": convert_meta.get("converter_version"),
            "cheats": convert_meta.get("cheats"),
            "delay_frames": convert_meta.get("delay_frames"),
        }
    return manifest


def _ensure_plugin(c_src, so_path):
    if os.path.exists(so_path):
        return so_path
    api_inc = os.path.join(REPO, "Source", "3rdParty", "mupen64plus-core", "src", "api")
    tmp_so = "%s.%d.tmp" % (so_path, os.getpid())
    try:
        subprocess.run(
            ["cc", "-O2", "-shared", "-fPIC", "-I", api_inc, c_src, "-o", tmp_so],
            check=True,
        )
        os.replace(tmp_so, so_path)
    finally:
        if os.path.exists(tmp_so):
            os.remove(tmp_so)
    return so_path


def _cheat_subsets(groups):
    """Return ordered list of (label, index_tuple) subsets of cheat groups for M1 search.
    Full power set for <= 3 groups; for >= 4 groups, tries all, drop-one, and none."""
    n = len(groups)
    out = []
    if n <= 3:
        for r in range(n, -1, -1):
            for comb in itertools.combinations(range(n), r):
                label = "none" if not comb else "+".join("G%d" % i for i in comb)
                out.append((label, comb))
    else:
        out.append(("+".join("G%d" % i for i in range(n)), tuple(range(n))))
        for drop in range(n):
            comb = tuple(i for i in range(n) if i != drop)
            out.append(("+".join("G%d" % i for i in comb), comb))
        out.append(("none", ()))
    return out


def _format_groups(groups):
    return [
        {"group": "G%d" % i, "codes": ["%08X %04X" % (a, v) for a, v in g]}
        for i, g in enumerate(groups)
    ]


_ACTIVE_CHILD_PGIDS = set()


def _kill_active_children():
    for pgid in list(_ACTIVE_CHILD_PGIDS):
        try:
            os.killpg(pgid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    _ACTIVE_CHILD_PGIDS.clear()


def _install_signal_handlers():
    def _on_signal(signum, _frame):
        _kill_active_children()
        raise SystemExit(128 + signum)
    for sig in (signal.SIGTERM, signal.SIGINT):
        try:
            signal.signal(sig, _on_signal)
        except (ValueError, OSError):
            pass


def _run_in_process_group(cmd, timeout_sec):
    """Run cmd in its own process group so timeouts kill the entire tree (no orphaned emulators)."""
    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True,
    )
    _ACTIVE_CHILD_PGIDS.add(proc.pid)
    try:
        stdout_b, _ = proc.communicate(timeout=timeout_sec)
        return proc.returncode, stdout_b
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
        _ACTIVE_CHILD_PGIDS.discard(proc.pid)


def _run_export(rmgk_krec, out_dir, stem, rom, core, rsp, gfx_so, inp_so, data,
                tmp_work, rewinds, cpu, client_name, expect, humans, timeout,
                max_matches=999, max_open_vi=0, poll_shifts=None, m1_poll_shifts=None,
                max_match_vis=None):
    raw_report = os.path.join(tmp_work, "rewind_raw.json")
    cmd = [
        sys.executable, "-I", os.path.join(RESIM_DIR, "rewind_export.py"),
        "--core", os.path.abspath(core),
        "--rsp", os.path.abspath(rsp),
        "--gfx", os.path.abspath(gfx_so),
        "--input", os.path.abspath(inp_so),
        "--rom", os.path.abspath(rom),
        "--data", os.path.abspath(data),
        "--workdir", os.path.join(tmp_work, "w"),
        "--krec", rmgk_krec,
        "--out", os.path.abspath(out_dir),
        "--stem", stem,
        "--report", raw_report,
        "--rewinds", ",".join(str(r) for r in rewinds),
        "--cpu", str(cpu),
        "--sram", "blank",
        "--max-matches", str(max_matches),
    ]
    if poll_shifts is not None:
        cmd += ["--poll-shifts", ",".join(str(p) for p in poll_shifts)]
    if m1_poll_shifts is not None:
        cmd += ["--m1-poll-shifts", ",".join(str(p) for p in m1_poll_shifts)]
    if max_match_vis is not None:
        cmd += ["--max-match-vis", str(max_match_vis)]
    if max_open_vi > 0:
        cmd += ["--max-open-vi", str(max_open_vi)]
    if client_name:
        cmd += ["--client-name", client_name]
    if expect:
        cmd += ["--expect", expect]
    if humans is not None:
        cmd += ["--humans", str(humans)]
    eff_timeout = timeout if (timeout is not None and timeout > 0) else None
    try:
        rc, stdout_b = _run_in_process_group(cmd, eff_timeout)
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError("rewind_export.py timed out after %ss" % eff_timeout) from exc
    log_out = stdout_b.decode("utf-8", "replace")
    if rc != 0 or not os.path.exists(raw_report):
        raise RuntimeError("rewind_export.py failed (%d):\n%s" % (rc, log_out))
    with open(raw_report, encoding="utf-8") as f:
        return json.load(f)


def _clear_rmgr_files(out_dir, session_name=None):
    """Remove stale .rmgr files for this session without touching other sessions in shared dirs."""
    per_session_dir = (
        session_name is None
        or os.path.basename(os.path.abspath(out_dir)) == session_name
    )
    for fn in os.listdir(out_dir):
        if not fn.endswith(".rmgr"):
            continue
        if not per_session_dir and session_name:
            if not (fn.startswith(session_name + "-") or ("-%s-" % session_name) in fn):
                continue
        p = os.path.join(out_dir, fn)
        if os.path.isfile(p):
            os.remove(p)


def _convert_in_memory(src_bytes, src_path, cf, cheats_mode, out_dir, keep_cheat_groups=None):
    """Convert raw Project64k krec bytes into out_dir, returning (krec_path, stem, convert_meta)."""
    os.makedirs(out_dir, exist_ok=True)
    kbytes, meta = convert.convert_bytes(
        src_bytes, cf=cf, cheats=cheats_mode, keep_cheat_groups=keep_cheat_groups,
    )
    out_name = convert.output_name(meta["timestamp"], cf, os.path.basename(src_path), cheats=cheats_mode)
    kpath = os.path.join(out_dir, out_name)
    with open(kpath, "wb") as f:
        f.write(kbytes)
    manifest = convert.build_manifest(
        os.path.basename(src_path), src_bytes, kbytes, meta, cf, [""] * 4, out_name, cheats=cheats_mode,
    )
    return kpath, os.path.splitext(out_name)[0], manifest


def run_session(src_krec, out_dir, rom, core, rsp, cf=2, cheats="file",
                rewinds=DEFAULT_REWINDS, poll_shifts=DEFAULT_POLL_SHIFTS, gfx=None,
                input_plugin=None, data_dir=None, cpu=2, client_name=None, expect=None,
                timeout=0, converted_krec=None, search_m1=True, max_matches=999):
    """End-to-end conversion of one Project64k .krec (or pre-converted RMG-K .krec)
    into .rmgr files + manifest.json under out_dir."""
    os.makedirs(out_dir, exist_ok=True)
    session_name = os.path.splitext(os.path.basename(src_krec))[0]
    # Clear stale .rmgr files for this session on every run path.
    _clear_rmgr_files(out_dir, session_name=session_name)
    stem = session_name
    deadline = (time.monotonic() + timeout) if (timeout and timeout > 0) else None
    winner_reserve = min(180, max(60, int(timeout * 0.25))) if (timeout and timeout > 0) else 0

    def remaining_timeout(cap=None, reserve=0):
        if deadline is None:
            return cap if cap else 0
        rem = (deadline - time.monotonic()) - reserve
        if rem <= 1.0:
            return 0
        val = max(1, int(rem))
        return min(val, cap) if (cap and cap > 0) else val

    tmp_dir = tempfile.mkdtemp(prefix="pj64k_rewind_")
    try:
        player_info = None
        convert_meta = None
        session_frames = None
        humans = None
        src_bytes = None
        if converted_krec:
            rmgk_krec = os.path.abspath(converted_krec)
            stem = os.path.splitext(os.path.basename(rmgk_krec))[0]
            meta_json = rmgk_krec + ".json"
            if os.path.exists(meta_json):
                with open(meta_json, encoding="utf-8") as f:
                    convert_meta = json.load(f)
                session_frames = convert_meta.get("frames")
                humans = convert_meta.get("players")
            if os.path.exists(src_krec) and os.path.abspath(src_krec) != rmgk_krec:
                try:
                    player_info = players.analyze(open(src_krec, "rb").read(), src_krec)
                except Exception:
                    pass
        else:
            with open(src_krec, "rb") as f:
                src_bytes = f.read()
            rmgk_krec, stem, convert_meta = _convert_in_memory(
                src_bytes, src_krec, cf=cf, cheats_mode=cheats,
                out_dir=os.path.join(tmp_dir, "conv_default"),
            )
            session_frames = convert_meta.get("frames")
            humans = convert_meta.get("players")
            try:
                player_info = players.analyze(src_bytes, src_krec)
            except Exception:
                pass

        gfx_so = gfx or _ensure_plugin(os.path.join(RESIM_DIR, "nullgfx.c"),
                                       os.path.join(RESIM_DIR, "nullgfx.so"))
        inp_so = input_plugin or _ensure_plugin(os.path.join(RESIM_DIR, "rr_input.c"),
                                                os.path.join(RESIM_DIR, "rr_input.so"))
        data = data_dir or os.path.join(REPO, "Source", "3rdParty", "mupen64plus-core", "data")

        run_dir = os.path.join(tmp_dir, "run_default")
        os.makedirs(run_dir, exist_ok=True)
        def_timeout = remaining_timeout() if deadline is not None else 0
        if deadline is not None and def_timeout <= 0:
            raise RuntimeError("session timeout (%ss) exceeded" % timeout)
        raw = _run_export(
            rmgk_krec, out_dir, stem, rom, core, rsp, gfx_so, inp_so, data,
            run_dir, rewinds, cpu, client_name, expect, humans, def_timeout,
            max_matches=max_matches, poll_shifts=poll_shifts,
        )

        # Task 1c #1 + 0021 #3/#4: If Match 1 fails (checker or length_mismatch) and is NOT
        # a CPU match, OR if a non-trivial session (>=3600 records) produced 0 matches at all,
        # search CF in (cf, 1, 2, 3) x subsets of the session's cheat groups and compare
        # passing candidates across ALL CFs by |length_diff| and coherence.
        m1_search = None
        chosen_cf = raw.get("count_per_op", cf)
        matches0 = raw.get("matches", [])
        m1_0 = matches0[0] if matches0 else None
        eff_sess_frames = session_frames if session_frames is not None else (raw.get("krec_records") or 0)
        should_search_m1 = (
            search_m1
            and not converted_krec
            and src_bytes is not None
            and cheats == "file"
            and (
                (m1_0 is not None
                 and m1_0.get("verdict") != "ok"
                 and not m1_0.get("has_cpu")
                 and m1_0.get("skipped") != "cpu")
                or (m1_0 is None and eff_sess_frames >= 3600)
            )
        )
        if should_search_m1:
            groups = convert.extract_cheat_groups(src_bytes)
            subsets = _cheat_subsets(groups)
            all_idx = tuple(range(len(groups)))
            cfs_order = []
            for c_try in (cf, 1, 2, 3):
                if c_try not in cfs_order:
                    cfs_order.append(c_try)
            if m1_0 is not None:
                open_cap = max(12000, (m1_0.get("open_rr_idx") or 4000) + 6000)
                tried = [{
                    "cf": cf,
                    "cheat_groups": "none" if not all_idx else "+".join("G%d" % i for i in all_idx),
                    "verdict": m1_0["verdict"],
                    "frames": m1_0["frames"],
                    "expected_frames": m1_0.get("expected_frames"),
                    "length_diff": (m1_0["frames"] - m1_0["expected_frames"]
                                    if m1_0.get("expected_frames") is not None else None),
                    "stage": (m1_0.get("stats") or {}).get("stage"),
                    "reasons": [r["code"] for r in m1_0.get("reasons", [])],
                }]
            else:
                open_cap = min(max(24000, int(eff_sess_frames * 0.5)), 60000)
                tried = [{
                    "cf": cf,
                    "cheat_groups": "none" if not all_idx else "+".join("G%d" % i for i in all_idx),
                    "verdict": "no_match",
                    "frames": 0,
                }]
            passing = []
            search_budget_exhausted = False
            for t_cf in cfs_order:
                for label, comb in subsets:
                    if t_cf == cf and comb == all_idx:
                        continue
                    probe_timeout = remaining_timeout(cap=120, reserve=winner_reserve)
                    if deadline is not None and probe_timeout < 15:
                        search_budget_exhausted = True
                        break
                    keep_keys = {groups[i] for i in comb}
                    t_dir = os.path.join(tmp_dir, "m1_cf%d_%s" % (t_cf, label))
                    os.makedirs(t_dir, exist_ok=True)
                    t_krec, t_stem, t_meta = _convert_in_memory(
                        src_bytes, src_krec, cf=t_cf, cheats_mode="file",
                        out_dir=os.path.join(t_dir, "conv"),
                        keep_cheat_groups=keep_keys,
                    )
                    t_out = os.path.join(t_dir, "out")
                    os.makedirs(t_out, exist_ok=True)
                    try:
                        t_raw = _run_export(
                            t_krec, t_out, t_stem, rom, core, rsp, gfx_so, inp_so, data,
                            os.path.join(t_dir, "run"), (0,), cpu, client_name, expect, humans,
                            probe_timeout, max_matches=1, max_open_vi=open_cap,
                            poll_shifts=(0,), m1_poll_shifts=(0,), max_match_vis=25000,
                        )
                    except Exception as exc:
                        tried.append({
                            "cf": t_cf, "cheat_groups": label,
                            "verdict": "error", "error": str(exc),
                        })
                        continue
                    t_ms = t_raw.get("matches", [])
                    if not t_ms:
                        tried.append({
                            "cf": t_cf, "cheat_groups": label,
                            "verdict": "no_match", "frames": 0,
                        })
                        continue
                    tm1 = t_ms[0]
                    ld = (tm1["frames"] - tm1["expected_frames"]
                          if tm1.get("expected_frames") is not None else None)
                    entry = {
                        "cf": t_cf,
                        "cheat_groups": label,
                        "verdict": tm1["verdict"],
                        "frames": tm1["frames"],
                        "expected_frames": tm1.get("expected_frames"),
                        "length_diff": ld,
                        "incoherence_score": (tm1.get("stats") or {}).get("incoherence_score"),
                        "stage": (tm1.get("stats") or {}).get("stage"),
                        "has_cpu": bool(tm1.get("has_cpu")),
                        "reasons": [r["code"] for r in tm1.get("reasons", [])],
                    }
                    tried.append(entry)
                    if tm1["verdict"] == "ok" and not tm1.get("has_cpu"):
                        passing.append((entry, t_cf, keep_keys, comb))
                        # Within a CF, stop testing smaller cheat subsets once a near-exact pass is found.
                        if ld is None or abs(ld) <= LENGTH_AMBIGUOUS_MARGIN:
                            break
                if search_budget_exhausted:
                    break

            selected_desc = None
            winner_rerun_error = None
            if passing:
                # Compare across ALL tested CFs by |length_diff|, then coherence, then default CF, then cheats kept.
                passing.sort(key=lambda item: (
                    abs(item[0]["length_diff"]) if item[0]["length_diff"] is not None else 10**9,
                    float(item[0].get("incoherence_score") or 0.0),
                    0 if item[1] == cf else 1,
                    -len(item[3]),
                    -item[0]["frames"],
                ))
                win_entry, win_cf, win_keys, _ = passing[0]
                win_timeout = remaining_timeout() if deadline is not None else 0
                if deadline is not None and win_timeout < 15:
                    winner_rerun_error = "insufficient remaining session budget (%ds)" % win_timeout
                else:
                    # Stage winner export in a temp directory first; only replace out_dir on success
                    # so a timeout/error never throws away an already-completed default result.
                    w_dir = os.path.join(tmp_dir, "run_winner")
                    w_out = os.path.join(w_dir, "out")
                    os.makedirs(w_out, exist_ok=True)
                    w_krec, w_stem, w_meta = _convert_in_memory(
                        src_bytes, src_krec, cf=win_cf, cheats_mode="file",
                        out_dir=os.path.join(w_dir, "conv"),
                        keep_cheat_groups=win_keys,
                    )
                    try:
                        w_raw = _run_export(
                            w_krec, w_out, w_stem, rom, core, rsp, gfx_so, inp_so, data,
                            w_dir, rewinds, cpu, client_name, expect, humans, win_timeout,
                            max_matches=max_matches, poll_shifts=poll_shifts,
                        )
                        _clear_rmgr_files(out_dir, session_name=session_name)
                        for fn in os.listdir(w_out):
                            if fn.endswith(".rmgr"):
                                shutil.move(os.path.join(w_out, fn), os.path.join(out_dir, fn))
                        raw = w_raw
                        convert_meta = w_meta
                        chosen_cf = raw.get("count_per_op", win_cf)
                        selected_desc = {"cf": win_cf, "cheat_groups": win_entry["cheat_groups"]}
                    except Exception as exc:
                        winner_rerun_error = str(exc)

            m1_search = {
                "triggered": True,
                "groups": _format_groups(groups),
                "selected": selected_desc,
                "budget_exhausted": search_budget_exhausted,
                "winner_rerun_error": winner_rerun_error,
                "tried": tried,
            }

        if session_frames is None:
            session_frames = raw.get("krec_records")
        manifest = build_manifest(
            session_name=session_name,
            source_path=src_krec,
            cf=chosen_cf,
            cheats_mode=cheats,
            rewinds=rewinds,
            matches_info=raw.get("matches", []),
            player_info=player_info,
            convert_meta=convert_meta,
            session_frames=session_frames,
            m1_search=m1_search,
            stop_reason=raw.get("stop_reason"),
            last_rr_idx=raw.get("last_rr_idx"),
            max_matches=max_matches,
        )
        man_path = os.path.join(out_dir, "manifest.json")
        tmp_man = man_path + ".tmp"
        with open(tmp_man, "w", encoding="utf-8") as f:
            json.dump(manifest, f, indent=2, ensure_ascii=False)
        os.replace(tmp_man, man_path)
        return manifest
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def main(argv=None):
    _install_signal_handlers()
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("src", help="Project64k .krec file (or pass --converted-krec for an RMG-K .krec)")
    ap.add_argument("--out", required=True, help="output directory for .rmgr files and manifest.json")
    ap.add_argument("--rom", required=True, help="vanilla Japanese SSB64 ROM")
    ap.add_argument("--core", required=True, help="path to libmupen64plus.so")
    ap.add_argument("--rsp", required=True, help="path to mupen64plus-rsp-hle.so")
    ap.add_argument("--gfx", help="path to nullgfx.so (built automatically if omitted)")
    ap.add_argument("--input", help="path to rr_input.so (built automatically if omitted)")
    ap.add_argument("--data", help="directory holding mupen64plus.ini")
    ap.add_argument("--cf", type=int, default=2, help="counter factor for convert.py (default 2)")
    ap.add_argument("--cheats", default="file", choices=("file", "none", "settei"))
    ap.add_argument("--rewinds", default="0,-1,-2,-3,1", help="comma-separated 0x18 confetti-frame rewinds")
    ap.add_argument("--poll-shifts", default="0,1,-1",
                    help="comma-separated 0x16 entry poll shifts for Match 2+ fallback")
    ap.add_argument("--cpu", type=int, default=2, choices=(0, 1, 2),
                    help="R4300Emulator (default 2 = dynarec)")
    ap.add_argument("--client-name", help="override FileHeader.clientName in written .rmgr files")
    ap.add_argument("--expect", help="known rules for check.py, e.g. stock:4,items:off")
    ap.add_argument("--converted-krec", help="skip convert.py and replay this already-converted RMG-K .krec")
    ap.add_argument("--no-m1-search", action="store_true",
                    help="disable Match 1 CF/cheat fallback search when M1 fails")
    ap.add_argument("--timeout", type=int, default=0, help="session timeout in seconds (0 = no fixed cap)")
    a = ap.parse_args(argv)
    rewinds = parse_rewinds(a.rewinds)
    poll_shifts = parse_rewinds(a.poll_shifts) if a.poll_shifts else (0,)
    try:
        man = run_session(
            src_krec=a.src, out_dir=a.out, rom=a.rom, core=a.core, rsp=a.rsp,
            cf=a.cf, cheats=a.cheats, rewinds=rewinds, poll_shifts=poll_shifts,
            gfx=a.gfx, input_plugin=a.input, data_dir=a.data, cpu=a.cpu,
            client_name=a.client_name, expect=a.expect, timeout=a.timeout,
            converted_krec=a.converted_krec, search_m1=not a.no_m1_search,
        )
    except Exception as exc:
        print("ERROR %s: %s" % (os.path.splitext(os.path.basename(a.src))[0], exc), file=sys.stderr, flush=True)
        return 1
    print("%s: %s (cf=%s, %d match(es), %d clean, %d needs_review, %d cpu_skip)" % (
        man["session"], man["status"], man["cf"], man["match_count"],
        man["clean_matches"], man["needs_review_matches"], man["skipped_cpu_matches"]), flush=True)
    for m in man["matches"]:
        exp_s = "exp=%5d(%+5d)" % (m["expected_frames"], m["length_diff"]) if m.get("expected_frames") is not None else "exp=  n/a       "
        skip_s = " (skipped=%s)" % m["skipped"] if m.get("skipped") else ""
        ps_s = " ps=%+d" % m["chosen_poll_shift"] if m.get("chosen_poll_shift") else ""
        print("  M%d %-40s rw=%+2d%s f=%5d %s %-7s review=%s%s" % (
            m["match"], m["file"], m["chosen_rewind"], ps_s, m["frames"], exp_s, m["verdict"],
            m["needs_review"], skip_s), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
