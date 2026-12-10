#!/usr/bin/env python3
"""Tests for convert.py. Run: python3 -I -m unittest test_convert (from this directory).

The sample tests need the four Project64k krecs and are skipped without them.
"""
import hashlib
import json
import os
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import convert as C  # noqa: E402

SAMPLE_DIR = os.environ.get(
    "PJ64K_SAMPLES",
    "/home/agent/rmgr-replays/replays/nue replays/krecs/japanese project 64")
SAMPLES = {"68dd11e90102.krec": 49495, "68dd2ae40303.krec": 15720,
           "68e23abb0103.krec": 236563, "68eb42a20102.krec": 34787}
HAVE_SAMPLES = all(os.path.exists(os.path.join(SAMPLE_DIR, n)) for n in SAMPLES)

GAME = "Nintendo All-Star! Dairantou Smash Brothers (J)"
GOLDEN_CHEATS = bytes.fromhex(
    "524d474b434854310200000007000000636865617420300000000000000000000000000002000000"
    "f8280a81f00f0000000000000000000000f7280a80ff00000000000000000000000007000000"
    "636865617420310000000000000000000000000002000000e66221818bfa0000000000000000"
    "000000cdab0080feffffff000000000000000000")
GOLDEN_EMPTY = bytes.fromhex("524d474b4348543100000000")
GOLDEN_ROM = bytes.fromhex("524d474b524f4d31020000000200000000090000")


def make_pj64k(records, players=2, local=1, stamp=1759350000, game=GAME, app="Project64k 0.13"):
    """records: list of (type, payload). Returns a Project64k krec."""
    body = b"".join(bytes([t]) + struct.pack("<H", len(p)) + p for t, p in records) + b"\x05\x00\x00"
    head = bytearray(0x200)
    head[0:4] = b"KRC1"
    struct.pack_into("<IHH", head, 4, stamp, local, players)
    head[0x0C:0x0C + len(game)] = game.encode()
    head[0x8C:0x8C + len(app)] = app.encode()
    return bytes(head) + struct.pack("<I", len(body)) + zlib.compress(body)


def block(buttons=b"\0\0\0\0"):
    b = bytearray(24)
    b[12:16] = buttons
    return bytes(b)


def sync_block(cheat, index, address, value):
    b = bytearray(24)
    b[1] = 0x04
    struct.pack_into("<IIII", b, 4, cheat, index, address, value)
    return bytes(b)


def inp(*blocks):
    return (0x01, b"".join(blocks))


def read(path):
    with open(path, "rb") as f:
        return f.read()


def split_krec(krec):
    """Returns (header, [(type, payload)]) of an RMG-K krec."""
    header, i, recs = krec[:400], 400, []
    while i < len(krec):
        t = krec[i]
        if t in (0x18, 0x19):
            n = struct.unpack_from("<I", krec, i + 1)[0]
            recs.append((t, krec[i + 5:i + 5 + n]))
            i += 5 + n
        elif t == 0x12:
            n = struct.unpack_from("<H", krec, i + 1)[0]
            recs.append((t, krec[i + 3:i + 3 + n]))
            i += 3 + n
        elif t == 0x08:
            j = krec.index(b"\0", i + 1)
            k = krec.index(b"\0", j + 1)
            recs.append((t, krec[i + 1:k]))
            i = k + 1
        elif t == 0x14:
            j = krec.index(b"\0", i + 1)
            recs.append((t, krec[i + 1:j + 5]))
            i = j + 5
        else:
            raise AssertionError(f"unknown record {t:#x} at {i}")
    return header, recs


class SerializerTests(unittest.TestCase):
    """Golden bytes come from compiling the C++ serializers
    (Cheats.cpp, RomSettings.cpp) on the same inputs."""

    def test_cheats_match_cpp(self):
        cheats = [("cheat 0", [(0x810A28F8, 0x0FF0), (0x800A28F7, 0x00FF)]),
                  ("cheat 1", [(0x812162E6, 0xFA8B), (0x8000ABCD, 0xFFFFFFFE)])]
        self.assertEqual(C.serialize_netplay_cheats(cheats), GOLDEN_CHEATS)

    def test_empty_cheats(self):
        self.assertEqual(C.serialize_netplay_cheats([]), GOLDEN_EMPTY)

    def test_rom_settings_match_cpp(self):
        self.assertEqual(C.serialize_netplay_rom_settings(2, False, False, 2, 0x900), GOLDEN_ROM)

    def test_rom_settings_range(self):
        for bad in (0, 7):
            with self.assertRaises(C.ConvertError):
                C.serialize_netplay_rom_settings(2, False, False, bad, 0x900)

    def test_record_framing(self):
        self.assertEqual(C.record(0x19, b"ab"), b"\x19\x02\x00\x00\x00ab")


