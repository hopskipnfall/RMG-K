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

    def test_aborted_last_match_is_only_a_note(self):
        m = rmgr.parse(build_rmgr(frames=7200, end_reason=0))
        reasons, _ = check.analyze_match(m, {}, is_last=True)
        self.assertEqual(check.verdict_of(reasons), "ok")
        reasons, _ = check.analyze_match(m, {}, is_last=False)
        self.assertEqual(check.verdict_of(reasons), "suspect")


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
