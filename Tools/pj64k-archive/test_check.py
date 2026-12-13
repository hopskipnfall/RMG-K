#!/usr/bin/env python3
"""Tests for rmgr.py and check.py.

Tests against real sample files are skipped when the samples are absent.
Run: python3 -I test_check.py   (or python3 -m unittest test_check from
Tools/pj64k-archive)
"""

import glob
import os
import struct
import sys
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check
import rmgr
from testutil import build_rmgr

SAMPLES = os.environ.get("RMGR_SAMPLES", "/home/agent/rmgr-replays/replays/nue replays")
GOOD_VANILLA = sorted(glob.glob(os.path.join(
    SAMPLES, "vanilla j ssb rom", "generated with 18c95402 while playing the game", "*.rmgr")))
GOOD_TEAMS = sorted(glob.glob(os.path.join(SAMPLES, "new teams", "*.rmgr")))
BAD_VANILLA = sorted(glob.glob(os.path.join(
    SAMPLES, "vanilla j ssb rom", "generated with 93e7bbdc from replays window", "*.rmgr")))
BAD_CHEATS = sorted(glob.glob(os.path.join(SAMPLES, "251001203505-pj64k-68dd11e90102-*.rmgr")))


class SyntheticReaderTests(unittest.TestCase):
    def test_scene_seed(self):
        m = rmgr.parse(build_rmgr(frames=10, scene_seed=-1234567))
        self.assertEqual(m.settings["rng_seed"], 12345)
        self.assertEqual(m.settings["scene_seed"], -1234567)
        self.assertEqual(m.settings["scene_seed_draws"], 3)
        self.assertEqual(m.settings["scene_seed_prev"], -1234567)
        self.assertEqual(m.rng_seeds, [(0, 1000), (5, 1005)])
        self.assertEqual(m.header.family_version, 3)
        # Flag clear: the field is present but unknown.
        m = rmgr.parse(build_rmgr(frames=10, scene_seed=99, scene_seed_valid=False))
        self.assertIsNone(m.settings["scene_seed"])
        # Older files (76-byte MatchSettings) still parse and have no scene seed.
        m = rmgr.parse(build_rmgr(frames=10))
        self.assertEqual(m.settings["rng_seed"], 12345)
        self.assertIsNone(m.settings["scene_seed"])
        self.assertEqual(m.rng_seeds, [])

    def test_reads_settings_and_state(self):
        m = rmgr.parse(build_rmgr(frames=300, characters=(1, 2)))
        self.assertEqual(m.header.version, 6)
        self.assertEqual(m.header.game_family, "smash64")
        self.assertEqual(m.settings["stage"], 6)
        self.assertEqual(m.settings["characters"][:2], [1, 2])
        self.assertEqual(m.seated_ports(), [0, 1])
        self.assertEqual(len(m.states[0]), 300)
        self.assertEqual(len(m.inputs[1]), 300)
        self.assertEqual(m.final_frame, 299)
        self.assertEqual(m.end_reason, 1)
        self.assertEqual(m.placements[2:], [-1, -1])

    def test_skips_unknown_events(self):
        m = rmgr.parse(build_rmgr(frames=100, extra_event=True))
        self.assertEqual(m.unknown_events, {0x20: 1})
        self.assertEqual(len(m.states[0]), 100)

    def test_shorter_state_frame_reads_missing_fields_as_zero(self):
        # An older writer declaring a 0x24-byte StateFrame has no hitstun field.
        data = build_rmgr(frames=5)
        h = rmgr.parse_header(data)
        ev = bytearray(zlib.decompress(data[136:136 + h.compressed_length]))
        # Rebuild with a smaller declared StateFrame size and truncated payloads.
        out = bytearray()
        count = ev[1]
        out += bytes([1, count])
        pos = 2
        for _ in range(count):
            code, size = struct.unpack_from("<BH", ev, pos)
            pos += 3
            out += struct.pack("<BH", code, 0x24 if code == 4 else size)
        while pos < len(ev):
            code = ev[pos]
            size = {0x02: 132, 0x03: 9, 0x04: 71, 0x05: 5, 0x08: 76, 0x09: 4}[code]
            payload = ev[pos + 1:pos + 1 + size]
            out += bytes([code]) + (payload[:0x24] if code == 4 else payload)
            pos += 1 + size
        comp = zlib.compress(bytes(out))
        hdr = bytearray(data[:136])
        struct.pack_into("<II", hdr, 0x80, len(out), len(comp))
        m = rmgr.parse(bytes(hdr) + comp)
        self.assertEqual(len(m.states[0]), 5)
        self.assertEqual(m.states[0].hitstun, [0] * 5)

    def test_bad_inputs(self):
        with self.assertRaises(rmgr.RmgrError):
            rmgr.parse(b"")
        with self.assertRaises(rmgr.RmgrError):
            rmgr.parse(b"XXXX" + b"\0" * 200)
        with self.assertRaises(rmgr.RmgrError):
            rmgr.parse(build_rmgr(frames=50)[:200])