class DecoderTests(unittest.TestCase):
    def run_blocks(self, blocks):
        d = C.CheatDecoder()
        for f, (c, i, a, v) in enumerate(blocks):
            d.feed(f, c, i, a, v)
        return d.finish()

    def test_one_cheat(self):
        t = self.run_blocks([(0, 0, 0x800A28F7, 0xFF), (0, 1, 0x810A28F8, 0xFF0), (0, 2, 0, 0),
                             (1, 0, 0, 0x00FF0000)])
        self.assertEqual(len(t), 1)
        self.assertEqual(t[0]["status"], "complete")
        self.assertEqual(t[0]["cheats"], [("cheat 0", [(0x800A28F7, 0xFF), (0x810A28F8, 0xFF0)])])
        self.assertEqual((t[0]["first_frame"], t[0]["last_frame"]), (0, 3))
        self.assertEqual(t[0]["anomalies"], [])

    def test_empty_list(self):
        t = self.run_blocks([(0, 0, 0, 0x00FF0000)])
        self.assertEqual(t[0]["status"], "complete")
        self.assertEqual(t[0]["cheats"], [])

    def test_restart_drops_interrupted(self):
        t = self.run_blocks([(0, 0, 0x80000001, 1), (0, 1, 0, 0), (1, 0, 0x80000002, 2),
                             (0, 0, 0x80000003, 3), (0, 1, 0, 0), (1, 0, 0, 0x00FF0000)])
        self.assertEqual([x["status"] for x in t], ["interrupted", "complete"])
        self.assertEqual(t[0]["last_frame"], 2)
        self.assertEqual(t[1]["first_frame"], 3)
        self.assertEqual(t[1]["cheats"], [("cheat 0", [(0x80000003, 3)])])

    def test_incomplete_at_end(self):
        t = self.run_blocks([(0, 0, 0x80000001, 1)])
        self.assertEqual(t[0]["status"], "incomplete")

    def test_gap_is_flagged_and_names_are_sequential(self):
        t = self.run_blocks([(0, 0, 0x80000001, 1), (0, 1, 0, 0),
                             (2, 0, 0x80000002, 2), (2, 1, 0, 0), (3, 0, 0, 0x00FF0000)])
        self.assertEqual([n for n, _ in t[0]["cheats"]], ["cheat 0", "cheat 1"])
        self.assertTrue(t[0]["anomalies"])

    def test_empty_cheat_is_skipped(self):
        t = self.run_blocks([(0, 0, 0, 0), (1, 0, 0x80000002, 2), (1, 1, 0, 0), (2, 0, 0, 0x00FF0000)])
        self.assertEqual(t[0]["cheats"], [("cheat 0", [(0x80000002, 2)])])


