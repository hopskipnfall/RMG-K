#!/usr/bin/env python3
"""Headless .krec -> .rmgr exporter with automatic 0x18 confetti-frame rewind search.

Replays a converted RMG-K .krec using libmupen64plus directly, writing spec-compliant
v6 / familyVersion 3 .rmgr files via rmgr_write.py.

For Match 1: replays unmodified (byte-identical to RMG-K's headless export).
For each Match M >= 2:
  - If screen 0x18 (VS Results) was visited between Match M-1 and Match M:
    probes the 0x18 exit seed and +1..+N confetti-frame seeds, then forks one child
    at a time at 0x18 -> 0x10 for each requested rewind (default 0, -1, -2, -3, +1)
    without changing controller poll alignment. Scores all candidates with check.py
    (including pre-divergence opening-SD consensus), selects the winner via
    rewind.select_candidate(), saves the winning .rmgr, and carries the winning
    seed forward into the parent for Match M+1.
  - If screen 0x18 was skipped (e.g. skip-results cheat on 678ce2440203):
    replays at rewind 0 without guessing and marks the match skipped_0x18 / needs_review.
"""
import argparse
import ctypes as C
import json
import os
import shutil
import signal
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
ARCHIVE_DIR = os.path.join(REPO, "Tools", "pj64k-archive")
sys.path.insert(0, HERE)
sys.path.insert(0, ARCHIVE_DIR)

import check  # noqa: E402
import common  # noqa: E402
import krec  # noqa: E402
import rewind as rw_mod  # noqa: E402
import rmgr  # noqa: E402
import rmgr_write  # noqa: E402
import ssb  # noqa: E402

START_MASK_HI = 0x1000 << 16