class SyntheticCheckerTests(unittest.TestCase):
    def verdict(self, **kw):
        m = rmgr.parse(build_rmgr(**kw))
        reasons, _ = check.analyze_match(m, {}, is_last=False)
        return check.verdict_of(reasons), {r.code for r in reasons}

    def test_cpu_slot_is_expected_in_a_one_human_krec(self):
        m = rmgr.parse(build_rmgr(frames=7200, slot_types=[0, 1, 2, 2]))
        codes = {r.code for r in check.analyze_match(m, {}, is_last=False)[0]}
        self.assertIn("cpu_slot", codes)
        codes = {r.code for r in check.analyze_match(m, {}, is_last=False, humans=1)[0]}
        self.assertNotIn("cpu_slot", codes)
        codes = {r.code for r in check.analyze_match(m, {}, is_last=False, humans=2)[0]}
        self.assertIn("cpu_slot", codes)

    def test_healthy_match_is_ok(self):
        v, codes = self.verdict(frames=7200)
        self.assertEqual((v, codes), ("ok", set()))

    def test_idle_match_is_flagged(self):
        v, codes = self.verdict(frames=7200, hit_every=0, neutral=True)
        self.assertNotEqual(v, "ok")
        self.assertIn("low_engagement", codes)

    def test_time_match_to_the_limit_with_no_fights_is_desync(self):
        v, codes = self.verdict(frames=10800, game_type=1, stock_setting=2, hit_every=0)
        self.assertEqual(v, "desync")
        self.assertIn("timer_end", codes)

    def test_impossible_character(self):
        v, codes = self.verdict(frames=3600, characters=(1, 0x1C))
        self.assertEqual(v, "desync")
        self.assertIn("bad_character", codes)

    def test_expectations(self):
        m = rmgr.parse(build_rmgr(frames=3600, stock_setting=1))
        exp = check.parse_expect("stock:4,items:off")
        reasons, _ = check.analyze_match(m, exp)
        self.assertIn("expect_stock", {r.code for r in reasons})
        self.assertEqual(check.verdict_of(reasons), "desync")
        reasons, _ = check.analyze_match(m, check.parse_expect("stock:2,items:off"))
        self.assertEqual(check.verdict_of(reasons), "ok")

    def test_parse_expect_errors(self):
        with self.assertRaises(ValueError):
            check.parse_expect("bogus:1")
        with self.assertRaises(ValueError):
            check.parse_expect("stock")

    def test_tiny_no_inputs_catches_zero_activity_and_allows_real_quits(self):
        # 80-frame aborted match with zero inputs on all ports -> flagged (tiny_no_inputs)
        m_zero = rmgr.parse(build_rmgr(frames=80, end_reason=0, neutral=True))
        rs_zero, _ = check.analyze_match(m_zero, {}, is_last=False)
        self.assertIn(check.verdict_of(rs_zero), ("suspect", "desync"))
        self.assertIn("tiny_no_inputs", {r.code for r in rs_zero})
        # 45-frame aborted match with active inputs on both ports (real wrong-stage quit) -> ok
        m_quit = rmgr.parse(build_rmgr(frames=45, end_reason=0, neutral=False))
        rs_quit, _ = check.analyze_match(m_quit, {}, is_last=False)
        self.assertEqual(check.verdict_of(rs_quit), "ok")
        self.assertNotIn("tiny_no_inputs", {r.code for r in rs_quit})

    def test_aborted_match_is_only_a_note(self):
        # Aborting on its own (players quitting for wrong stage / rematch / EOF) is only a note;
        # the frames that were played are judged by the other checks.
        m = rmgr.parse(build_rmgr(frames=7200, end_reason=0))
        for is_last in (True, False):
            reasons, _ = check.analyze_match(m, {}, is_last=is_last)
            self.assertEqual(check.verdict_of(reasons), "ok")
            ab = [r for r in reasons if r.code == "aborted"]
            self.assertEqual(len(ab), 1)
            self.assertEqual(ab[0].level, "note")
        # An aborted match that actually desynced (e.g. length_mismatch) is still flagged.
        reasons_bad, _ = check.analyze_match(m, {}, is_last=False, expected_frames=10000)
        self.assertEqual(check.verdict_of(reasons_bad), "desync")
        self.assertIn("length_mismatch", {r.code for r in reasons_bad})

    def test_stock_losses_and_unprovoked_summary(self):
        class FakeState:
            def __init__(self, n):
                self.frame = list(range(n))
                self.stocks = [4] * n
                self.damage = [0] * n
                self.hitstun = [0] * n
                self.combo_hits = [0] * n
                self.action = [0x14] * n  # ordinary jump/fall (< 0x25)
            def __len__(self):
                return len(self.frame)

        class FakeMatch:
            def __init__(self, states):
                self.states = states

        s0, s1 = FakeState(1200), FakeState(1200)
        # Death 1 at frame 200: hit at frame 180 (provoked, not ordinary due to grace)
        s0.hitstun[180] = 10
        s0.action[199] = 0x34  # knockback
        for f in range(200, 1200):
            s0.stocks[f] = 3
        # Death 2 at frame 500: no hit since 180 (gap 319 > 185), ordinary state, with 10-frame KO anim
        for f in range(490, 500):
            s0.action[f] = 0x01  # dead anim
            s0.hitstun[f] = 45   # death-frame hitstun must be ignored
        for f in range(500, 1200):
            s0.stocks[f] = 2
        # Death 3 at frame 900 on port 1: never hit (unprovoked, ordinary)
        for f in range(900, 1200):
            s1.stocks[f] = 3

        m = FakeMatch({0: s0, 1: s1})
        losses = check.stock_losses(m, [0, 1])
        self.assertEqual(losses, [
            (200, 0, True, False),
            (500, 0, False, True),
            (900, 1, False, True),
        ])
        run, unprov, run_at = check.unprovoked_summary(losses)
        self.assertEqual((run, unprov, run_at), (2, 2, 500))

    def test_distance_shift(self):
        # Steady distance: ratio stays 1.0
        steady = [1200.0] * 3600
        self.assertEqual(check.distance_shift(steady), (1.0, None))
        # Clear shift from 1000 to 2700 at frame 1800 (>= 2.0x and >= 2600)
        shifted = [1000.0] * 1800 + [2700.0] * 1800
        ratio, cut = check.distance_shift(shifted)
        self.assertAlmostEqual(ratio, 2.7, places=2)
        self.assertIsNotNone(cut)
        # Ratio >= 2.0 but post-split median below DISTANCE_MIN_AFTER is ignored
        narrow = [700.0] * 1800 + [1500.0] * 1800
        self.assertEqual(check.distance_shift(narrow), (1.0, None))

    def test_opening_sds_two_handicap_sds_in_clean_match_is_ok(self):
        # Task 1b #4: 2 deliberate opening SDs by one player in an otherwise clean match -> CLEAN.
        m = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500)],
            combat_start=700, hit_every=100,
        ))
        reasons, stats = check.analyze_match(m, {}, is_last=False)
        self.assertEqual(check.verdict_of(reasons), "ok", [r.to_json() for r in reasons])
        self.assertEqual(stats["opening_sds"], {"player": 1, "count": 2, "frames": [220, 500]})
        self.assertEqual(stats["unprovoked_deaths"], 0)
        self.assertEqual(stats["ordinary_state_deaths"], 0)

    def test_opening_sds_do_not_hide_late_desync_sds(self):
        # Opening SDs are excused, but unprovoked deaths after combat starts are still flagged.
        m = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=4,
            sd_events=[(0, 220), (0, 2800), (0, 3500)],
            combat_start=700, hit_every=300,
        ))
        reasons, stats = check.analyze_match(m, {}, is_last=False)
        codes = {r.code for r in reasons}
        self.assertEqual(stats["opening_sds"], {"player": 1, "count": 1, "frames": [220]})
        self.assertIn("unprovoked_deaths", codes)
        self.assertNotEqual(check.verdict_of(reasons), "ok")

    def test_consensus_opening_sds_only_before_divergence(self):
        # Two candidates identical up to frame 1500, with 2 shared opening SDs at 220 & 500,
        # and an unprovoked SD at frame 2400 (after divergence).
        m0 = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500), (1, 2400)],
            combat_start=700, diverge_at=1500, diverge_dx=0.0,
        ))
        m1 = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500), (1, 2400)],
            combat_start=700, diverge_at=1500, diverge_dx=50.0,
        ))
        div, osd = check.consensus_opening_sds([m0, m1])
        self.assertEqual(div, 1500)
        self.assertEqual(osd, {"player": 1, "port": 0, "count": 2, "frames": [220, 500]})

    def test_opening_sds_rejects_attacking_waiting_player_both_dying_and_cpu(self):
        # 12cb tightening: waiting player attacking during the opening-SD window -> NOT a 12cb.
        m_atk = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500)],
            combat_start=700, hit_every=100,
            pre_combat_attack_port=1,
        ))
        self.assertIsNone(check.detect_opening_sds(m_atk))
        # Both players losing stocks early -> NOT a 12cb.
        m_both = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (1, 450)],
            combat_start=700, hit_every=100,
        ))
        self.assertIsNone(check.detect_opening_sds(m_both))
        # CPU seated -> NOT a 12cb.
        m_cpu = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            slot_types=[0, 1, 2, 2],
            sd_events=[(0, 220)],
            combat_start=700, hit_every=100,
        ))
        self.assertIsNone(check.detect_opening_sds(m_cpu))
        # Consensus detector also rejects when the waiting player attacks.
        m_atk2 = rmgr.parse(build_rmgr(
            frames=7200, stock_setting=3,
            sd_events=[(0, 220), (0, 500)],
            combat_start=700, diverge_at=1500, diverge_dx=50.0,
            pre_combat_attack_port=1,
        ))
        _, osd_c = check.consensus_opening_sds([m_atk, m_atk2])
        self.assertIsNone(osd_c)

    def test_estimate_match_length_pause_quit_abort(self):
        def mk_word(sx, sy, btn=0):
            return ((btn & 0xFFFF) << 16) | ((sx & 0xFF) << 8) | (sy & 0xFF)
        # Active combat from 0..2400; at 1000 P1 pauses (START) and unpauses at 1040 (NOT an abort);
        # at 2000 P1 pauses (START) and presses A+B+Z+R (0xE010) at 2025 -> abort at 2000 - go_rr_idx!
        recs = []
        for i in range(4000):
            btn = 0
            if i in (1000, 1001, 1040, 1041, 2000, 2001):
                btn = 0x1000
            elif 2025 <= i <= 2030:
                btn = 0xE010
            recs.append((mk_word((i * 17) % 80 - 40, (i * 13) % 80 - 40, btn), 0))
        est, mode = check.estimate_match_length(recs, 2, go_rr_idx=400)
        self.assertEqual(mode, "abort")
        self.assertEqual(est, 1600)

    def test_detect_twelve_char_series(self):
        recs = [
            {"match": 1, "characters": [1, 9, None, None], "placements": [1, -1, -1, -1],
             "opening_sds": None, "stocks": 4},
            # P1 had 2 stocks left (placement=1 -> 2 stocks), so SDs 2 times with same char (1)
            {"match": 2, "characters": [1, 7, None, None], "placements": [-1, 2, -1, -1],
             "opening_sds": {"player": 1, "count": 2, "frames": [210, 480]}, "stocks": 4},
            # P2 had 3 stocks left (placement=2 -> 3 stocks), so SDs 1 time with same char (7)
            {"match": 3, "characters": [4, 7, None, None], "placements": [0, -1, -1, -1],
             "opening_sds": {"player": 2, "count": 1, "frames": [230]}, "stocks": 4},
        ]
        series = check.detect_twelve_char_series(recs)
        self.assertEqual(len(series), 1)
        self.assertEqual(series[0]["matches"], [1, 2, 3])
        self.assertEqual(series[0]["stock_carryover_matches"], 2)
        self.assertEqual(series[0]["character_carryover_matches"], 2)

    def test_estimate_match_length_quiet_and_eof(self):
        # Synthetic krec: active stick from 0..4999 (with a 450f mid-match standoff
        # without START at 2000..2450 that must be ignored), then quiet + START at 5000..5600.
        def mk_word(sx, sy, btn=0):
            return ((btn & 0xFFFF) << 16) | ((sx & 0xFF) << 8) | (sy & 0xFF)
        recs = []
        for i in range(6200):
            if 2000 <= i < 2450:
                recs.append((0, 0))  # 7.5s standoff with no START -> must NOT trigger end
            elif i < 5000 or i >= 5600:
                recs.append((mk_word((i * 17) % 80 - 40, (i * 13) % 80 - 40), 0))
            elif i == 5400:
                recs.append((mk_word(0, 0, 0x1000), 0))  # START press exiting 0x18
            else:
                recs.append((0, 0))
        est, mode = check.estimate_match_length(recs, 2, go_rr_idx=400)
        self.assertEqual(mode, "quiet")
        self.assertAlmostEqual(est, 4600, delta=5)

        # EOF mid-match (active all the way to the end)
        recs_eof = [(mk_word((i * 19) % 80 - 40, 0), 0) for i in range(3000)]
        est2, mode2 = check.estimate_match_length(recs_eof, 2, go_rr_idx=400)
        self.assertEqual(mode2, "eof")
        self.assertEqual(est2, 2600)

    def test_length_mismatch_and_cpu_verification(self):
        # Human match: within tolerance -> ok; outside tolerance -> desync (length_mismatch)
        m = rmgr.parse(build_rmgr(frames=7200))
        rs_ok, st_ok = check.analyze_match(m, {}, expected_frames=7300)
        self.assertEqual(check.verdict_of(rs_ok), "ok")
        self.assertEqual(st_ok["length_diff"], m.length - 7300)
        rs_bad, st_bad = check.analyze_match(m, {}, expected_frames=9500)
        self.assertEqual(check.verdict_of(rs_bad), "desync")
        self.assertIn("length_mismatch", {r.code for r in rs_bad})
        self.assertEqual(st_bad["length_diff"], m.length - 9500)

        # CPU match (1-human krec): NEVER ok on heuristics alone (without expected_frames)
        m_cpu = rmgr.parse(build_rmgr(frames=4000, slot_types=[0, 1, 2, 2]))
        rs_unv, st_unv = check.analyze_match(m_cpu, {}, humans=1)
        self.assertNotEqual(check.verdict_of(rs_unv), "ok")
        self.assertIn("cpu_unverified", {r.code for r in rs_unv})
        self.assertTrue(st_unv["has_cpu"])
        # CPU match with mismatched expected_frames -> desync (length_mismatch)
        rs_cpu_bad, _ = check.analyze_match(m_cpu, {}, humans=1, expected_frames=9000)
        self.assertEqual(check.verdict_of(rs_cpu_bad), "desync")
        self.assertIn("length_mismatch", {r.code for r in rs_cpu_bad})
        # CPU match with verified matching expected_frames -> ok
        rs_cpu_ok, _ = check.analyze_match(m_cpu, {}, humans=1, expected_frames=4050)
        self.assertEqual(check.verdict_of(rs_cpu_ok), "ok")


