#!/usr/bin/env python3
"""Who played in a Project64k krec, from everything the file says.

Standard library only.

    python3 players.py [--json] FILE_OR_DIR...

Clues, per file:
- header: local player (0x08) and player count (0x0A); the file name's last
  four hex digits are the same two numbers, two digits each.
- drop records (0x04): the only place names appear (nick + slot).
- chat records (0x03): nicks of the chatting players (no slot).
- cheat-sync blocks: sent by the player who has cheats, so the port they sit
  in is the sender's port.
- input activity: frames with non-neutral input per port.

`user_port` is the port believed to be the recorder's (the header's local
player); `cheat_ports` lets the caller cross-check it.
"""
import argparse
import collections
import json
import os
import re
import struct
import sys
import unicodedata

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import convert  # noqa: E402
from convert import PJ64K_BLOCK, PJ64K_SYNC_FLAG, parse_pj64k

USER_NAMES = ("鵺", "じょんじょん", "nue")   # matched against the nick up to its first marker
NICK_MARKERS = "＠@[「"                      # "鵺＠待ち", "鵺[CF2]": the name is what comes before


def base_nick(nick):
    for i, ch in enumerate(nick):
        if ch in NICK_MARKERS:
            return nick[:i]
    return nick


def is_user_nick(nick):
    b = base_nick(nick).lower()
    return any(b.startswith(u) for u in USER_NAMES)


CF_HINT = re.compile(r"cf\s*([1-6])")


def cf_hints(text):
    """Counter factors named in a nick or chat line ("鵺[CF2]", "ｃｆ１", "CF 2")."""
    return [int(m) for m in CF_HINT.findall(unicodedata.normalize("NFKC", text).lower())]


def _name(b):
    return convert._cstr(b).decode("cp932", "replace")


def analyze(data, filename="", max_frames=None):
    """max_frames limits the scan of input records (cheats are sent early)."""
    info, records = parse_pj64k(data)
    n = info["players"]
    sync_blocks = collections.Counter()    # port -> cheat-sync blocks
    active = collections.Counter()         # port -> frames with non-neutral input
    frames = 0
    decoders = {}                          # port -> CheatDecoder
    delay_frames = 0
    drops = []                             # (slot, nick)
    chat = collections.Counter()           # nick -> messages
    hints = collections.Counter()          # counter factor named in a nick or a chat line
    for t, rec in records:
        if t == 0x01:
            if not rec:
                delay_frames += 1
            else:
                for p in range(n):
                    blk = rec[p * PJ64K_BLOCK:(p + 1) * PJ64K_BLOCK]
                    if blk[1] & PJ64K_SYNC_FLAG:
                        sync_blocks[p + 1] += 1
                        c, i, a, v = struct.unpack_from("<IIII", blk, 4)
                        decoders.setdefault(p + 1, convert.CheatDecoder()).feed(frames, c, i, a, v)
                    elif any(blk[12:16]):
                        active[p + 1] += 1
                frames += 1
                if max_frames and frames >= max_frames:
                    break
        elif t == 0x03:
            nick, _, msg = rec.partition(b"\0")
            chat[_name(nick)] += 1
            if _name(nick) != "Server":
                for h in cf_hints(_name(nick) + " " + _name(msg)):
                    hints[h] += 1
        elif t == 0x04:
            nick, _, rest = rec.partition(b"\0")
            slot = struct.unpack_from("<H", rest)[0] if len(rest) >= 2 else 0
            drops.append((slot, _name(nick)))
            for h in cf_hints(_name(nick)):
                hints[h] += 1
    base = os.path.basename(filename)
    stem = base.split(".")[0][-12:]
    suffix = stem[-4:] if len(stem) >= 4 and all(c in "0123456789abcdef" for c in stem[-4:]) else ""
    name_by_slot = {}
    for slot, nick in drops:
        if nick and slot not in name_by_slot:
            name_by_slot[slot] = nick
    local = info["local"]
    cheat_ports = sorted(sync_blocks)
    notes = []
    if suffix and (int(suffix[:2]) != local or int(suffix[2:]) != n):
        notes.append(f"filename suffix {suffix} disagrees with header {local:02d}{n:02d}")
    if cheat_ports and local not in cheat_ports:
        notes.append(f"cheats sent from port {cheat_ports}, not the local port {local}")
    if not cheat_ports:
        notes.append("no cheat blocks")
    user_slots = sorted(s for s, nm in name_by_slot.items() if is_user_nick(nm))
    if user_slots and local not in user_slots:
        notes.append(f"user's name dropped in slot {user_slots}, not the local port")
    local_nick = name_by_slot.get(local)
    if local_nick is None:
        who = "unknown (no drop record for the local port)"
    elif is_user_nick(local_nick):
        who = "user (nick %r in the local port's drop record)" % local_nick
    else:
        who = "local port's nick is %r: an alt name of the user, or someone else's recording" % local_nick
        notes.append(who)
    cheat_lists = {}
    for port, dec in decoders.items():
        done = [t for t in dec.finish() if t["status"] == "complete" and t["cheats"]]
        if done:    # the last complete non-empty list, as "address value" per code
            cheat_lists[port] = [(t["first_frame"], [" ".join(convert._fmt_code(a, v) for a, v in codes)
                                                      for _, codes in t["cheats"]]) for t in done]
    return dict(
        cheat_lists=cheat_lists, cf_hints=dict(hints),
        file=base, time=info["stamp"], players=n, local=local, suffix=suffix,
        frames=frames, delay_frames=delay_frames,
        cheat_ports=cheat_ports, cheat_blocks=dict(sync_blocks),
        active_frames={p: active.get(p, 0) for p in range(1, n + 1)},
        names_from_drops={s: nm for s, nm in sorted(name_by_slot.items())},
        chatters=dict(chat), notes=notes,
        user_port=local, local_player_name=who,
        user_port_basis="header local player"
        + ("; cheat sender agrees" if local in cheat_ports else
           "; cheat sender differs" if cheat_ports else "; no cheat blocks to cross-check"),
    )


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    files = []
    for p in args.paths:
        if os.path.isdir(p):
            files += sorted(os.path.join(p, f) for f in os.listdir(p) if f.endswith(".krec"))
        else:
            files.append(p)
    out = []
    for f in files:
        with open(f, "rb") as fh:
            try:
                out.append(analyze(fh.read(), f))
            except convert.ConvertError as e:
                out.append(dict(file=os.path.basename(f), error=str(e)))
    if args.json:
        json.dump(out, sys.stdout, ensure_ascii=False, indent=1)
    else:
        for r in out:
            if "error" in r:
                print(f"{r['file']}: ERROR {r['error']}")
                continue
            print(f"{r['file']}: {r['players']}p local {r['local']} frames {r['frames']} "
                  f"cheat ports {r['cheat_ports']} names {r['names_from_drops']} "
                  f"{'; '.join(r['notes'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