class ConvertTests(unittest.TestCase):
    def convert(self, records, cf=2, names=None, **kw):
        return C.convert_bytes(make_pj64k(records, **kw), cf, names)

    def test_header_and_rom_settings(self):
        krec, meta = self.convert([inp(block(), block())], cf=2, app="A" * 127)
        self.assertEqual(krec[:4], b"KRC1")
        self.assertEqual(krec[C.KREC_HEADER_FLAGS_OFFSET], 0x01)
        self.assertEqual(krec[4:131], b"A" * 127)   # app name never reaches byte 131
        self.assertEqual(krec[132:132 + 52], (GAME + " [!]").encode() + b"\0")
        self.assertEqual(struct.unpack_from("<Iii", krec, 260), (1759350000, 1, 2))
        header, recs = split_krec(krec)
        self.assertEqual(recs[0], (0x18, GOLDEN_ROM))
        self.assertEqual(recs[1][0], 0x12)

    def test_flag_survives_long_app_name(self):
        krec, _ = self.convert([inp(block(), block())], app="B" * 127)
        self.assertEqual(krec[131], 1)
        self.assertEqual(krec[4:131], b"B" * 127)

    def test_inputs_reversed_and_sync_zeroed(self):
        krec, meta = self.convert([
            inp(block(b"\x01\x02\x03\x04"), sync_block(0, 0, 0, 0x00FF0000)),
            (0x01, b""),
            inp(block(b"\x05\x06\x07\x08"), block(b"\x09\x0a\x0b\x0c"))])
        _, recs = split_krec(krec)
        inputs = [p for t, p in recs if t == 0x12]
        self.assertEqual(inputs[0], b"\x04\x03\x02\x01\0\0\0\0")
        self.assertEqual(inputs[1], b"")
        self.assertEqual(inputs[2], b"\x08\x07\x06\x05\x0c\x0b\x0a\x09")
        self.assertEqual(meta["frames"], 3)

    def test_cheat_record_position(self):
        # P2 sends a one-cheat list on frames 1-3, then an empty list at
        # frame 5, which leaves the cheat on (no record)
        recs = [inp(block(), block()),
                inp(block(), sync_block(0, 0, 0x800A28F7, 0xFF)),
                inp(block(), sync_block(0, 1, 0, 0)),
                inp(block(), sync_block(1, 0, 0, 0x00FF0000)),
                inp(block(), block()),
                inp(block(), sync_block(0, 0, 0, 0x00FF0000)),
                inp(block(), block())]
        krec, meta = self.convert(recs)
        _, out = split_krec(krec)
        types = [t for t, _ in out]
        self.assertEqual(types, [0x18, 0x12, 0x12, 0x12, 0x12, 0x19, 0x12, 0x12, 0x12])
        self.assertEqual(out[5][1], C.serialize_netplay_cheats([("cheat 0", [(0x800A28F7, 0xFF)])]))
        self.assertEqual(meta["cheat_port"], 2)
        tl = meta["timeline"]
        self.assertEqual([(t["first_frame"], t["last_frame"], t["applied"]) for t in tl],
                         [(1, 3, True), (5, 5, False)])
        self.assertEqual(tl[0]["record_position"], 4)

    def test_cheats_modes(self):
        recs = [inp(block(), block()),
                inp(block(), sync_block(0, 0, 0x800A28F7, 0xFF)),
                inp(block(), sync_block(0, 1, 0, 0)),
                inp(block(), sync_block(1, 0, 0, 0x00FF0000)),
                inp(block(), block())]
        data = make_pj64k(recs)
        _, out = split_krec(C.convert_bytes(data, 2, None, "none")[0])
        self.assertNotIn(0x19, [t for t, _ in out])
        krec, meta = C.convert_bytes(data, 2, None, "settei")
        _, out = split_krec(krec)
        self.assertEqual([t for t, _ in out], [0x18, 0x12, 0x19, 0x12, 0x12, 0x12, 0x12])
        self.assertEqual(out[2][1], C.serialize_netplay_cheats([C.SETTEI_CHEAT]))
        self.assertEqual(meta["cheats_mode"], "settei")
        self.assertFalse(any(t.get("applied") for t in meta["timeline"]))
        # the default is unchanged
        self.assertEqual(C.convert_bytes(data, 2)[0], C.convert_bytes(data, 2, None, "file")[0])
        with self.assertRaises(C.ConvertError):
            C.convert_bytes(data, 2, None, "bogus")
        self.assertEqual(C.output_name(1759350000, 2, "a.krec", "settei"),
                         C.output_name(1759350000, 2, "a.krec").replace("-cf2-", "-cf2-settei-"))

    def test_empty_list_with_nothing_on_is_not_written(self):
        krec, meta = self.convert([inp(block(), sync_block(0, 0, 0, 0x00FF0000)), inp(block(), block())])
        _, out = split_krec(krec)
        self.assertNotIn(0x19, [t for t, _ in out])
        self.assertEqual(len(meta["timeline"]), 1)
        self.assertFalse(meta["timeline"][0]["applied"])

    def test_chat_drop_and_names(self):
        nick = "鵺".encode("cp932")
        msg = "こんにちは".encode("cp932")
        krec, meta = self.convert([
            (0x03, nick + b"\0" + msg + b"\0"),
            inp(block(), block()),
            (0x04, nick + b"\0" + struct.pack("<H", 2))])
        _, out = split_krec(krec)
        self.assertEqual(out[1], (0x08, "鵺".encode() + b"\0" + "こんにちは".encode()))
        self.assertEqual(out[3], (0x14, "鵺".encode() + b"\0" + struct.pack("<i", 2)))
        self.assertEqual(meta["names"], ["", "鵺", "", ""])
        self.assertEqual(meta["name_sources"], ["none", "drop record", "none", "none"])
        self.assertEqual(krec[272 + 32:272 + 32 + 4], "鵺".encode() + b"\0")

    def test_names_override(self):
        nick = b"old"
        krec, meta = self.convert([inp(block(), block()), (0x04, nick + b"\0" + struct.pack("<H", 2))],
                                  names=["Alice", "", "", "D"])
        self.assertEqual(meta["names"], ["Alice", "old", "", "D"])
        self.assertEqual(meta["name_sources"], ["--names", "drop record", "none", "--names"])

    def test_name_truncated_at_31_bytes(self):
        krec, meta = self.convert([inp(block(), block())], names=["あ" * 20, "", "", ""])
        self.assertEqual(meta["names"][0], "あ" * 10)   # 30 bytes
        self.assertEqual(krec[272 + 31], 0)

    def test_parse_names_arg(self):
        self.assertEqual(C.parse_names_arg("a,,c"), ["a", "", "c", ""])
        self.assertEqual(C.parse_names_arg(""), [""] * 4)
        with self.assertRaises(C.ConvertError):
            C.parse_names_arg("a,b,c,d,e")

    def test_rejects_other_files(self):
        with self.assertRaises(C.ConvertError):
            C.convert_bytes(b"KRC1" + b"\0" * 1000, 2)

    def test_deterministic(self):
        data = make_pj64k([inp(block(), block())])
        self.assertEqual(C.convert_bytes(data, 2)[0], C.convert_bytes(data, 2)[0])
        self.assertNotEqual(C.convert_bytes(data, 2)[0], C.convert_bytes(data, 1)[0])

    def test_output_name(self):
        n = C.output_name(1759350000, 2, "x.krec")
        self.assertRegex(n, r"^\d{12}-pj64k-cf2-x\.krec$")


