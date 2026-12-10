#!/usr/bin/env python3
"""Unit tests for automatic 0x18 rewind search selection, manifest generation,
and direct .rmgr serialization.

Run: python3 -I test_rewind.py
"""

import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
RESIM_DIR = os.path.join(REPO, "Tools", "rmgr-resim")
sys.path.insert(0, HERE)
sys.path.insert(0, RESIM_DIR)

import check  # noqa: E402
import rewind  # noqa: E402
import rmgr  # noqa: E402
import rmgr_write  # noqa: E402
from testutil import build_rmgr  # noqa: E402


def _cand(rw, verdict="ok", frames=8000, score=0, seed=100, is_last=False, length_diff=None, poll_shift=0):
    return {
        "rewind": rw,
        "poll_shift": poll_shift,
        "seed": seed,
        "verdict": verdict,
        "score": score,
        "frames": frames,
        "length_diff": length_diff,
        "reasons": [] if verdict == "ok" else [{"code": "unprovoked_deaths", "level": "suspect", "detail": "x", "frame": 2000}],
        "opening_sds": None,
        "stats": {"frames": frames, "characters": [1, 9, None, None], "stage": 6,
                  "placements": [1, -1, -1, -1], "stocks": 4},
        "is_last": is_last,
    }


class RewindSelectionTests(unittest.TestCase):
    def test_parse_rewinds(self):
        self.assertEqual(rewind.parse_rewinds("0,-1,-2,-3,1"), (0, -1, -2, -3, 1))
        self.assertEqual(rewind.parse_rewinds(" 0 , +1 , -2 "), (0, 1, -2))
        with self.assertRaises(ValueError):
            rewind.parse_rewinds(" , ")

    def test_picks_clean_candidate_that_plays_furthest(self):
        cands = [
            _cand(0, verdict="desync", frames=9999, score=3),
            _cand(-1, verdict="ok", frames=9683, score=0),
            _cand(-2, verdict="ok", frames=5100, score=0),
            _cand(-3, verdict="desync", frames=3505, score=2),
            _cand(1, verdict="suspect", frames=2697, score=1),
        ]
        chosen, needs_review = rewind.select_candidate(cands)
        self.assertFalse(needs_review)
        self.assertEqual(chosen["rewind"], -1)
        self.assertEqual(chosen["frames"], 9683)

    def test_tie_broken_by_smallest_abs_rewind_and_negative_over_positive(self):
        # 0 beats -1 on equal frame count
        cands = [_cand(-1, frames=8500), _cand(0, frames=8500), _cand(1, frames=8500)]
        chosen, needs_review = rewind.select_candidate(cands)
        self.assertFalse(needs_review)
        self.assertEqual(chosen["rewind"], 0)

        # -1 beats +1 on equal |rewind| and equal frame count
        cands2 = [_cand(1, frames=8500), _cand(-1, frames=8500), _cand(-2, frames=8500)]
        chosen2, needs_review2 = rewind.select_candidate(cands2)
        self.assertFalse(needs_review2)
        self.assertEqual(chosen2["rewind"], -1)

    def test_no_clean_candidate_sets_needs_review_and_picks_best_fallback(self):
        cands = [
            _cand(0, verdict="desync", frames=3200, score=3),
            _cand(-1, verdict="suspect", frames=5400, score=1),
            _cand(-2, verdict="desync", frames=6100, score=2),
        ]
        chosen, needs_review = rewind.select_candidate(cands)
        self.assertTrue(needs_review)
        self.assertEqual(chosen["rewind"], -1)

    def test_skipped_0x18_keeps_rewind_zero_and_marks_needs_review(self):
        # Even if another candidate looked ok, skipped_0x18 must not guess.
        cands = [
            _cand(0, verdict="ok", frames=4500, score=0),
            _cand(-1, verdict="ok", frames=9000, score=0),
        ]
        chosen, needs_review = rewind.select_candidate(cands, skipped_0x18=True)
        self.assertTrue(needs_review)
        self.assertEqual(chosen["rewind"], 0)

    def test_skipped_cpu_keeps_rewind_zero_and_marks_needs_review(self):
        cands = [_cand(0, verdict="ok", frames=4000, score=0, length_diff=10)]
        chosen, needs_review = rewind.select_candidate(cands, skipped_reason="cpu")
        self.assertTrue(needs_review)
        self.assertEqual(chosen["rewind"], 0)

    def test_expected_frames_prefers_closest_and_flags_ambiguous(self):
        # -1 is closest to expected_frames (diff +20) while -2 is further (+220) -> -1 wins cleanly
        cands = [
            _cand(-1, verdict="ok", frames=9020, length_diff=20),
            _cand(-2, verdict="ok", frames=9220, length_diff=220),
        ]
        chosen, needs_review = rewind.select_candidate(cands)
        self.assertEqual(chosen["rewind"], -1)
        self.assertFalse(needs_review)

        # Two diverged clean candidates within 120f of each other -> ambiguous (needs_review=True)
        cands_amb = [
            _cand(-1, verdict="ok", frames=9050, length_diff=50),
            _cand(-2, verdict="ok", frames=8910, length_diff=-90),
        ]
        chosen2, needs_review2 = rewind.select_candidate(cands_amb)
        self.assertEqual(chosen2["rewind"], -1)
        self.assertTrue(needs_review2)

        # Identical-frame candidates (did not diverge before match end) are NOT ambiguous
        cands_same = [
            _cand(0, verdict="ok", frames=2200, length_diff=10),
            _cand(-1, verdict="ok", frames=2200, length_diff=10),
        ]
        chosen3, needs_review3 = rewind.select_candidate(cands_same)
        self.assertEqual(chosen3["rewind"], 0)
        self.assertFalse(needs_review3)

    def test_cheat_subsets_helper(self):
        subs = rewind._cheat_subsets([(("a",),), (("b",),), (("c",),)])
        self.assertEqual(len(subs), 8)
        self.assertEqual(subs[0], ("G0+G1+G2", (0, 1, 2)))
        self.assertEqual(subs[-1], ("none", ()))
        # For >= 4 groups, bounded to all + drop-one + none (n + 2)
        subs4 = rewind._cheat_subsets([(("a",),), (("b",),), (("c",),), (("d",),)])
        self.assertEqual(len(subs4), 6)
        self.assertEqual(subs4[0], ("G0+G1+G2+G3", (0, 1, 2, 3)))
        self.assertEqual(subs4[-1], ("none", ()))

    def test_select_candidate_with_poll_shift_and_rewind(self):
        # Stage 1 (ps=0) all desync; Stage 2 (ps=+1) has a clean winner at rw=-1
        cands = [
            _cand(0, verdict="desync", frames=3757, score=5, length_diff=-7149, poll_shift=0),
            _cand(-1, verdict="desync", frames=7647, score=2, length_diff=-3259, poll_shift=0),
            _cand(0, verdict="desync", frames=3756, score=5, length_diff=-7149, poll_shift=1),
            _cand(-1, verdict="ok", frames=11120, score=0, length_diff=215, poll_shift=1),
        ]
        chosen, needs_review = rewind.select_candidate(cands)
        self.assertFalse(needs_review)
        self.assertEqual(chosen["rewind"], -1)
        self.assertEqual(chosen["poll_shift"], 1)

        # Tie-breaker prefers ps=0 over ps=±1 when both are equally close/long
        tied = [
            _cand(-1, verdict="ok", frames=9000, length_diff=20, poll_shift=1),
            _cand(-1, verdict="ok", frames=9000, length_diff=20, poll_shift=0),
        ]
        chosen2, needs_review2 = rewind.select_candidate(tied)
        self.assertFalse(needs_review2)
        self.assertEqual(chosen2["poll_shift"], 0)

        # skipped_0x18 / skipped_reason picks (rw=0, ps=0) even if (rw=-1, ps=+1) looked ok
        cands_skip = [
            _cand(-1, verdict="ok", frames=9000, length_diff=10, poll_shift=1),
            _cand(0, verdict="desync", frames=4500, length_diff=-4500, poll_shift=0),
        ]
        chosen3, needs_review3 = rewind.select_candidate(cands_skip, skipped_0x18=True)
        self.assertTrue(needs_review3)
        self.assertEqual(chosen3["rewind"], 0)
        self.assertEqual(chosen3["poll_shift"], 0)

    def test_score_candidates_with_consensus_opening_sds(self):
        # All 3 candidates share 2 deliberate opening SDs before divergence (f=1500).
        # rw=-1 stays clean to f=7200; rw=0 and rw=-2 desync after divergence (idle/neutral after 1500).
        m_clean = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500)], combat_start=700,
            diverge_at=1500, diverge_dx=0.0,
        ))
        m_bad0 = rmgr.parse(build_rmgr(
            frames=4000, stock_setting=3,
            sd_events=[(0, 220), (0, 500), (1, 2100), (1, 2800)],
            combat_start=700, hit_every=100,
            diverge_at=1500, diverge_dx=2500.0,
        ))
        m_bad2 = rmgr.parse(build_rmgr(
            frames=3500, stock_setting=3,
            sd_events=[(0, 220), (0, 500), (1, 2000), (1, 2600)],
            combat_start=700, hit_every=100,
            diverge_at=1500, diverge_dx=-2500.0,
        ))
        div, shared_osd, scored = rewind.score_candidates([
            {"rewind": 0, "seed": 10, "match": m_bad0, "is_last": False},
            {"rewind": -1, "seed": 11, "match": m_clean, "is_last": False},
            {"rewind": -2, "seed": 12, "match": m_bad2, "is_last": False},
        ])
        self.assertEqual(div, 1500)
        self.assertEqual(shared_osd, {"player": 1, "port": 0, "count": 2, "frames": [220, 500]})
        chosen, needs_review = rewind.select_candidate(scored)
        self.assertFalse(needs_review)
        self.assertEqual(chosen["rewind"], -1)
        self.assertEqual(chosen["verdict"], "ok")
        self.assertEqual(chosen["opening_sds"], {"player": 1, "count": 2, "frames": [220, 500]})

    def test_build_manifest_records_candidates_review_and_series(self):
        cands_m2 = [_cand(0, "desync", 3183, 2, seed=1), _cand(-1, "ok", 9683, 0, seed=2)]
        matches_info = [
            {
                "match": 1, "file": "s-1.rmgr", "frames": 8396, "verdict": "ok", "score": 0,
                "reasons": [], "chosen_rewind": 0, "chosen_seed": 1,
                "saw_0x18": False, "skipped_0x18": False, "needs_review": False,
                "opening_sds": None, "diverge_frame": None,
                "stats": {"characters": [1, 9, None, None], "stage": 6,
                          "placements": [1, -1, -1, -1], "stocks": 4},
                "candidates": [_cand(0, "ok", 8396, 0, seed=1)],
            },
            {
                "match": 2, "file": "s-2.rmgr", "frames": 9683, "verdict": "ok", "score": 0,
                "reasons": [], "chosen_rewind": -1, "chosen_seed": 2,
                "saw_0x18": True, "skipped_0x18": False, "needs_review": False,
                "opening_sds": {"player": 1, "count": 2, "frames": [220, 480]}, "diverge_frame": 1136,
                "stats": {"characters": [1, 7, None, None], "stage": 6,
                          "placements": [-1, 0, -1, -1], "stocks": 4},
                "candidates": cands_m2,
            },
        ]
        man = rewind.build_manifest("sess", "/tmp/sess.krec", 2, "file", (0, -1, -2, -3, 1), matches_info)
        self.assertEqual(man["status"], "clean")
        self.assertFalse(man["needs_review"])
        self.assertEqual(man["matches"][1]["chosen_rewind"], -1)
        self.assertEqual(len(man["matches"][1]["candidates"]), 2)
        self.assertEqual(man["matches"][1]["opening_sds"]["count"], 2)
        self.assertEqual(len(man["twelve_char_series"]), 1)
        self.assertEqual(man["twelve_char_series"][0]["stock_carryover_matches"], 1)