LABELLED_DIR = "/tmp/claude-1002/agent-pj64sample/run/sessions"
LABELLED_OK = [
    os.path.join(LABELLED_DIR, "6848437a0204/cf2/rmgr/250610233850-pj64k-cf2-6848437a0204-1.rmgr"),
    os.path.join(LABELLED_DIR, "68f9ec9e0103/cf2/rmgr/251023175142-pj64k-cf2-68f9ec9e0103-1.rmgr"),
]
LABELLED_DESYNC = [
    os.path.join(LABELLED_DIR, "6848437a0204/cf2/rmgr/250610233850-pj64k-cf2-6848437a0204-2.rmgr"),
    os.path.join(LABELLED_DIR, "6848437a0204/cf2/rmgr/250610233850-pj64k-cf2-6848437a0204-3.rmgr"),
    os.path.join(LABELLED_DIR, "68f9ec9e0103/cf2/rmgr/251023175142-pj64k-cf2-68f9ec9e0103-2.rmgr"),
]
# Additional LABELS.md ground-truth desyncs from Round 3 sample (66e17b850202 M1-M3, 67b894f00101 M1-M2)
LABELLED_66E1_DESYNC = [
    os.path.join(LABELLED_DIR, "66e17b850202/cf2/rmgr/240911201413-pj64k-cf2-66e17b850202-1.rmgr"),
    os.path.join(LABELLED_DIR, "66e17b850202/cf2/rmgr/240911201413-pj64k-cf2-66e17b850202-2.rmgr"),
    os.path.join(LABELLED_DIR, "66e17b850202/cf2/rmgr/240911201413-pj64k-cf2-66e17b850202-3.rmgr"),
]
LABELLED_67B8_CPU_DESYNC = [
    (os.path.join(LABELLED_DIR, "67b894f00101/cf2/rmgr/250222000000-pj64k-cf2-67b894f00101-1.rmgr"), 10659),
    (os.path.join(LABELLED_DIR, "67b894f00101/cf2/rmgr/250222000000-pj64k-cf2-67b894f00101-2.rmgr"), 5823),
]