class CliTests(unittest.TestCase):
    def test_batch_and_manifest_round_trip(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "src")
            os.mkdir(src)
            for n, st in (("a.krec", 1759350000), ("b.krec", 1759350100)):
                with open(os.path.join(src, n), "wb") as f:
                    f.write(make_pj64k([inp(block(), sync_block(0, 0, 0, 0x00FF0000)),
                                        inp(block(), block())], stamp=st))
            out1, out2 = os.path.join(tmp, "o1"), os.path.join(tmp, "o2")
            self.assertEqual(C.main([src, "--cf", "1", "--out", out1, "--names", "x,y"]), 0)
            files = sorted(os.listdir(out1))
            self.assertEqual(len(files), 4)
            manifests = [os.path.join(out1, f) for f in files if f.endswith(".krec.json")]
            for m in manifests:
                self.assertEqual(C.main([m, "--from-manifest", "--source-dir", src, "--out", out2]), 0)
            self.assertEqual(sorted(os.listdir(out2)), files)
            for f in files:
                with open(os.path.join(out1, f), "rb") as a, open(os.path.join(out2, f), "rb") as b:
                    self.assertEqual(a.read(), b.read(), f)

    def test_manifest_detects_changed_source(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = os.path.join(tmp, "a.krec")
            with open(p, "wb") as f:
                f.write(make_pj64k([inp(block(), block())]))
            out = os.path.join(tmp, "o")
            C.main([p, "--cf", "2", "--out", out])
            m = [os.path.join(out, f) for f in os.listdir(out) if f.endswith(".json")][0]
            with open(p, "wb") as f:
                f.write(make_pj64k([inp(block(), block()), inp(block(), block())]))
            self.assertEqual(C.main([m, "--from-manifest", "--source-dir", tmp, "--out", os.path.join(tmp, "o2")]), 1)

    def test_cf_required(self):
        with self.assertRaises(SystemExit):
            C.main(["x.krec", "--out", "/nonexistent-out"])


@unittest.skipUnless(HAVE_SAMPLES, "sample Project64k krecs not found")
class SampleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.results = {}
        for n in SAMPLES:
            dst, manifest, meta = C.convert_file(os.path.join(SAMPLE_DIR, n), cls.tmp.name, 2)
            cls.results[n] = (dst, manifest, meta)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_frame_counts(self):
        for n, frames in SAMPLES.items():
            _, manifest, _ = self.results[n]
            self.assertEqual(manifest["frames"], frames, n)
            _, recs = split_krec(read(self.results[n][0]))
            self.assertEqual(sum(1 for t, _ in recs if t == 0x12), frames, n)

    def test_sync_frames_zeroed(self):
        for n in SAMPLES:
            with open(os.path.join(SAMPLE_DIR, n), "rb") as f:
                info, records = C.parse_pj64k(f.read())
            _, out = split_krec(read(self.results[n][0]))
            inputs = [p for t, p in out if t == 0x12]
            frame = syncs = 0
            for t, rec in records:
                if t != 0x01:
                    continue
                for p in range(len(rec) // 24):
                    if rec[p * 24 + 1] & 4:
                        syncs += 1
                        self.assertEqual(inputs[frame][p * 4:p * 4 + 4], b"\0\0\0\0", (n, frame))
                frame += 1
            self.assertGreater(syncs, 0, n)

    def test_cheat_timeline_68dd11e90102(self):
        _, manifest, _ = self.results["68dd11e90102.krec"]
        tl = [t for t in manifest["cheats"]["timeline"] if t["applied"]]
        self.assertEqual(len(tl), 1)
        self.assertEqual((tl[0]["first_frame"], tl[0]["last_frame"]), (439, 445))
        self.assertEqual(tl[0]["cheats"], [{"name": "cheat 0", "codes": [
            "810A28F8 0FF0", "800A28F7 00FF", "800A2CCB 0002", "800A2CCF 0003", "800A2CE4 0000"]}])
        ignored = [t for t in manifest["cheats"]["timeline"] if not t["applied"]]
        self.assertEqual([(t["first_frame"], t["cheats"]) for t in ignored], [(9, []), (579, [])])
        # the records sit right after the last frame of each transmission
        _, recs = split_krec(read(self.results["68dd11e90102.krec"][0]))
        seen, positions = 0, []
        for t, p in recs:
            if t == 0x12:
                seen += 1
            elif t == 0x19:
                positions.append((seen, p))
        self.assertEqual([s for s, _ in positions], [446])
        self.assertEqual(positions[0][1], C.serialize_netplay_cheats([("cheat 0", [
            (0x810A28F8, 0x0FF0), (0x800A28F7, 0x00FF), (0x800A2CCB, 2), (0x800A2CCF, 3), (0x800A2CE4, 0)])]))

    def test_interrupted_transmission(self):
        _, manifest, _ = self.results["68dd2ae40303.krec"]
        tl = manifest["cheats"]["timeline"]
        self.assertEqual([(t["status"], t["first_frame"], t["last_frame"]) for t in tl],
                         [("complete", 11, 38), ("interrupted", 473, 504), ("complete", 505, 542)])
        self.assertEqual(len(tl[2]["cheats"]), 7)

    def test_rom_settings_record_and_flag(self):
        for n in SAMPLES:
            data = read(self.results[n][0])
            self.assertEqual(data[131], 1, n)
            self.assertEqual(data[400:405], b"\x18\x14\x00\x00\x00", n)
            self.assertEqual(data[405:425], GOLDEN_ROM, n)

    def test_names(self):
        self.assertEqual(self.results["68dd11e90102.krec"][1]["names"], ["鵺", "", "", ""])

    def test_deterministic_and_manifest_round_trip(self):
        n = "68dd11e90102.krec"
        dst, manifest, _ = self.results[n]
        with tempfile.TemporaryDirectory() as out2:
            self.assertEqual(C.main([dst + ".json", "--from-manifest", "--source-dir", SAMPLE_DIR,
                                     "--out", out2]), 0)
            again = os.path.join(out2, os.path.basename(dst))
            self.assertEqual(read(again), read(dst))
            self.assertEqual(read(again + ".json"), read(dst + ".json"))
        self.assertEqual(manifest["output"]["sha256"], hashlib.sha256(read(dst)).hexdigest())
        self.assertEqual(manifest["source"]["sha256"],
                         hashlib.sha256(read(os.path.join(SAMPLE_DIR, n))).hexdigest())
        json.loads(read(dst + ".json").decode("utf-8"))


if __name__ == "__main__":
    unittest.main()