def main(argv=None):
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--krec", required=True, help="converted RMG-K .krec")
    ap.add_argument("--out", required=True, help="output directory for .rmgr files")
    ap.add_argument("--stem", required=True, help="base filename stem (<stem>-1.rmgr, ...)")
    ap.add_argument("--report", required=True, help="path to write JSON rewind report")
    ap.add_argument("--rewinds", default="0,-1,-2,-3,1", help="comma-separated 0x18 rewinds")
    ap.add_argument("--poll-shifts", default="0,1,-1",
                    help="comma-separated 0x16 entry poll shifts tried for Match 2+ if ps=0 fails")
    ap.add_argument("--m1-poll-shifts", default="0,1,-1,2,-2",
                    help="comma-separated 0x16 entry poll shifts tried if Match 1 fails")
    ap.add_argument("--cand-timeout", type=int, default=180,
                    help="wall-clock safety timeout in seconds per forked candidate child (0 = disabled)")
    ap.add_argument("--client-name", default=None, help="FileHeader.clientName override")
    ap.add_argument("--expect", default=None, help="check.py --expect rules")
    ap.add_argument("--humans", type=int, default=None, help="human player count for check.py")
    ap.add_argument("--max-matches", type=int, default=999)
    ap.add_argument("--max-open-vi", type=int, default=0,
                    help="stop early if Match 1 has not opened by this VI (0 = disabled)")
    ap.add_argument("--max-match-vis", type=int, default=40000,
                    help="safety VI cap per candidate match")
    ap.add_argument("--present", type=int, default=None)
    args = ap.parse_args(argv)

    rewinds = rw_mod.parse_rewinds(args.rewinds)
    poll_shifts = rw_mod.parse_rewinds(args.poll_shifts) if args.poll_shifts else (0,)
    m1_poll_shifts = rw_mod.parse_rewinds(args.m1_poll_shifts) if args.m1_poll_shifts else (0,)
    exp = check.parse_expect(args.expect) if args.expect else {}
    os.makedirs(args.out, exist_ok=True)
    os.makedirs(args.workdir, exist_ok=True)

    k = krec.load(args.krec)
    rs = k.get("rom_settings") or {}
    # Honour the krec's own ROM settings (0x18 RMGKROM1) unless explicitly overridden.
    if rs:
        if "--count-per-op" not in (argv if argv is not None else sys.argv[1:]):
            args.count_per_op = rs["count_per_op"]
        if "--si-dma" not in (argv if argv is not None else sys.argv[1:]):
            args.si_dma = rs["si_dma_duration"]
    nplayers = args.present if args.present is not None else k["nplayers"]
    humans = args.humans if args.humans is not None else k["nplayers"]

    e = common.make_emu(args, nplayers)
    rr = e.rr
    nrecs = len(k["records"])
    words = (C.c_uint32 * max(1, nrecs * k["nplayers"]))()
    for i, r in enumerate(k["records"]):
        for j, w in enumerate(r):
            words[i * k["nplayers"] + j] = w
    C.c_int.in_dll(rr, "rr_nplayers").value = k["nplayers"]
    C.c_int.in_dll(rr, "rr_tape_len").value = nrecs
    C.c_void_p.in_dll(rr, "rr_tape").value = C.cast(words, C.c_void_p).value
    rr_idx = C.c_int.in_dll(rr, "rr_tape_idx")
    rr_fin = C.c_int.in_dll(rr, "rr_finished")

    class CC(C.Structure):
        _fields_ = [("address", C.c_uint32), ("value", C.c_int)]

    e.core.CoreAddCheat.argtypes = [C.c_char_p, C.c_void_p, C.c_int]
    e.core.CoreCheatEnabled.argtypes = [C.c_char_p, C.c_int]
    chg = list(k["cheats"])
    cstate = {"i": 0, "active": [], "keep": [], "codes": []}

    def apply_cheats():
        while cstate["i"] < len(chg) and chg[cstate["i"]][0] <= rr_idx.value:
            for nm in cstate["active"]:
                e.core.CoreCheatEnabled(nm.encode(), 0)
            cstate["active"] = []
            cstate["codes"] = []
            for j, (name, codes) in enumerate(chg[cstate["i"]][1]):
                arr = (CC * len(codes))(*[CC(a, v) for a, v in codes])
                cstate["keep"].append(arr)
                nm = "c%d_%d_%s" % (cstate["i"], j, name)
                rc = e.core.CoreAddCheat(nm.encode(), C.cast(arr, C.c_void_p), len(codes))
                assert rc == 0, ("addcheat", rc)
                cstate["active"].append(nm)
                for a, v in codes:
                    cstate["codes"].append((j, a, v))
            cstate["i"] += 1

    session_settings = {
        "count_per_op": args.count_per_op,
        "count_per_op_denom_pot": 0,
        "si_dma_duration": args.si_dma if args.si_dma >= 0 else 2304,
        "expansion_pak": 0 if rs.get("disable_extra_mem") else 1,
        "save_type": rs.get("save_type", 2),
        "randomize_interrupt": 0,
        "save_loading_disabled": 1,
    }
    good_name = k.get("game_name") or rmgr_write.DEFAULT_GOOD_NAME
    client_name = args.client_name or rmgr_write.DEFAULT_CLIENT_NAME
    base_ts = k.get("timestamp", 0)

    def build_meta(match):
        open_idx = match.get("open_rr_idx", 0)
        rec_ms = base_ts * 1000 + round(open_idx * 1000.0 / 60.0) if base_ts else 0
        return {
            "good_name": good_name,
            "client_name": client_name,
            "recorded_at_ms": rec_ms,
            "player_names": k["names"],
            "session_settings": session_settings,
            "cheats": match.get("active_cheats", []),
            "scene_seed": match.get("scene_seed"),
            "scene_seed_prev": match.get("scene_seed_prev"),
        }

    tmp_work = tempfile.mkdtemp(prefix="rw_cands_", dir=args.workdir)
    st = {
        "n": 0,
        "t": time.time(),
        "rec": None,
        "closed": 0,
        "scr": None,
        "pseed": 0,
        "scene_seed": None,
        "scene_seed_prev": None,
        "saw_0x18": False,
        "hist18": [],
        "cand_seeds": None,
        "skip_next_match_save": False,
        "pending_parent_ps": 0,
        "mode": "parent",
        "child_info": None,
        "matches_out": [],
        "eof_seen": False,
        "capped": False,
        "stop_reason": None,
        "last_rr_idx": 0,
        "m1_searched": False,
        "consec_hard_desync": 0,
    }

    def stop_session(reason, end_rr=None):
        if st["stop_reason"] is None:
            st["stop_reason"] = reason
        rr_val = rr_idx.value if end_rr is None else end_rr
        if rr_val > st["last_rr_idx"]:
            st["last_rr_idx"] = rr_val
        e.stop()

    def on_open(match, mi):
        match["scene_seed"] = st["scene_seed"]
        match["scene_seed_prev"] = st["scene_seed_prev"]
        match["open_rr_idx"] = rr_idx.value
        match["open_vi"] = st["n"]
        match["active_cheats"] = list(cstate["codes"])

    def on_frame(match, fi):
        if fi == 0 and "go_rr_idx" not in match:
            match["go_rr_idx"] = rr_idx.value

    def on_close(match):
        m_idx = len(st["rec"].matches)
        mode = st["mode"]
        if mode == "cand":
            ci = st["child_info"]
            if m_idx == ci["target_match"]:
                rmgr_write.write_rmgr(ci["rmgr_path"], match, build_meta(match))
                with open(ci["json_path"], "w") as f:
                    json.dump({
                        "opened": True,
                        "frames": len(match["frames"]),
                        "eof": bool(st["eof_seen"]),
                        "capped": bool(st["capped"] and not st["eof_seen"]),
                        "end_rr_idx": rr_idx.value,
                        "seed": ci["seed"],
                        "go_rr_idx": match.get("go_rr_idx"),
                        "open_rr_idx": match.get("open_rr_idx"),
                        "open_vi": match.get("open_vi"),
                        "scene_seed": ssb.s32(match["scene_seed"]) if match["scene_seed"] is not None else None,
                    }, f)
                os._exit(0)
            return

        # Parent mode
        st["closed"] += 1
        if rr_idx.value > st["last_rr_idx"]:
            st["last_rr_idx"] = rr_idx.value
        if st["skip_next_match_save"]:
            st["skip_next_match_save"] = False
            st["pending_parent_ps"] = 0
            st["saw_0x18"] = False
            st["hist18"] = []
            st["cand_seeds"] = None
            print("parent advanced through match %d (%d frames)" % (m_idx, len(match["frames"])), flush=True)
            if st["closed"] >= args.max_matches:
                stop_session("max_matches")
            return

        # Either Match 1 or a Match M >= 2 that skipped 0x18 completely
        out_name = "%s-%d.rmgr" % (args.stem, m_idx)
        out_path = os.path.join(args.out, out_name)
        rmgr_write.write_rmgr(out_path, match, build_meta(match))
        parsed_m = rmgr.load(out_path)
        skipped_18 = (m_idx >= 2 and not st["saw_0x18"])
        has_cpu = any(t == 1 for t in parsed_m.slot_types)
        go_rr = match.get("go_rr_idx")
        exp_frames, exp_mode = check.estimate_match_length(k["records"], k["nplayers"], go_rr)
        _, _, scored = rw_mod.score_candidates(
            [{"rewind": 0, "seed": ssb.s32(match["scene_seed"]) if match["scene_seed"] is not None else None,
              "match": parsed_m, "is_last": bool(st["eof_seen"]),
              "capped": bool(st["capped"] and not st["eof_seen"])}],
            exp=exp, humans=humans, expected_frames=exp_frames, expected_mode=exp_mode,
        )
        # Never excuse skipped_0x18 matches as netplay_desync_likely without a rewind search.
        is_netplay_tail = bool(
            not has_cpu and not skipped_18 and scored
            and (scored[0].get("stats") or {}).get("netplay_desync_likely")
        )
        skipped_reason = ("cpu" if has_cpu
                          else ("skipped_0x18" if skipped_18
                                else ("netplay_desync_likely" if is_netplay_tail else None)))
        chosen, needs_rev = rw_mod.select_candidate(
            scored, skipped_0x18=skipped_18, skipped_reason=skipped_reason,
        )
        st["matches_out"].append({
            "match": m_idx,
            "file": out_name,
            "frames": chosen["frames"],
            "expected_frames": exp_frames,
            "expected_mode": exp_mode,
            "open_rr_idx": match.get("open_rr_idx"),
            "go_rr_idx": go_rr,
            "end_rr_idx": rr_idx.value,
            "capped": bool(st["capped"]),
            "verdict": chosen["verdict"],
            "score": chosen["score"],
            "reasons": chosen["reasons"],
            "chosen_rewind": 0,
            "chosen_seed": chosen["seed"],
            "saw_0x18": st["saw_0x18"],
            "skipped_0x18": skipped_18,
            "has_cpu": has_cpu,
            "netplay_desync_likely": is_netplay_tail,
            "first_incoherent_frame": (chosen.get("stats") or {}).get("first_incoherent_frame"),
            "skipped": skipped_reason,
            "needs_review": needs_rev,
            "opening_sds": chosen["opening_sds"],
            "diverge_frame": None,
            "stats": chosen["stats"],
            "candidates": scored,
        })
        if not has_cpu and chosen["verdict"] == "desync" and chosen.get("length_diff") is not None and abs(chosen["length_diff"]) > 1000:
            st["consec_hard_desync"] += 1
        else:
            st["consec_hard_desync"] = 0
        print("match %d saved (%d frames, exp=%s, %s%s)" % (
            m_idx, chosen["frames"], exp_frames, chosen["verdict"],
            ", skipped=%s" % skipped_reason if skipped_reason else ""), flush=True)
        st["saw_0x18"] = False
        st["hist18"] = []
        st["cand_seeds"] = None
        if st["closed"] >= args.max_matches:
            stop_session("max_matches")

    def wait_child(pid, limit_sec):
        """Wait for an exact recorded child PID, enforcing an optional wall-clock timeout."""
        if not limit_sec or limit_sec <= 0:
            os.waitpid(pid, 0)
            return True
        deadline = time.monotonic() + limit_sec
        while True:
            wpid, _ = os.waitpid(pid, os.WNOHANG)
            if wpid == pid:
                return True
            if time.monotonic() >= deadline:
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                os.waitpid(pid, 0)
                return False
            time.sleep(0.05)

    def probe_0x18_seeds(max_pos):
        """Called in parent right when scr transitions to 0x18.
        Forks Child 1 to find exact 0x18 exit + hist18, and (if max_pos > 0) Child 2
        with START masked around exit to capture exact +1..+max_pos confetti seeds."""
        p1_json = os.path.join(tmp_work, "probe_exit_%d.json" % st["n"])
        sys.stdout.flush()
        pid = os.fork()
        if pid == 0:
            st["mode"] = "probe_exit"
            st["child_info"] = {"json_path": p1_json, "hist18": [st["rec"].m.r32(ssb.RNG_SEED)]}
            return None  # child continues emulation
        ok_p1 = wait_child(pid, args.cand_timeout)
        if not ok_p1 or not os.path.exists(p1_json):
            return {"exited": False, "eof": False, "timeout": not ok_p1, "rr_idx": rr_idx.value}
        with open(p1_json) as f:
            p1 = json.load(f)
        os.remove(p1_json)
        if not p1.get("exited"):
            return p1

        plus_seeds = {}
        if max_pos > 0:
            exit_vi = p1["exit_vi"]
            exit_rr = p1["exit_rr_idx"]
            lo = max(0, exit_rr - 8)
            hi = min(nrecs, exit_rr + max_pos + 12)
            saved = []
            for idx in range(lo, hi):
                for j in range(k["nplayers"]):
                    pos = idx * k["nplayers"] + j
                    saved.append((pos, words[pos]))
                    words[pos] = words[pos] & ~START_MASK_HI
            p2_json = os.path.join(tmp_work, "probe_plus_%d.json" % st["n"])
            sys.stdout.flush()
            pid2 = os.fork()
            if pid2 == 0:
                st["mode"] = "probe_plus1"
                st["child_info"] = {
                    "json_path": p2_json,
                    "exit_vi": exit_vi,
                    "target_vi": exit_vi + max_pos,
                    "plus": {},
                }
                return None  # child continues emulation
            wait_child(pid2, args.cand_timeout)
            # Immediately restore original controller words in parent
            for pos, orig in saved:
                words[pos] = orig
            if os.path.exists(p2_json):
                with open(p2_json) as f:
                    plus_seeds = {int(kk): vv for kk, vv in json.load(f).items()}
                os.remove(p2_json)

        hist18 = p1["hist18"]
        exit_seed = p1["exit_seed"]
        cseeds = {}
        for r in rewinds:
            if r == 0:
                cseeds[r] = exit_seed
            elif r < 0:
                if len(hist18) >= abs(r):
                    cseeds[r] = hist18[r]
            else:
                if r in plus_seeds:
                    cseeds[r] = plus_seeds[r]
        return {"exited": True, "cand_seeds": cseeds}

    def run_rewind_search(cseeds):
        """Called in parent right when scr leaves 0x18 (to 0x10).
        Stage 1 evaluates candidate 0x18 rewinds at 0x16 poll_shift=0. If no candidate
        is clean (and the match is not a CPU match), Stage 2 evaluates non-zero 0x16
        poll shifts (default +1, then -1) combined with the candidate rewinds, stopping
        after the first poll shift that yields a clean match. Saves winning .rmgr and
        carries BOTH winning seed and winning poll shift forward in parent."""
        next_m = len(st["rec"].matches) + 1
        # Once 2+ consecutive matches ended in catastrophic length-mismatched desync,
        # the tape is thousands of frames off from the menus; avoid spending 15x forks
        # on an unrecoverable tail.
        if st["consec_hard_desync"] >= 2:
            ordered = [0]
        else:
            ordered = [0] + [r for r in rewinds if r != 0]
        start_rr = rr_idx.value
        cand_files = {}
        all_scored = []
        diverge_frame = None
        has_cpu = False
        is_netplay_tail = False
        open_rr0 = None
        go_rr0 = None
        exp0 = None
        exp_mode0 = None
        any_timeout = False
        any_capped = False
        all_no_open_eof = True
        no_open_count = 0
        max_end_rr = start_rr

        def eval_poll_shift(ps_val):
            nonlocal has_cpu, is_netplay_tail, open_rr0, go_rr0, exp0, exp_mode0
            nonlocal any_timeout, any_capped, all_no_open_eof, no_open_count, max_end_rr
            batch_entries = []
            b_go_rr = None
            b_open_rr = None
            ref_open_delta = None
            for r in ordered:
                if r not in cseeds:
                    continue
                sd = cseeds[r] & 0xFFFFFFFF
                c_rmgr = os.path.join(tmp_work, "m%d_rw%d_ps%d.rmgr" % (next_m, r, ps_val))
                c_json = os.path.join(tmp_work, "m%d_rw%d_ps%d.json" % (next_m, r, ps_val))
                if ref_open_delta is not None:
                    c_menu_cap = max(18000, ref_open_delta + 12000)
                elif r == 0 and ps_val == 0:
                    c_menu_cap = max(90000, args.max_match_vis * 2) if args.max_match_vis > 0 else 0
                else:
                    c_menu_cap = 36000
                sys.stdout.flush()
                pid = os.fork()
                if pid == 0:
                    st["mode"] = "cand"
                    st["capped"] = False
                    st["eof_seen"] = False
                    st["child_info"] = {
                        "target_match": next_m,
                        "rmgr_path": c_rmgr,
                        "json_path": c_json,
                        "seed": ssb.s32(sd),
                        "start_vi": st["n"],
                        "menu_cap": c_menu_cap,
                        "pending_ps": ps_val,
                        "ps_applied": False,
                    }
                    if r != 0:
                        st["rec"].m.w32(ssb.RNG_SEED, sd)
                    return None  # child continues emulation
                ok_wait = wait_child(pid, args.cand_timeout)
                if not ok_wait or not os.path.exists(c_json):
                    if not ok_wait:
                        any_timeout = True
                    all_no_open_eof = False
                    if os.path.exists(c_rmgr):
                        os.remove(c_rmgr)
                    # Do not abort the session on rw=0 timeout; keep trying other rewinds/poll shifts.
                    continue
                with open(c_json) as f:
                    res = json.load(f)
                os.remove(c_json)
                if res.get("end_rr_idx") is not None and res["end_rr_idx"] > max_end_rr:
                    max_end_rr = res["end_rr_idx"]
                if res.get("capped") and not res.get("eof"):
                    any_capped = True
                if not res.get("opened"):
                    no_open_count += 1
                    if not res.get("eof") or res.get("capped"):
                        all_no_open_eof = False
                    if os.path.exists(c_rmgr):
                        os.remove(c_rmgr)
                    # Only stop early on genuine EOF with < 60s of tape left after 0x18 exit
                    # (players exited to CSS after their final match and ended the session).
                    if (r == 0 and ps_val == 0 and res.get("eof")
                            and not res.get("capped") and (nrecs - start_rr) < 3600):
                        return ("eof_tail", None, [])
                    # If neither rw=0 nor the first non-zero rewind opened any match at this
                    # poll shift, stop burning full-tape runs on the remaining rewinds and let
                    # Stage 2 test other poll shifts instead.
                    if not batch_entries and r != 0:
                        break
                    continue
                parsed_c = rmgr.load(c_rmgr)
                if ref_open_delta is None and res.get("open_vi") is not None:
                    ref_open_delta = max(0, res["open_vi"] - st["n"])
                if b_go_rr is None and res.get("go_rr_idx") is not None:
                    b_go_rr = res.get("go_rr_idx")
                if b_open_rr is None and res.get("open_rr_idx") is not None:
                    b_open_rr = res.get("open_rr_idx")
                cand_files[(r, ps_val)] = c_rmgr
                c_eof = bool(res.get("eof"))
                c_capped = bool(res.get("capped") and not c_eof)
                batch_entries.append({
                    "rewind": r,
                    "poll_shift": ps_val,
                    "seed": ssb.s32(sd),
                    "match": parsed_c,
                    "is_last": c_eof,
                    "capped": c_capped,
                    "end_rr_idx": res.get("end_rr_idx"),
                    "open_rr_idx": res.get("open_rr_idx"),
                    "go_rr_idx": res.get("go_rr_idx"),
                })
                # Decision (user, Task 1c): skip rewind search on any match with a CPU seated.
                if r == 0 and ps_val == 0 and any(t == 1 for t in parsed_c.slot_types):
                    has_cpu = True
                    break

            if not batch_entries:
                return ("empty", None, [])

            b_exp, b_mode = check.estimate_match_length(k["records"], k["nplayers"], b_go_rr)
            if ps_val == 0:
                open_rr0, go_rr0, exp0, exp_mode0 = b_open_rr, b_go_rr, b_exp, b_mode
            b_div, _, b_scored = rw_mod.score_candidates(
                batch_entries, exp=exp, humans=humans, expected_frames=b_exp, expected_mode=b_mode,
            )
            for sc, ent in zip(b_scored, batch_entries):
                sc["expected_mode"] = b_mode
                sc["open_rr_idx"] = ent.get("open_rr_idx", b_open_rr)
                sc["go_rr_idx"] = ent.get("go_rr_idx", b_go_rr)
                sc["end_rr_idx"] = ent.get("end_rr_idx")
                sc["capped"] = ent.get("capped", False)
            return ("ok", b_div, b_scored)

        # Stage 1: ps = 0 (fast path — identical to prior behavior when a clean match is found)
        r0 = eval_poll_shift(0)
        if r0 is None:
            return False  # inside candidate child
        status0, div0, scored0 = r0
        if status0 == "eof_tail":
            stop_session("eof", max_end_rr)
            return True
        if status0 == "ok" and scored0:
            diverge_frame = div0
            all_scored.extend(scored0)

        # Stage 2: If ps=0 found no clean match (including if ps=0 opened nothing with >=60s left!)
        # and not a CPU match or already on a hard-desynced tail, try non-zero 0x16 poll shifts
        # BEFORE ever falling back to the netplay_desync_likely label.
        has_clean = any(c["verdict"] == "ok" for c in all_scored)
        if not has_clean and not has_cpu and st["consec_hard_desync"] == 0:
            extra_ps = [p for p in poll_shifts if p != 0]
            for ps_val in extra_ps:
                rp = eval_poll_shift(ps_val)
                if rp is None:
                    return False  # inside candidate child
                st_p, div_p, scored_p = rp
                if st_p == "ok" and scored_p:
                    all_scored.extend(scored_p)
                    if any(c["verdict"] == "ok" for c in scored_p):
                        diverge_frame = div_p
                        break

        if not all_scored:
            if any_timeout:
                stop_session("cand_timeout", start_rr)
            elif any_capped:
                stop_session("max_match_vis", start_rr)
            elif no_open_count > 0 and all_no_open_eof and max_end_rr >= nrecs - 60:
                stop_session("eof" if (nrecs - start_rr) < 3600 else "eof_no_open", max_end_rr)
            else:
                stop_session("no_match_opened", start_rr)
            return True

        # Apply netplay_desync_likely ONLY after the full search finds no clean candidate.
        if has_cpu:
            skipped_reason = "cpu"
            chosen, needs_rev = rw_mod.select_candidate(
                all_scored, skipped_0x18=False, skipped_reason="cpu",
            )
        else:
            chosen, needs_rev = rw_mod.select_candidate(
                all_scored, skipped_0x18=False, skipped_reason=None,
            )
            if (chosen["verdict"] != "ok"
                    and not chosen.get("capped")
                    and bool((chosen.get("stats") or {}).get("netplay_desync_likely"))):
                is_netplay_tail = True
                skipped_reason = "netplay_desync_likely"
                needs_rev = False
            else:
                skipped_reason = None
        win_r = chosen["rewind"]
        win_ps = chosen.get("poll_shift", 0) or 0
        out_name = "%s-%d.rmgr" % (args.stem, next_m)
        out_path = os.path.join(args.out, out_name)
        shutil.copy2(cand_files[(win_r, win_ps)], out_path)
        for p in cand_files.values():
            if os.path.exists(p):
                os.remove(p)

        win_exp = chosen.get("expected_frames", exp0)
        win_mode = chosen.get("expected_mode", exp_mode0)
        win_end_rr = chosen.get("end_rr_idx") or max_end_rr
        if win_end_rr > st["last_rr_idx"]:
            st["last_rr_idx"] = win_end_rr
        st["matches_out"].append({
            "match": next_m,
            "file": out_name,
            "frames": chosen["frames"],
            "expected_frames": win_exp,
            "expected_mode": win_mode,
            "open_rr_idx": chosen.get("open_rr_idx", open_rr0),
            "go_rr_idx": chosen.get("go_rr_idx", go_rr0),
            "end_rr_idx": win_end_rr,
            "capped": bool(chosen.get("capped")),
            "verdict": chosen["verdict"],
            "score": chosen["score"],
            "reasons": chosen["reasons"],
            "chosen_rewind": win_r,
            "chosen_poll_shift": win_ps,
            "chosen_seed": chosen["seed"],
            "saw_0x18": True,
            "skipped_0x18": False,
            "has_cpu": has_cpu,
            "netplay_desync_likely": is_netplay_tail,
            "first_incoherent_frame": (chosen.get("stats") or {}).get("first_incoherent_frame"),
            "skipped": skipped_reason,
            "needs_review": needs_rev,
            "opening_sds": chosen["opening_sds"],
            "diverge_frame": diverge_frame,
            "stats": chosen["stats"],
            "candidates": all_scored,
        })
        if not has_cpu and chosen["verdict"] == "desync" and chosen.get("length_diff") is not None and abs(chosen["length_diff"]) > 1000:
            st["consec_hard_desync"] += 1
        else:
            st["consec_hard_desync"] = 0
        ps_tag = " ps=%+d" % win_ps if win_ps else ""
        print("match %d rewind search -> rw=%+d%s (%d frames, exp=%s, %s, review=%s%s) from %s" % (
            next_m, win_r, ps_tag, chosen["frames"], win_exp, chosen["verdict"], needs_rev,
            ", skipped=%s" % skipped_reason if skipped_reason else "",
            [(c["rewind"], c.get("poll_shift", 0), c["verdict"], c["frames"]) for c in all_scored]), flush=True)

        if chosen.get("capped"):
            stop_session("max_match_vis", win_end_rr)
            return True
        if chosen["is_last"]:
            stop_session("eof", win_end_rr)
            return True  # krec ended during winning match; no need to advance parent

        # Carry winning seed AND winning 0x16 poll shift forward in parent so Match M+1 starts cleanly!
        st["rec"].m.w32(ssb.RNG_SEED, cseeds[win_r] & 0xFFFFFFFF)
        st["pending_parent_ps"] = win_ps
        st["skip_next_match_save"] = True
        st["cand_seeds"] = None
        return False

    def run_m1_poll_search():
        """Called in parent right when scr enters 0x16 for Match 1.
        Runs shift 0 first (byte-identical to unmodified Match 1). If shift 0 passes
        or is a CPU match, stops immediately without trying other shifts. Otherwise
        evaluates the remaining bounded poll shifts (default +1, -1, +2, -2) at 0x16
        entry, picks the clean winner (closest to expected_frames), saves its .rmgr,
        and carries the poll shift forward in parent for Match 2..N."""
        ordered = [0] + [sh for sh in m1_poll_shifts if sh != 0]
        start_rr = rr_idx.value
        cand_files = {}
        scored_all = []
        base_seed = ssb.s32(st["scene_seed"]) if st["scene_seed"] is not None else None
        has_cpu = False
        is_netplay_tail = False
        open_rr0 = None
        go_rr0 = None
        exp0 = None
        exp_mode0 = None
        any_timeout = False
        any_capped = False
        max_end_rr = start_rr
        for sh in ordered:
            c_rmgr = os.path.join(tmp_work, "m1_sh%d.rmgr" % sh)
            c_json = os.path.join(tmp_work, "m1_sh%d.json" % sh)
            sys.stdout.flush()
            pid = os.fork()
            if pid == 0:
                st["mode"] = "cand"
                st["capped"] = False
                st["eof_seen"] = False
                st["child_info"] = {
                    "target_match": 1,
                    "rmgr_path": c_rmgr,
                    "json_path": c_json,
                    "seed": base_seed,
                    "start_vi": st["n"],
                }
                if sh != 0:
                    rr_idx.value = max(0, min(nrecs, rr_idx.value + sh))
                return False  # child continues emulation (and will call rec.on_frame())
            ok_wait = wait_child(pid, args.cand_timeout)
            if not ok_wait or not os.path.exists(c_json):
                if not ok_wait:
                    any_timeout = True
                if os.path.exists(c_rmgr):
                    os.remove(c_rmgr)
                continue
            with open(c_json) as f:
                res = json.load(f)
            os.remove(c_json)
            if res.get("end_rr_idx") is not None and res["end_rr_idx"] > max_end_rr:
                max_end_rr = res["end_rr_idx"]
            if res.get("capped"):
                any_capped = True
            if not res.get("opened"):
                if os.path.exists(c_rmgr):
                    os.remove(c_rmgr)
                continue
            parsed_c = rmgr.load(c_rmgr)
            c_go = res.get("go_rr_idx")
            c_eof = bool(res.get("eof"))
            c_capped = bool(res.get("capped") and not c_eof)
            c_exp, c_mode = check.estimate_match_length(k["records"], k["nplayers"], c_go)
            _, _, sc_one = rw_mod.score_candidates(
                [{"rewind": 0, "poll_shift": sh, "seed": base_seed, "match": parsed_c,
                  "is_last": c_eof, "capped": c_capped}],
                exp=exp, humans=humans, expected_frames=c_exp, expected_mode=c_mode,
            )
            entry = sc_one[0]
            entry["expected_mode"] = c_mode
            entry["open_rr_idx"] = res.get("open_rr_idx")
            entry["go_rr_idx"] = c_go
            entry["end_rr_idx"] = res.get("end_rr_idx")
            entry["capped"] = c_capped
            cand_files[sh] = c_rmgr
            scored_all.append(entry)
            if sh == 0:
                open_rr0 = res.get("open_rr_idx")
                go_rr0 = c_go
                exp0 = c_exp
                exp_mode0 = c_mode
                has_cpu = any(t == 1 for t in parsed_c.slot_types)
                # Fast path: Match 1 already clean at shift 0 or CPU match.
                # Never short-circuit on netplay_desync_likely before testing other poll shifts.
                if entry["verdict"] == "ok" or has_cpu:
                    break

        if not scored_all:
            if any_timeout:
                stop_session("m1_timeout", start_rr)
            elif any_capped:
                stop_session("max_match_vis", start_rr)
            else:
                stop_session("m1_failed", start_rr)
            return True

        if has_cpu:
            skipped_reason = "cpu"
            chosen, needs_rev = rw_mod.select_candidate(
                scored_all, skipped_0x18=False, skipped_reason="cpu",
            )
        else:
            chosen, needs_rev = rw_mod.select_candidate(
                scored_all, skipped_0x18=False, skipped_reason=None,
            )
            if (chosen["verdict"] != "ok"
                    and not chosen.get("capped")
                    and bool((chosen.get("stats") or {}).get("netplay_desync_likely"))):
                is_netplay_tail = True
                skipped_reason = "netplay_desync_likely"
                needs_rev = False
            else:
                skipped_reason = None
        win_sh = chosen.get("poll_shift", 0) or 0
        out_name = "%s-1.rmgr" % args.stem
        out_path = os.path.join(args.out, out_name)
        shutil.copy2(cand_files[win_sh], out_path)
        for p in cand_files.values():
            if os.path.exists(p):
                os.remove(p)

        win_exp = chosen.get("expected_frames")
        win_mode = chosen.get("expected_mode")
        win_end_rr = chosen.get("end_rr_idx") or max_end_rr
        if win_end_rr > st["last_rr_idx"]:
            st["last_rr_idx"] = win_end_rr
        st["matches_out"].append({
            "match": 1,
            "file": out_name,
            "frames": chosen["frames"],
            "expected_frames": win_exp,
            "expected_mode": win_mode,
            "open_rr_idx": chosen.get("open_rr_idx", open_rr0),
            "go_rr_idx": chosen.get("go_rr_idx", go_rr0),
            "end_rr_idx": win_end_rr,
            "capped": bool(chosen.get("capped")),
            "verdict": chosen["verdict"],
            "score": chosen["score"],
            "reasons": chosen["reasons"],
            "chosen_rewind": 0,
            "chosen_poll_shift": win_sh,
            "chosen_seed": chosen["seed"],
            "saw_0x18": False,
            "skipped_0x18": False,
            "has_cpu": has_cpu,
            "netplay_desync_likely": is_netplay_tail,
            "first_incoherent_frame": (chosen.get("stats") or {}).get("first_incoherent_frame"),
            "skipped": skipped_reason,
            "needs_review": needs_rev,
            "opening_sds": chosen["opening_sds"],
            "diverge_frame": None,
            "stats": chosen["stats"],
            "candidates": scored_all,
        })
        if not has_cpu and chosen["verdict"] == "desync" and chosen.get("length_diff") is not None and abs(chosen["length_diff"]) > 1000:
            st["consec_hard_desync"] += 1
        else:
            st["consec_hard_desync"] = 0
        print("match 1 saved (poll_shift=%+d, %d frames, exp=%s, %s, review=%s%s) from %s" % (
            win_sh, chosen["frames"], win_exp, chosen["verdict"], needs_rev,
            ", skipped=%s" % skipped_reason if skipped_reason else "",
            [(c.get("poll_shift", 0), c["verdict"], c["frames"]) for c in scored_all]), flush=True)

        if chosen.get("capped"):
            stop_session("max_match_vis", win_end_rr)
            return True
        if chosen["is_last"]:
            stop_session("eof", win_end_rr)
            return True
        if args.max_matches <= 1:
            stop_session("max_matches", win_end_rr)
            return True

        # Carry winning poll shift forward in parent so Match 2..N stay aligned!
        if win_sh != 0:
            rr_idx.value = max(0, min(nrecs, rr_idx.value + win_sh))
        st["skip_next_match_save"] = True
        return False

    def cb(fi):
        rr.rr_vi()
        st["n"] += 1
        apply_cheats()
        if st["rec"] is None:
            mem = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(mem, {"on_open": on_open, "on_frame": on_frame, "on_close": on_close})

        mem = st["rec"].m
        scr = mem.r8(ssb.CURRENT_SCREEN)
        prev_scr = st["scr"]
        eof = bool(rr_fin.value)
        st["eof_seen"] = eof

        # Probe modes (children running inside 0x18)
        if st["mode"] == "probe_exit":
            ci = st["child_info"]
            if scr != 0x18:
                with open(ci["json_path"], "w") as f:
                    json.dump({
                        "exited": True,
                        "exit_vi": st["n"],
                        "exit_rr_idx": rr_idx.value,
                        "exit_seed": mem.r32(ssb.RNG_SEED),
                        "hist18": ci["hist18"],
                    }, f)
                os._exit(0)
            ci["hist18"].append(mem.r32(ssb.RNG_SEED))
            if eof:
                with open(ci["json_path"], "w") as f:
                    json.dump({"exited": False, "eof": True, "rr_idx": rr_idx.value}, f)
                os._exit(0)
            st["scr"] = scr
            return

        if st["mode"] == "probe_plus1":
            ci = st["child_info"]
            if st["n"] > ci["exit_vi"] and scr == 0x18:
                ci["plus"][st["n"] - ci["exit_vi"]] = mem.r32(ssb.RNG_SEED)
            if st["n"] >= ci["target_vi"] or scr != 0x18 or eof:
                with open(ci["json_path"], "w") as f:
                    json.dump(ci["plus"], f)
                os._exit(0)
            st["scr"] = scr
            return

        # Track battle scene switch BEFORE rec.on_frame() (matches Replay.cpp exactly)
        if scr == ssb.SCREEN_VS_MATCH and prev_scr != scr:
            st["scene_seed"] = mem.r32(ssb.RNG_SEED)
            st["scene_seed_prev"] = st["pseed"]
            if (st["mode"] == "parent" and st["closed"] == 0 and not st["m1_searched"]
                    and len(m1_poll_shifts) > 1):
                st["m1_searched"] = True
                stop_now = run_m1_poll_search()
                if st["mode"] != "cand" and stop_now:
                    if st["stop_reason"] is None:
                        stop_session("m1_failed")
                    return
            elif st["mode"] == "parent" and st["pending_parent_ps"] != 0:
                rr_idx.value = max(0, min(nrecs, rr_idx.value + st["pending_parent_ps"]))
                st["pending_parent_ps"] = 0
            elif st["mode"] == "cand":
                ci = st["child_info"]
                if not ci.get("ps_applied") and ci.get("pending_ps", 0) != 0:
                    ci["ps_applied"] = True
                    rr_idx.value = max(0, min(nrecs, rr_idx.value + ci["pending_ps"]))

        st["rec"].on_frame()

        # Candidate child EOF / safety cap handling
        # --max-match-vis counts ONLY active match VIs (while recording), never CSS/lobby
        # wait time between matches; hitting the cap sets capped=True and NEVER eof_seen=True.
        if st["mode"] == "cand":
            ci = st["child_info"]
            in_match = (st["rec"].state == "recording" and st["rec"].cur is not None)
            if in_match:
                open_vi = st["rec"].cur.get("open_vi", ci["start_vi"])
                hit_cap = (args.max_match_vis > 0 and (st["n"] - open_vi) >= args.max_match_vis)
            else:
                menu_cap = ci.get("menu_cap")
                if menu_cap is None:
                    menu_cap = max(90000, args.max_match_vis * 2) if args.max_match_vis > 0 else 0
                hit_cap = (menu_cap > 0 and (st["n"] - ci["start_vi"]) >= menu_cap)
            if eof or hit_cap:
                if in_match:
                    # If EOF and VI cap land on the exact same VI, EOF wins (never leave both False).
                    st["eof_seen"] = bool(eof)
                    st["capped"] = bool(hit_cap and not eof)
                    st["rec"]._finalize(0, st["rec"].cb_index)
                with open(ci["json_path"], "w") as f:
                    json.dump({
                        "opened": False,
                        "eof": bool(eof),
                        "capped": bool(hit_cap and not eof),
                        "end_rr_idx": rr_idx.value,
                    }, f)
                os._exit(0)
            st["scr"] = scr
            st["pseed"] = mem.r32(ssb.RNG_SEED)
            return

        # Parent mode: handle 0x18 entry / exit
        if scr == 0x18 and prev_scr != 0x18 and st["closed"] >= 1 and not st["skip_next_match_save"]:
            st["saw_0x18"] = True
            st["hist18"] = [mem.r32(ssb.RNG_SEED)]
            max_pos = max((r for r in rewinds if r > 0), default=0)
            if max_pos > 0:
                res = probe_0x18_seeds(max_pos)
                if res is None:
                    # We are inside one of the probe children!
                    st["scr"] = scr
                    st["pseed"] = mem.r32(ssb.RNG_SEED)
                    return
                if not res.get("exited"):
                    stop_session("eof" if res.get("eof") else "probe_0x18_no_exit", res.get("rr_idx"))
                    return
                st["cand_seeds"] = res["cand_seeds"]
        elif scr == 0x18 and st["saw_0x18"] and st["cand_seeds"] is None:
            st["hist18"].append(mem.r32(ssb.RNG_SEED))
        elif prev_scr == 0x18 and scr != 0x18 and st["closed"] >= 1 and not st["skip_next_match_save"]:
            cseeds = st["cand_seeds"]
            if cseeds is None:
                exit_seed = mem.r32(ssb.RNG_SEED)
                cseeds = {}
                for r in rewinds:
                    if r == 0:
                        cseeds[r] = exit_seed
                    elif r < 0 and len(st["hist18"]) >= abs(r):
                        cseeds[r] = st["hist18"][r]
            stop_now = run_rewind_search(cseeds)
            if st["mode"] == "cand":
                # We are inside a candidate child!
                st["scr"] = scr
                st["pseed"] = mem.r32(ssb.RNG_SEED)
                return
            if stop_now:
                if st["stop_reason"] is None:
                    stop_session("no_match_opened")
                return

        st["scr"] = scr
        st["pseed"] = mem.r32(ssb.RNG_SEED)
        if args.max_open_vi > 0 and len(st["rec"].matches) == 0 and st["n"] >= args.max_open_vi:
            stop_session("max_open_vi")
            return
        if eof:
            if st["rec"].state == "recording":
                st["eof_seen"] = True
                st["capped"] = False
                st["rec"]._finalize(0, st["rec"].cb_index)
            stop_session("eof", rr_idx.value)

    try:
        e.set_frame_callback(cb)
        e.unlimited_speed()
        rc = e.execute()
        final_rr = max(st["last_rr_idx"], rr_idx.value)
        stop_reason = st["stop_reason"] or ("eof" if st["eof_seen"] else "unknown")
        with open(args.report, "w") as f:
            json.dump({
                "exec_rc": rc,
                "krec_records": nrecs,
                "last_rr_idx": final_rr,
                "krec_coverage": round(final_rr / nrecs, 4) if nrecs else 1.0,
                "stop_reason": stop_reason,
                "count_per_op": args.count_per_op,
                "si_dma_duration": args.si_dma,
                "matches": st["matches_out"],
            }, f, indent=1)
    finally:
        shutil.rmtree(tmp_work, ignore_errors=True)


if __name__ == "__main__":
    main()