class RmgrWriterRoundTripTests(unittest.TestCase):
    def test_serialize_and_parse_v6_family3(self):
        fake_match = {
            "settings": {
                "stage": 6, "game_type": 2, "stock_setting": 3, "time_limit": 3,
                "damage_ratio": 100, "item_frequency": 0, "teams": 0,
                "handicap_mode": 0, "team_attack": 0, "rng_seed": 0x12345678,
                "characters": [1, 9, 28, 28], "costumes": [0, 0, 0, 0],
                "team_color": [0, 1, 2, 3], "port_team": [0, 1, 2, 3],
                "port_handicap": [9, 9, 0, 0], "port_cpu_level": [0, 0, 0, 0],
                "slot_types": [0, 0, 2, 2],
            },
            "frames": [
                {
                    "frame": f, "haz": 0, "seed": 1000 + f,
                    "ports": {
                        0: (0, 0, 0, (1, 0x0A, -100.0, 0.0, 1, 0.0, 0.0, 0, 3, 2, 0, 0, 0, 0, 0, 0, 1.0, 1.0, 0, 55, 0, 0.0)),
                        1: (0, 0, 0, (9, 0x0A, 100.0, 0.0, -1, 0.0, 0.0, 0, 3, 2, 0, 0, 0, 0, 0, 0, 1.0, 1.0, 0, 55, 0, 0.0)),
                    },
                    "items": [(0x80200000, 4, 10, 5.0, 10.0, 0.0, 1.0, 1.0)] if f == 2 else [],
                }
                for f in range(6)
            ],
            "end": (1, 5),
            "placements": [1, -1, -1, -1],
        }
        raw = rmgr_write.serialize_rmgr(fake_match, {
            "player_names": ["P1", "P2"],
            "scene_seed": 0x12345678,
            "scene_seed_prev": 0x12345670,
            "recorded_at_ms": 1700000000000,
        })
        m = rmgr.parse(raw)
        self.assertEqual(m.header.version, 6)
        self.assertEqual(m.header.family_version, 3)
        self.assertEqual(m.settings["stage"], 6)
        self.assertEqual(m.settings["scene_seed"], 0x12345678)
        self.assertEqual(m.settings["scene_seed_prev"], 0x12345670)
        self.assertEqual(m.final_frame, 5)
        self.assertEqual(m.end_reason, 1)
        self.assertEqual(m.placements, [1, -1, -1, -1])
        self.assertEqual(len(m.states[0]), 6)
        self.assertEqual(m.rng_seeds[0], (0, 1000))

    def test_build_manifest_marks_truncated_session_needs_review(self):
        # 0021 #1: even if all recorded matches are "ok", a session stopped early
        # (non-eof stop_reason or low krec_coverage) must be marked truncated & needs_review.
        m_ok = {
            "match": 1, "file": "s-1.rmgr", "frames": 6000, "expected_frames": 6000,
            "expected_mode": "quiet", "verdict": "ok", "score": 0, "reasons": [],
            "chosen_rewind": 0, "chosen_poll_shift": 0, "chosen_seed": 1,
            "saw_0x18": False, "skipped_0x18": False, "has_cpu": False,
            "netplay_desync_likely": False, "capped": False, "skipped": None,
            "needs_review": False, "opening_sds": None, "diverge_frame": None,
            "stats": {"frames": 6000, "characters": [1, 9, None, None], "stage": 6, "placements": [2, -1, -1, -1]},
            "candidates": [],
        }
        man_trunc = rewind.build_manifest(
            "sess", "/tmp/sess.krec", 2, "file", (0, -1), [m_ok],
            session_frames=100000, stop_reason="no_match_opened", last_rr_idx=7000,
        )
        self.assertTrue(man_trunc["truncated"])
        self.assertTrue(man_trunc["needs_review"])
        self.assertEqual(man_trunc["status"], "needs_review")
        self.assertEqual(man_trunc["stop_reason"], "no_match_opened")
        self.assertAlmostEqual(man_trunc["krec_coverage"], 0.07, places=3)

        # Genuine EOF with full coverage stays clean
        man_eof = rewind.build_manifest(
            "sess", "/tmp/sess.krec", 2, "file", (0, -1), [m_ok],
            session_frames=10000, stop_reason="eof", last_rr_idx=9950,
        )
        self.assertFalse(man_eof["truncated"])
        self.assertFalse(man_eof["needs_review"])
        self.assertEqual(man_eof["status"], "clean")

    def test_netplay_desync_likely_requires_coherent_opening_and_never_capped(self):
        # 0019 + 0021 #5: build a synthetic match with coherent opening (f0..f600)
        # followed by far-whiff incoherence (f600..f1200), ending by abort at EOF.
        m = rmgr.Match()
        m.header.version = 6
        m.header.game_family = "smash64"
        m.header.good_name = "Smash (J)"
        m.slot_types = [0, 0, 2, 2]
        m.settings = {
            "stage": 6, "game_type": 2, "stock_setting": 3, "time_limit": 0,
            "damage_ratio": 100, "item_frequency": 0, "teams": 0, "handicap_mode": 0,
            "characters": [1, 9, 0, 0], "port_team": [0, 1, 2, 3],
        }
        m.final_frame = 1200
        m.end_reason = 0
        m.placements = [3, 3, -1, -1]
        for f in range(1200):
            in_open = f < 600
            p0_x = -200.0 if in_open else -2000.0
            p1_x = 200.0 if in_open else 2000.0
            # Aimed hits in opening; far whiffs after f600
            p0_act = 0x0BE if (f % 40 == 5) else 0x00A
            p1_act = 0x028 if (in_open and f % 40 == 8) else 0x00A
            p1_dmg = (f // 40) * 10 if in_open else 150
            m.inputs[0].append((f, 0x8000 if (f % 40 == 5) else 0, 40, 0))
            m.inputs[1].append((f, 0, -40, 0))
            for p, ch, act, x, face, dmg in (
                (0, 1, p0_act, p0_x, 1, 0),
                (1, 9, p1_act, p1_x, -1, p1_dmg),
            ):
                st = m.states[p]
                st.frame.append(f); st.char.append(ch); st.action.append(act)
                st.x.append(x); st.y.append(0.0); st.facing.append(face)
                st.vx.append(0.0); st.vy.append(0.0); st.damage.append(dmg)
                st.stocks.append(3); st.jumps.append(2); st.grounded.append(1)
                st.hurtbox.append(0); st.hitstun.append(10 if act == 0x028 else 0)
                st.action_frame.append(0 if act == 0x0BE else 1); st.combo_hits.append(0)
                st.shield.append(55); st.special_hit.append(0)

        rs_eof, st_eof = check.analyze_match(m, is_last=True, expected_mode="eof", capped=False)
        self.assertTrue(st_eof["netplay_desync_likely"])
        self.assertIsNotNone(st_eof["first_incoherent_frame"])
        self.assertGreaterEqual(st_eof["first_incoherent_frame"], 600)
        self.assertTrue(any(r.code == "incoherent_play" for r in rs_eof))
        self.assertTrue(any(r.code == "netplay_desync_likely" for r in rs_eof))

        # Capped match must NEVER be marked netplay_desync_likely
        rs_cap, st_cap = check.analyze_match(m, is_last=True, expected_mode="eof", capped=True)
        self.assertFalse(st_cap["netplay_desync_likely"])
        self.assertFalse(any(r.code == "netplay_desync_likely" for r in rs_cap))

        # select_candidate must NOT clear needs_review if capped=True even with skipped_reason
        cand_cap = {
            "rewind": 0, "poll_shift": 0, "seed": 1, "verdict": "desync", "score": 3,
            "frames": 1200, "length_diff": 0, "reasons": [], "stats": st_cap,
            "is_last": False, "capped": True,
        }
        _, needs_rev_cap = rewind.select_candidate([cand_cap], skipped_reason="netplay_desync_likely")
        self.assertTrue(needs_rev_cap)

        cand_eof = {
            "rewind": 0, "poll_shift": 0, "seed": 1, "verdict": "desync", "score": 4,
            "frames": 1200, "length_diff": 0, "reasons": [], "stats": st_eof,
            "is_last": True, "capped": False,
        }
        _, needs_rev_eof = rewind.select_candidate([cand_eof], skipped_reason="netplay_desync_likely")
        self.assertFalse(needs_rev_eof)

    def test_select_candidate_prefers_more_coherent_fallback(self):
        # Phase C: among two equally-scored desync candidates, prefer the one that stays coherent longer
        c_early_bad = {
            "rewind": 0, "poll_shift": 0, "seed": 1, "verdict": "desync", "score": 3,
            "frames": 5000, "length_diff": 200, "reasons": [], "is_last": False,
            "stats": {"cusum_peak": 25.0, "first_incoherent_frame": 300, "aimed_attack_rate": 0.4},
        }
        c_late_bad = {
            "rewind": -1, "poll_shift": 0, "seed": 2, "verdict": "desync", "score": 3,
            "frames": 5000, "length_diff": 200, "reasons": [], "is_last": False,
            "stats": {"cusum_peak": 12.0, "first_incoherent_frame": 3500, "aimed_attack_rate": 0.8},
        }
        chosen, needs_rev = rewind.select_candidate([c_early_bad, c_late_bad])
        self.assertEqual(chosen["rewind"], -1)
        self.assertTrue(needs_rev)

    def test_run_in_process_group_kills_child_tree_on_timeout(self):
        # 0021 #2: verify start_new_session + killpg terminates grandchildren cleanly
        import subprocess
        with self.assertRaises(subprocess.TimeoutExpired):
            rewind._run_in_process_group(
                [sys.executable, "-c",
                 "import subprocess, sys, time; "
                 "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
                 "time.sleep(60)"],
                timeout_sec=0.3,
            )


if __name__ == "__main__":
    unittest.main()