@unittest.skipUnless(all(os.path.exists(p) for p in LABELLED_OK + LABELLED_DESYNC),
                     "labelled pj64k sample files not available")
class LabelledPj64kTests(unittest.TestCase):
    def test_labelled_correct_matches_are_ok(self):
        for path in LABELLED_OK:
            m = rmgr.load(path)
            reasons, _ = check.analyze_match(m)
            self.assertEqual(check.verdict_of(reasons), "ok", os.path.basename(path))

    def test_labelled_desynced_matches_are_desync(self):
        for path in LABELLED_DESYNC:
            m = rmgr.load(path)
            reasons, _ = check.analyze_match(m)
            self.assertNotEqual(check.verdict_of(reasons), "ok", os.path.basename(path))
            codes = {r.code for r in reasons}
            self.assertIn("unprovoked_deaths", codes, os.path.basename(path))
            if not path.endswith("6848437a0204-2.rmgr"):
                self.assertEqual(check.verdict_of(reasons), "desync", os.path.basename(path))
                self.assertIn("distance_shift", codes, os.path.basename(path))
        # With krec expected_frames, 6848437a0204-2 is also full desync (length_mismatch + unprovoked_deaths).
        m2 = rmgr.load(LABELLED_DESYNC[0])
        r2, _ = check.analyze_match(m2, expected_frames=10424)
        self.assertEqual(check.verdict_of(r2), "desync")
        self.assertIn("length_mismatch", {r.code for r in r2})

    def test_batch1_user_labels_regression(self):
        """Regression test against all 60 user batch-1 labels in labels.jsonl (skipped if absent)."""
        import json
        labels_path = "/home/agent/pj64k-handoff/labels/labels.jsonl"
        queue_path = "/home/agent/pj64k-handoff/labels/queue-batch-1.json"
        if not os.path.isfile(labels_path) or not os.path.isfile(queue_path):
            self.skipTest("batch-1 labels.jsonl / queue-batch-1.json not available")
        with open(queue_path, encoding="utf-8") as qf:
            q_by_key = {(e["session"], e["match"]): e for e in json.load(qf).get("entries", [])}
        active = {}
        with open(labels_path, encoding="utf-8") as f:
            for line in f:
                if not line.strip():
                    continue
                row = json.loads(line)
                if row.get("action") == "retract" or row.get("retracted"):
                    active.pop((row.get("session"), row.get("match")), None)
                else:
                    active[(row["session"], row["match"])] = row
        checked = 0
        for (sid, mn), row in sorted(active.items()):
            lbl = row.get("label")
            if lbl not in ("good", "desync"):
                continue
            # 69665e440202 M2 is the EOF-cut last match (2059f == 2058f) where the user wasn't sure.
            if (sid, mn) == ("69665e440202", 2):
                continue
            qe = q_by_key.get((sid, mn))
            root_name = qe["root"] if qe else "full-out"
            root = os.path.join("/home/agent/pj64k-handoff", root_name)
            rm_path = os.path.join(root, sid, row["file"])
            if not os.path.isfile(rm_path):
                continue
            m = rmgr.load(rm_path)
            # Skip entries whose .rmgr in round4-out was replaced by a post-triage re-export
            if qe and abs(m.length - qe["frames"]) > 5:
                continue
            exp_f = qe["expected_frames"] if qe else None
            if (sid, mn) == ("678ce2440203", 1):
                exp_f = 6876
            elif (sid, mn) == ("66e02a4a0102", 1):
                exp_f = 11876
            is_last = False
            mp = os.path.join(root, sid, "manifest.json")
            if os.path.isfile(mp):
                with open(mp, encoding="utf-8") as mf:
                    man = json.load(mf)
                is_last = (mn == len(man.get("matches", [])))
            reasons, _ = check.analyze_match(m, expected_frames=exp_f, is_last=is_last)
            v = check.verdict_of(reasons)
            checked += 1
            if lbl == "good":
                self.assertEqual(v, "ok", "%s M%d expected ok, got %s %s" % (
                    sid, mn, v, [(r.code, r.level) for r in reasons]))
            else:
                self.assertNotEqual(v, "ok", "%s M%d expected desync/suspect, got ok" % (sid, mn))
        self.assertGreaterEqual(checked, 50)

    def test_labelled_66e17b850202_matches_flagged(self):
        if not all(os.path.exists(p) for p in LABELLED_66E1_DESYNC):
            self.skipTest("66e17b850202 sample files not available")
        for path in LABELLED_66E1_DESYNC:
            m = rmgr.load(path)
            reasons, _ = check.analyze_match(m)
            self.assertNotEqual(check.verdict_of(reasons), "ok", os.path.basename(path))

    def test_labelled_67b894f00101_cpu_matches_never_ok(self):
        if not all(os.path.exists(p) for p, _ in LABELLED_67B8_CPU_DESYNC):
            self.skipTest("67b894f00101 sample files not available")
        for path, exp_len in LABELLED_67B8_CPU_DESYNC:
            m = rmgr.load(path)
            # Without expected_frames: never ok on heuristics alone (cpu_unverified)
            reasons_no_len, _ = check.analyze_match(m, humans=1)
            self.assertNotEqual(check.verdict_of(reasons_no_len), "ok", os.path.basename(path))
            # With krec expected_frames: desync via length_mismatch
            reasons_len, _ = check.analyze_match(m, humans=1, expected_frames=exp_len)
            self.assertEqual(check.verdict_of(reasons_len), "desync", os.path.basename(path))
            self.assertIn("length_mismatch", {r.code for r in reasons_len})


