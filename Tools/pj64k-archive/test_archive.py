#!/usr/bin/env python3
"""Tests for archive.py using stand-ins for convert.py and the RMG-K exporter.

The real converter and the headless Linux exporter are separate changes, so
these tests only exercise archive.py's own logic (command templates, output
layout, resuming, choosing a counter factor, reports) against stubs that
follow the documented interfaces:
    convert:  <python> convert.py SRC --cf N --out DIR  -> DIR/<name>.krec(.json)
    export:   <rmg> --export-krec K --export-rom R --export-rmgr-output O.rmgr
              -> O-1.rmgr, O-2.rmgr, ...
Run: python3 -I test_archive.py
"""

import contextlib
import io
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import archive  # noqa: E402

STUB_CONVERT = '''
import argparse, os, sys
ap = argparse.ArgumentParser()
ap.add_argument("src"); ap.add_argument("--cf", type=int); ap.add_argument("--out"); ap.add_argument("--cheats", default="file")
a = ap.parse_args()
name = os.path.splitext(os.path.basename(a.src))[0]
if "brokenconv" in name:
    sys.exit(3)
with open(os.path.join(a.out, name + ".krec"), "w") as f:
    f.write("cf=%d\\n" % a.cf)
with open(os.path.join(a.out, name + ".krec.json"), "w") as f:
    f.write("{}")
with open(os.environ["STUB_COUNTER"], "a") as f:
    f.write("convert %s %d\\n" % (name, a.cf))
'''

# The stub exporter's behaviour comes from the session name:
#   sync2   -> cf 2 healthy, cf 1 desynced (time matches, no fights)
#   both    -> both healthy
#   neither -> both desynced
#   noexp   -> export fails
STUB_EXPORT = '''
import os, sys
sys.path.insert(0, os.environ["TOOLS_DIR"])
from testutil import build_rmgr
krec, rom, out = sys.argv[1], sys.argv[2], sys.argv[3]
cf = int(open(krec).read().split("=")[1])
name = os.path.basename(krec)[:-5]
with open(os.environ["STUB_COUNTER"], "a") as f:
    f.write("export %s %d\\n" % (name, cf))
if "noexp" in name:
    sys.exit(1)
if "nomatch" in name:
    print("Replay export finished: " + out)
    sys.exit(0)
healthy = "both" in name or ("sync2" in name and cf == 2)
base = out[:-5]
for i in (1, 2):
    if healthy:
        data = build_rmgr(frames=5400 + i * 100)
    else:
        data = build_rmgr(frames=10800, game_type=1, stock_setting=2, hit_every=0)
    with open("%s-%d.rmgr" % (base, i), "wb") as f:
        f.write(data)
'''


class ArchiveTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = self.tmp.name
        self.src = os.path.join(t, "src")
        os.makedirs(self.src)
        for n in ("sync2", "both", "neither", "noexp", "brokenconv", "nomatch"):
            with open(os.path.join(self.src, n + ".krec"), "wb") as f:
                f.write(b"KRC1")
        self.convert = os.path.join(t, "convert_stub.py")
        self.export = os.path.join(t, "export_stub.py")
        with open(self.convert, "w") as f:
            f.write(STUB_CONVERT)
        with open(self.export, "w") as f:
            f.write(STUB_EXPORT)
        self.counter = os.path.join(t, "calls.txt")
        open(self.counter, "w").close()
        os.environ["STUB_COUNTER"] = self.counter
        os.environ["TOOLS_DIR"] = HERE
        self.out = os.path.join(t, "out")

    def tearDown(self):
        self.tmp.cleanup()

    def run_archive(self, *extra):
        argv = [self.src, "--out", self.out, "--rom", "rom.z64", "--convert", self.convert,
                "--export-cmd", "{python} " + self.export + " {krec} {rom} {out_rmgr}"]
        argv = [a.replace("{python}", sys.executable) for a in argv]
        with contextlib.redirect_stdout(io.StringIO()):
            return archive.main(argv + list(extra))

    def calls(self):
        with open(self.counter) as f:
            return f.read().splitlines()

    def report(self, name):
        with open(os.path.join(self.out, "sessions", name, "report.json")) as f:
            return json.load(f)

    def test_choosing_and_reports(self):
        self.assertEqual(self.run_archive(), 0)
        s = self.report("sync2")
        self.assertEqual((s["status"], s["chosen_cf"]), ("in_sync", 2))
        self.assertFalse(s["needs_human"])
        b = self.report("both")
        self.assertEqual((b["status"], b["chosen_cf"]), ("both_ok", None))
        self.assertTrue(b["needs_human"])
        self.assertTrue(any("first match" in c["why"] for c in b["spot_checks"]))
        n = self.report("neither")
        self.assertEqual((n["status"], n["chosen_cf"]), ("neither_ok", None))
        self.assertTrue(any(c["match"] == 1 and c["frame"] is not None for c in n["spot_checks"]))
        self.assertEqual(self.report("noexp")["status"], "failed")
        self.assertEqual(self.report("brokenconv")["status"], "failed")
        # outputs stay under --out and the index lists everything
        with open(os.path.join(self.out, "index.json")) as f:
            self.assertEqual(len(json.load(f)), 6)
        with open(os.path.join(self.out, "REPORT.md")) as f:
            md = f.read()
        self.assertIn("sync2", md)
        self.assertIn("To spot-check", md)
        self.assertTrue(os.path.exists(os.path.join(self.out, "sessions", "sync2", "cf2", "check.json")))
        self.assertTrue(os.path.exists(os.path.join(self.out, "sessions", "sync2", "cf2", "rmgr", "sync2-1.rmgr")))

    def test_resume_skips_finished_steps_and_retries_failures(self):
        self.run_archive()
        first = self.calls()
        self.assertEqual(first.count("convert sync2 1"), 1)
        self.run_archive()
        second = self.calls()[len(first):]
        # finished sessions: nothing re-run; failed ones are retried
        self.assertFalse([c for c in second if " sync2 " in c or " both " in c or " neither " in c])
        self.assertTrue([c for c in second if "noexp" in c])
        self.run_archive("--force")
        third = self.calls()[len(first) + len(second):]
        self.assertTrue([c for c in third if c == "export sync2 2"])

    def test_expect_flag_reaches_the_checker(self):
        self.run_archive("--expect", "stock:2,items:off")  # healthy stub: stock 4 -> mismatch
        self.assertEqual(self.report("sync2")["status"], "neither_ok")

    def test_choose_unit(self):
        def r(cf, verdict, score, status="ok"):
            return {"cf": cf, "cheats": "file", "label": "cf%d" % cf, "status": status, "verdict": verdict, "score": score}
        self.assertEqual(archive.choose([r(1, "desync", 9), r(2, "ok", 0)])[:2], ("in_sync", "cf2"))
        self.assertEqual(archive.choose([r(1, "ok", 0), r(2, "ok", 1)])[:3], ("both_ok", None, "cf1"))
        self.assertEqual(archive.choose([r(1, "suspect", 1), r(2, "desync", 9)])[:3],
                         ("neither_ok", None, "cf1"))
        self.assertEqual(archive.choose([r(1, "ok", 0), r(2, None, 0, "export_failed")])[0],
                         "single_ok_partial")
        self.assertEqual(archive.choose([r(1, None, 0, "export_failed")])[0], "failed")

    def test_export_with_no_matches(self):
        self.run_archive()
        rep = self.report("nomatch")
        self.assertEqual((rep["status"], rep["chosen"]), ("no_matches", None))
        self.assertEqual(archive.choose([{"cf": 2, "cheats": "file", "label": "cf2", "status": "no_matches"},
                                         {"cf": 1, "cheats": "file", "label": "cf1", "status": "export_failed"}])[0],
                         "no_matches")

    def test_good_dir(self):
        good = os.path.join(self.tmp.name, "good")
        self.run_archive("--good-dir", good)
        files = sorted(os.listdir(good))
        self.assertIn("sync2.json", files)
        self.assertTrue([f for f in files if f.endswith(".rmgr")])
        self.assertNotIn("neither.json", files)
        with open(os.path.join(good, "sync2.json")) as f:
            m = json.load(f)
        self.assertEqual((m["cf"], m["cheats_mode"], m["checker"]["verdict"]), (2, "file", "ok"))

    def test_candidates(self):
        self.assertEqual(archive.parse_candidates("2,1,2:settei,1:none"),
                         [(2, "file"), (1, "file"), (2, "settei"), (1, "none")])
        self.assertEqual(archive.candidate_label(2, "file"), "cf2")
        self.assertEqual(archive.candidate_label(2, "settei"), "cf2-settei")
        with self.assertRaises(ValueError):
            archive.parse_candidates("2:bogus")

    def test_first_ok_stops_early(self):
        self.run_archive("--candidates", "1,2,2:settei", "--first-ok")
        rep = self.report("sync2")
        self.assertEqual(rep["tried"], ["cf1", "cf2"])
        self.assertEqual((rep["status"], rep["chosen"], rep["chosen_cheats"]), ("in_sync", "cf2", "file"))
        self.assertFalse([c for c in self.calls() if c.startswith("convert sync2 2") and "settei" in c])


if __name__ == "__main__":
    unittest.main()
