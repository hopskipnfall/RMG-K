#!/usr/bin/env python3
"""Tests for players.py. Run: python3 -I test_players.py"""

import os
import struct
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import players  # noqa: E402
from test_convert import block, inp, make_pj64k, sync_block  # noqa: E402


def drop(nick, slot):
    return (0x04, nick.encode("cp932") + b"\0" + struct.pack("<H", slot))


def chat(nick, msg):
    return (0x03, nick.encode("cp932") + b"\0" + msg.encode("cp932") + b"\0")


SETTEI = [sync_block(0, 0, 0x810A28F8, 0x0FF0), sync_block(0, 1, 0, 0),
          sync_block(1, 0, 0, 0x00FF0000)]


class PlayersTests(unittest.TestCase):
    def analyze(self, records, name="6a000000%02d%02d.krec", **kw):
        kw.setdefault("players", 2)
        kw.setdefault("local", 2)
        n = name % (kw["local"], kw["players"])
        return players.analyze(make_pj64k(records, **kw), n)

    def test_nicks(self):
        self.assertTrue(players.is_user_nick("鵺"))
        self.assertTrue(players.is_user_nick("鵺＠待ち"))
        self.assertTrue(players.is_user_nick("鵺[CF2]"))
        self.assertTrue(players.is_user_nick("nue＠待ち"))
        self.assertFalse(players.is_user_nick("鯖缶＠待ち"))
        self.assertFalse(players.is_user_nick("ひらっち"))

    def test_cf_hints(self):
        self.assertEqual(players.cf_hints("鵺[CF2]"), [2])
        self.assertEqual(players.cf_hints("鵺「ｃｆ１」"), [1])
        self.assertEqual(players.cf_hints("MT＠何でも募集複数人可CF2"), [2])
        self.assertEqual(players.cf_hints("hello"), [])

    def test_local_and_names(self):
        recs = [inp(block(), block()), drop("ひらっち", 1), chat("鵺＠待ち", "hi"), drop("鵺＠待ち", 2)]
        r = self.analyze(recs)
        self.assertEqual((r["players"], r["local"], r["suffix"]), (2, 2, "0202"))
        self.assertEqual(r["names_from_drops"], {1: "ひらっち", 2: "鵺＠待ち"})
        self.assertIn("user (nick", r["local_player_name"])
        self.assertEqual(r["notes"], ["no cheat blocks"])

    def test_alt_name_and_unknown(self):
        r = self.analyze([inp(block(), block()), drop("鯖缶", 2)])
        self.assertIn("alt name", r["local_player_name"])
        r = self.analyze([inp(block(), block())])
        self.assertIn("unknown", r["local_player_name"])

    def test_cheat_port_is_not_the_local_port(self):
        recs = [inp(*[b for b in (s, block())]) for s in SETTEI]
        r = self.analyze(recs)
        self.assertEqual(r["cheat_ports"], [1])
        self.assertTrue([n for n in r["notes"] if "not the local port" in n])
        self.assertEqual(r["cheat_lists"][1][0][1], ["810A28F8 0FF0"])

    def test_suffix_disagreement_is_noted(self):
        recs = [inp(block(), block())]
        r = players.analyze(make_pj64k(recs, players=2, local=2), "6a0000000101.krec")
        self.assertTrue([n for n in r["notes"] if "disagrees" in n])

    def test_cf_hints_in_chat_and_drops(self):
        recs = [inp(block(), block()), chat("MT＠CF2", "CF2 ok?"), chat("Server", "CF1 delay"), drop("鵺[CF2]", 2)]
        self.assertEqual(self.analyze(recs)["cf_hints"], {2: 3})

    def test_input_activity(self):
        recs = [inp(block(), block(b"\0\0\0\x01")), inp(block(), block())]
        r = self.analyze(recs)
        self.assertEqual(r["active_frames"], {1: 0, 2: 1})


if __name__ == "__main__":
    unittest.main()