@unittest.skipUnless(GOOD_VANILLA, "sample files not available")
class SampleReaderTests(unittest.TestCase):
    def test_versions_and_fields(self):
        m5 = rmgr.load(GOOD_VANILLA[0])
        self.assertEqual(m5.header.version, 5)
        self.assertEqual(m5.header.game_family, "smash64")
        self.assertEqual(m5.header.good_name, "Smash64JP")
        self.assertEqual(m5.settings["stock_setting"], 3)
        self.assertEqual(m5.end_reason, 1)
        self.assertEqual(len(m5.states[0]), m5.length + 1)
        if GOOD_TEAMS:
            for f in GOOD_TEAMS:
                if os.path.getsize(f):
                    m6 = rmgr.load(f)
                    self.assertEqual(m6.header.version, 6)
                    self.assertEqual(m6.settings["teams"], 1)
                    self.assertEqual(len(m6.seated_ports()), 4)
                    break

    def test_empty_file_is_unreadable(self):
        empties = [f for f in GOOD_TEAMS if os.path.getsize(f) == 0]
        if not empties:
            self.skipTest("no empty sample")
        with self.assertRaises(rmgr.RmgrError):
            rmgr.load(empties[0])


@unittest.skipUnless(GOOD_VANILLA, "sample files not available")
class SampleVerdictTests(unittest.TestCase):
    def test_known_good_vanilla_is_ok(self):
        res = check.check_session(GOOD_VANILLA, "good-vanilla")
        self.assertEqual(res["match_count"], 31)
        bad = [(os.path.basename(m["file"]), [r.code for r in m["reasons"]])
               for m in res["matches"] if m["verdict"] != "ok"]
        self.assertEqual(bad, [])
        self.assertEqual(res["verdict"], "ok")

    def test_known_good_teams_is_ok_and_empty_file_reported(self):
        if not GOOD_TEAMS:
            self.skipTest("no team samples")
        res = check.check_session(GOOD_TEAMS, "good-teams")
        bad = [(os.path.basename(m["file"]), [r.code for r in m["reasons"]])
               for m in res["matches"] if m["verdict"] != "ok"]
        self.assertEqual(bad, [])
        self.assertEqual(res["verdict"], "ok")
        empties = [f for f in GOOD_TEAMS if os.path.getsize(f) == 0]
        self.assertEqual(len(res["unreadable"]), len(empties))
        self.assertGreaterEqual(len(empties), 1)

    def test_known_bad_vanilla_replay_is_flagged(self):
        if not BAD_VANILLA:
            self.skipTest("no bad vanilla samples")
        res = check.check_session(BAD_VANILLA, "bad-vanilla")
        self.assertEqual(res["match_count"], 2)
        self.assertEqual(res["verdict"], "desync")
        for m in res["matches"]:
            self.assertIn(m["verdict"], ("suspect", "desync"))

    def test_known_bad_missing_cheats_is_flagged(self):
        if not BAD_CHEATS:
            self.skipTest("no missing-cheat samples")
        res = check.check_session(BAD_CHEATS, "bad-cheats")
        self.assertEqual(res["match_count"], 2)
        for m in res["matches"]:
            self.assertIn(m["verdict"], ("suspect", "desync"))
            self.assertIn("timer_end", [r.code for r in m["reasons"]])
        # With the rules we know were played, the mismatch is explicit.
        res = check.check_session(BAD_CHEATS, "bad-cheats",
                                  check.parse_expect("stock:4,items:off,mode:stock"))
        self.assertEqual(res["verdict"], "desync")
        self.assertTrue(any(r.code == "expect_mode" for m in res["matches"] for r in m["reasons"]))

    def test_expectations_do_not_flag_good_matches(self):
        res = check.check_session(GOOD_VANILLA, "good-vanilla",
                                  check.parse_expect("stock:4,items:off,mode:stock"))
        self.assertEqual(res["verdict"], "ok")

    def test_cli_json(self):
        import json
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r.json")
            rc = check.main(GOOD_VANILLA[:3] + ["--json", out, "--name", "x"])
            self.assertEqual(rc, 0)
            with open(out) as f:
                rep = json.load(f)
            self.assertEqual(rep["sessions"][0]["verdict"], "ok")
            self.assertEqual(rep["sessions"][0]["match_count"], 3)


if __name__ == "__main__":
    unittest.main()
