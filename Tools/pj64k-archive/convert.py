#!/usr/bin/env python3
"""Convert Project64k 0.13 .krec files into RMG-K .krec files.

Standard library only. See README.md for the formats and for what the
conversion cannot recover.

    python3 convert.py SRC.krec [SRC... | DIR] --cf N --out DIR [--names "a,b,c,d"]
    python3 convert.py MANIFEST.json --from-manifest --source-dir DIR --out DIR

Every conversion writes <out>/<name>.krec and <out>/<name>.krec.json (the
manifest). The output is a pure function of the source bytes and the options,
so a manifest is enough to redo a conversion.
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import time
import zlib

CONVERTER_VERSION = "3"

# Project64k side
PJ64K_MAGIC = b"KRC1"
PJ64K_BODY_OFFSET = 0x200      # u32 inflated size, then the zlib stream at 0x204
PJ64K_BLOCK = 24               # bytes per player per input record
PJ64K_SYNC_FLAG = 0x04         # byte 1 of a block: cheat-sync block
PJ64K_LIST_END_VALUE = 0x00FF0000

# --cheats modes: what cheats the converted krec carries
CHEATS_FILE = "file"      # the file's own cheat transmissions (default)
CHEATS_NONE = "none"      # no cheats at all
CHEATS_SETTEI = "settei"  # the user's "0_設定" cheat, on from the first frame
CHEATS_MODES = (CHEATS_FILE, CHEATS_NONE, CHEATS_SETTEI)
# The "0_設定" cheat as sent in 251001203505-pj64k-68dd11e90102 (frames
# 439-445), which replays correctly at CF 2: match settings (stock etc.).
SETTEI_CHEAT = ("0_設定", [(0x810A28F8, 0x0FF0), (0x800A28F7, 0x00FF),
                          (0x800A2CCB, 0x0002), (0x800A2CCF, 0x0003),
                          (0x800A2CE4, 0x0000)])

# RMG-K side (see Source/n02/n02_client.h)
RMGK_HEADER_SIZE = 400
RMGK_APP_OFFSET = 4
RMGK_GAME_OFFSET = 132
RMGK_META_OFFSET = 260         # u32 time, i32 local player, i32 player count
RMGK_NAMES_OFFSET = 272        # 4 x 32 bytes
RMGK_NAME_BYTES = 32
KREC_HEADER_FLAGS_OFFSET = 131  # last byte of the 128-byte app name field
KREC_HEADER_FLAG_ROM_SETTINGS = 0x01
REC_INPUT = 0x12
REC_CHAT = 0x08
REC_DROP = 0x14
REC_ROM_SETTINGS = 0x18
REC_CHEATS = 0x19

GOOD_NAMES = {
    "Nintendo All-Star! Dairantou Smash Brothers (J)": "Nintendo All-Star! Dairantou Smash Brothers (J) [!]",
    "Super Smash Bros. (U)": "Super Smash Bros. (U) [!]",
}

# The ROM database's entry for "Nintendo All-Star! Dairantou Smash Brothers
# (J) [!]" (mupen64plus.ini) has SaveType=SRAM and CountPerOp=1 and nothing
# for the rest, so the core's defaults apply (rom.c): extra memory on,
# transfer pak off, SI DMA duration 0x900. SRAM is save type 2
# (m64p_rom_save_type). CountPerOp is replaced by --cf.
ROM_DB_SAVE_TYPE_SRAM = 2
ROM_DB_DISABLE_EXTRA_MEM = 0
ROM_DB_TRANSFER_PAK = 0
ROM_DB_SI_DMA_DURATION = 0x900


class ConvertError(Exception):
    pass


# --------------------------------------------------------------------------
# RMG-K serializers (byte for byte what RMG-Core produces)
# --------------------------------------------------------------------------

def _u32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def _to_i32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v & 0x80000000 else v


def _i32(v):
    return struct.pack("<i", _to_i32(v))


def _string(b):
    return _u32(len(b)) + b


def serialize_netplay_cheats(cheats):
    """CoreSerializeNetplayCheats() (Source/RMG-Core/Cheats.cpp).

    cheats: list of (name: str, [(address, value), ...]). Author, note and
    options are empty, codes never use options.
    """
    out = bytearray(b"RMGKCHT1")
    out += _u32(len(cheats))
    for name, codes in cheats:
        out += _string(name.encode("utf-8"))   # Name
        out += _string(b"")                    # Author
        out += _string(b"")                    # Note
        out += b"\x00"                         # HasOptions
        out += _u32(0)                         # option count
        out += _u32(len(codes))
        for address, value in codes:
            out += _u32(address)               # Address
            out += _i32(value)                 # Value
            out += b"\x00"                     # UseOptions
            out += _i32(0)                     # OptionIndex
            out += _i32(0)                     # OptionSize
    return bytes(out)


def serialize_netplay_rom_settings(save_type, disable_extra_mem, transfer_pak,
                                   count_per_op, si_dma_duration):
    """CoreSerializeNetplayRomSettings() (Source/RMG-Core/RomSettings.cpp)."""
    if not 1 <= count_per_op <= 6:
        raise ConvertError(f"counter factor {count_per_op} out of range 1-6")
    return (b"RMGKROM1" + struct.pack("<HBBII", save_type, 1 if disable_extra_mem else 0,
                                      1 if transfer_pak else 0, count_per_op, si_dma_duration))


def record(rec_type, payload):
    """A krec record with a u32 length: 0x18, 0x19."""
    return bytes([rec_type]) + struct.pack("<I", len(payload)) + payload


# --------------------------------------------------------------------------
# Project64k parsing
# --------------------------------------------------------------------------

def _cstr(b):
    return b.split(b"\0", 1)[0]


def _utf8(b):
    # Project64k wrote nicks and chat in the Japanese Windows code page
    return b.decode("cp932", "replace").encode("utf-8")


def parse_pj64k(data):
    """Returns (info dict, list of (type, payload))."""
    if data[:4] != PJ64K_MAGIC or data[0x204:0x205] != b"\x78":
        raise ConvertError("not a Project64k krec")
    stamp, local, players = struct.unpack_from("<IHH", data, 4)
    game = _cstr(data[0x0C:0x8C]).decode("latin1")
    app = _cstr(data[0x8C:0x10C]).decode("latin1")
    try:
        body = zlib.decompress(data[0x204:])
    except zlib.error as e:
        raise ConvertError(f"bad zlib stream: {e}")
    if len(body) != struct.unpack_from("<I", data, PJ64K_BODY_OFFSET)[0]:
        raise ConvertError("inflated size mismatch")
    records = []
    i = 0
    while i + 3 <= len(body):
        t = body[i]
        n = struct.unpack_from("<H", body, i + 1)[0]
        rec = body[i + 3:i + 3 + n]
        if len(rec) != n:
            raise ConvertError(f"truncated record 0x{t:02x} at {i}")
        i += 3 + n
        if t == 0x05:
            break
        if t not in (0x01, 0x03, 0x04):
            raise ConvertError(f"unknown record 0x{t:02x} at {i - 3 - n}")
        records.append((t, rec))
    info = dict(stamp=stamp, local=local, players=players, game=game, app=app)
    return info, records


# --------------------------------------------------------------------------
# Cheat transmissions
# --------------------------------------------------------------------------

class CheatDecoder:
    """Decodes one player's cheat-sync blocks into transmissions.

    A transmission is the sender's enabled cheats, one block per frame:
    (cheat number, code index, address, value). A block with an address is a
    code of that cheat; no address and value 0 ends a cheat; no address and
    value 0x00FF0000 ends the list. A list with no cheats does not turn the
    cheats off (see convert_bytes).
    A block whose (cheat, index) doesn't advance restarts the transmission,
    and what came before is dropped as interrupted.
    """

    def __init__(self):
        self.done = []          # finished transmissions (dicts)
        self._reset()

    def _reset(self):
        self.first = None
        self.last = None
        self.prev = None        # (cheat, index) of the previous block
        self.cheats = []        # [[cheat number, [(address, value)]]]
        self.cur = None         # [cheat number, codes] being filled
        self.anomalies = []

    def _flush_cur(self):
        if self.cur is not None and self.cur[1]:
            self.cheats.append(self.cur)
        self.cur = None

    def feed(self, frame, cheat, index, address, value):
        if self.prev is not None and (cheat, index) <= self.prev:
            self.done.append(dict(status="interrupted", first_frame=self.first,
                                  last_frame=self.last, cheats=[], anomalies=[]))
            self._reset()
        if self.first is None:
            self.first = frame
        self.last = frame
        # sequence check: next code of this cheat, or code 0 of the next cheat
        if self.prev is not None:
            pc, pi = self.prev
            if not ((cheat == pc and index == pi + 1) or (cheat == pc + 1 and index == 0)):
                self.anomalies.append(
                    f"frame {frame}: after cheat {pc} code {pi} came cheat {cheat} code {index}")
        elif cheat != 0 or index != 0:
            self.anomalies.append(f"frame {frame}: started at cheat {cheat} code {index}")
        self.prev = (cheat, index)

        if address:
            if self.cur is not None and self.cur[0] != cheat:
                self._flush_cur()
            if self.cur is None:
                self.cur = [cheat, []]
            self.cur[1].append((address, value))
        elif value == 0:
            self._flush_cur()
        elif value == PJ64K_LIST_END_VALUE:
            self._flush_cur()
            self.done.append(dict(status="complete", first_frame=self.first,
                                  last_frame=self.last,
                                  cheats=[(f"cheat {k}", codes) for k, (_, codes) in enumerate(self.cheats)],
                                  anomalies=self.anomalies))
            self._reset()
        else:
            self.anomalies.append(f"frame {frame}: block without address, value {value:08X}")

    def finish(self):
        if self.first is not None:
            self.done.append(dict(status="incomplete", first_frame=self.first,
                                  last_frame=self.last, cheats=[], anomalies=self.anomalies))
            self._reset()
        return self.done


def _fmt_code(address, value):
    return f"{address:08X} {value:04X}" if value <= 0xFFFF else f"{address:08X} {value:08X}"


def describe_transmission(t):
    span = f"{t['first_frame']}-{t['last_frame']}"
    if t["status"] != "complete":
        return f"  frames {span}: {t['status']}, dropped"
    if not t["cheats"]:
        text = "no cheats (ignored: Project64k leaves the cheats on)"
    else:
        text = "; ".join(f"{n}: " + ", ".join(_fmt_code(a, v) for a, v in codes)
                         for n, codes in t["cheats"])
    extra = f" [{len(t['anomalies'])} anomalies]" if t["anomalies"] else ""
    return f"  frames {span}: {text}{extra}"


# --------------------------------------------------------------------------
# Conversion
# --------------------------------------------------------------------------

def _name_field(name_bytes):
    return name_bytes[:RMGK_NAME_BYTES - 1].decode("utf-8", "ignore").encode("utf-8")


def parse_names_arg(text):
    parts = text.split(",") if text else []
    if len(parts) > 4:
        raise ConvertError("--names takes at most 4 comma-separated names")
    return parts + [""] * (4 - len(parts))


def extract_cheat_groups(data):
    """Return list of unique cheat code-tuples applied in a Project64k krec, in order."""
    _, meta = convert_bytes(data, cf=2, cheats=CHEATS_FILE)
    groups = []
    seen = set()
    for ev in meta["timeline"]:
        if not ev.get("applied"):
            continue
        for _name, codes in ev["cheats"]:
            key = tuple(codes)
            if key not in seen:
                seen.add(key)
                groups.append(key)
    return groups


def convert_bytes(data, cf, name_overrides=None, cheats=CHEATS_FILE, keep_cheat_groups=None):
    """Returns (krec bytes, meta dict). Deterministic.

    When keep_cheat_groups is not None (a set/iterable of tuples of (addr, val) pairs)
    and cheats == CHEATS_FILE, only cheat groups whose code tuple is in keep_cheat_groups
    are emitted in each transmission.
    """
    if name_overrides is None:
        name_overrides = [""] * 4
    if cheats not in CHEATS_MODES:
        raise ConvertError(f"unknown cheats mode {cheats!r}")
    info, records = parse_pj64k(data)
    players = info["players"]

    # pass 1: cheat-sync blocks, per port
    decoders = {}
    frame = 0
    for t, rec in records:
        if t != 0x01:
            continue
        if rec:
            if len(rec) != PJ64K_BLOCK * players:
                raise ConvertError(f"input record of {len(rec)} bytes for {players} players")
            for p in range(players):
                block = rec[p * PJ64K_BLOCK:(p + 1) * PJ64K_BLOCK]
                if block[1] & PJ64K_SYNC_FLAG:
                    cheat, index, address, value = struct.unpack_from("<IIII", block, 4)
                    decoders.setdefault(p + 1, CheatDecoder()).feed(frame, cheat, index, address, value)
        frame += 1
    total_frames = frame
    per_port = {port: d.finish() for port, d in sorted(decoders.items())}
    # one sender's cheats are enough (every player's krec carries them)
    port = next((p for p, ts in per_port.items() if any(t["status"] == "complete" for t in ts)), None)
    timeline = []
    after_frame = {}    # input record index -> [payload]
    if port is not None:
        active = False
        for t in sorted(per_port[port], key=lambda t: t["first_frame"]):
            if t["status"] == "complete":
                # An empty list leaves the cheats on. Project64k sends one
                # after the real list (68dd11e90102: frame 579, after the
                # list at 439-445), and that session only replays in sync
                # with the cheats left on: turning them off at 580 gives
                # timed matches with items, which the players didn't play.
                kept_cheats = t["cheats"]
                if keep_cheat_groups is not None:
                    keep_set = set(keep_cheat_groups)
                    kept_cheats = [(nm, codes) for nm, codes in t["cheats"] if tuple(codes) in keep_set]
                t["applied"] = bool(kept_cheats)
                if t["applied"]:
                    t["record_position"] = t["last_frame"] + 1
                    after_frame.setdefault(t["last_frame"], []).append(
                        serialize_netplay_cheats(kept_cheats))
                    active = bool(kept_cheats)
            timeline.append(t)
    ignored_ports = [p for p in per_port if p != port]
    if cheats != CHEATS_FILE:
        # the file's own transmissions are not written
        for t in timeline:
            t["applied"] = False
            t.pop("record_position", None)
        after_frame = {}
        if cheats == CHEATS_SETTEI:
            after_frame = {0: [serialize_netplay_cheats([SETTEI_CHEAT])]}

    # pass 2: records
    names = [b""] * 4
    name_src = ["none"] * 4
    out = bytearray()
    frame = 0
    for t, rec in records:
        if t == 0x01:
            if not rec:
                out += bytes([REC_INPUT]) + b"\x00\x00"
            else:
                inputs = bytearray()
                for p in range(players):
                    block = rec[p * PJ64K_BLOCK:(p + 1) * PJ64K_BLOCK]
                    if block[1] & PJ64K_SYNC_FLAG:
                        inputs += b"\0\0\0\0"   # the game saw no buttons
                    else:
                        inputs += block[12:16][::-1]
                out += bytes([REC_INPUT]) + struct.pack("<H", len(inputs)) + inputs
            for payload in after_frame.get(frame, ()):
                out += record(REC_CHEATS, payload)
            frame += 1
        elif t == 0x03:
            nick, _, msg = rec.partition(b"\0")
            out += bytes([REC_CHAT]) + _utf8(nick) + b"\0" + _utf8(_cstr(msg)) + b"\0"
        elif t == 0x04:
            nick, _, rest = rec.partition(b"\0")
            nick = _utf8(nick)
            slot = struct.unpack_from("<H", rest)[0] if len(rest) >= 2 else 0
            if 1 <= slot <= 4 and not names[slot - 1]:
                names[slot - 1] = _name_field(nick)
                if names[slot - 1]:
                    name_src[slot - 1] = "drop record"
            out += bytes([REC_DROP]) + nick + b"\0" + struct.pack("<i", slot)
    for k, override in enumerate(name_overrides):
        if override:
            names[k] = _name_field(override.encode("utf-8"))
            name_src[k] = "--names"

    game = info["game"]
    good = GOOD_NAMES.get(game, game)
    header = bytearray(RMGK_HEADER_SIZE)
    header[0:4] = b"KRC1"
    app = f"{info['app']} (converted)".encode("latin1")[:127]   # never byte 131
    header[RMGK_APP_OFFSET:RMGK_APP_OFFSET + len(app)] = app
    header[KREC_HEADER_FLAGS_OFFSET] = KREC_HEADER_FLAG_ROM_SETTINGS
    g = good.encode("latin1")[:127]
    header[RMGK_GAME_OFFSET:RMGK_GAME_OFFSET + len(g)] = g
    struct.pack_into("<Iii", header, RMGK_META_OFFSET, info["stamp"], info["local"], players)
    for k, nm in enumerate(names):
        o = RMGK_NAMES_OFFSET + k * RMGK_NAME_BYTES
        header[o:o + len(nm)] = nm

    rom_settings = serialize_netplay_rom_settings(
        ROM_DB_SAVE_TYPE_SRAM, ROM_DB_DISABLE_EXTRA_MEM, ROM_DB_TRANSFER_PAK, cf, ROM_DB_SI_DMA_DURATION)
    krec = bytes(header) + record(REC_ROM_SETTINGS, rom_settings) + bytes(out)

    meta = dict(
        game=good, source_game=game, players=players, local_player=info["local"],
        frames=total_frames, timestamp=info["stamp"],
        names=[n.decode("utf-8") for n in names], name_sources=name_src,
        cheat_port=port, ignored_cheat_ports=ignored_ports, timeline=timeline,
        cheats_mode=cheats,
        rom_settings=dict(save_type=ROM_DB_SAVE_TYPE_SRAM, disable_extra_mem=bool(ROM_DB_DISABLE_EXTRA_MEM),
                          transfer_pak=bool(ROM_DB_TRANSFER_PAK), count_per_op=cf,
                          si_dma_duration=ROM_DB_SI_DMA_DURATION),
    )
    return krec, meta


def output_name(stamp, cf, src_name, cheats=CHEATS_FILE):
    base = time.strftime("%y%m%d%H%M%S", time.localtime(stamp))
    tag = "" if cheats == CHEATS_FILE else f"-{cheats}"
    return f"{base}-pj64k-cf{cf}{tag}-{src_name}"


def _sha256(b):
    return hashlib.sha256(b).hexdigest()


def _timeline_json(timeline):
    out = []
    for t in timeline:
        e = dict(status=t["status"], first_frame=t["first_frame"], last_frame=t["last_frame"])
        if t["status"] == "complete":
            e["applied"] = t["applied"]
            if t["applied"]:
                e["record_position"] = t["record_position"]
            e["cheats"] = [dict(name=n, codes=[_fmt_code(a, v) for a, v in codes])
                           for n, codes in t["cheats"]]
            e["anomalies"] = t["anomalies"]
        out.append(e)
    return out


def build_manifest(src_name, src_bytes, krec, meta, cf, name_overrides, out_name, cheats=CHEATS_FILE):
    return dict(
        converter="pj64k-archive/convert.py",
        converter_version=CONVERTER_VERSION,
        source=dict(name=src_name, sha256=_sha256(src_bytes), size=len(src_bytes)),
        output=dict(name=out_name, sha256=_sha256(krec), size=len(krec)),
        cf=cf,
        cheats_mode=cheats,
        name_overrides=name_overrides,
        names=meta["names"],
        name_sources=meta["name_sources"],
        game=meta["game"],
        players=meta["players"],
        local_player=meta["local_player"],
        frames=meta["frames"],
        timestamp=meta["timestamp"],
        rom_settings=meta["rom_settings"],
        cheats=dict(port=meta["cheat_port"], ignored_ports=meta["ignored_cheat_ports"],
                    timeline=_timeline_json(meta["timeline"])),
    )


def manifest_text(manifest):
    return json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=False) + "\n"


def convert_file(src, out_dir, cf, name_overrides=None, forced_out_name=None, cheats=CHEATS_FILE):
    """Converts one file; writes the krec and its manifest. Returns (path, manifest, meta)."""
    with open(src, "rb") as f:
        data = f.read()
    if name_overrides is None:
        name_overrides = [""] * 4
    krec, meta = convert_bytes(data, cf, name_overrides, cheats)
    src_name = os.path.basename(src)
    out_name = forced_out_name or output_name(meta["timestamp"], cf, src_name, cheats)
    manifest = build_manifest(src_name, data, krec, meta, cf, name_overrides, out_name, cheats)
    os.makedirs(out_dir, exist_ok=True)
    dst = os.path.join(out_dir, out_name)
    with open(dst, "wb") as f:
        f.write(krec)
    with open(dst + ".json", "w", encoding="utf-8", newline="\n") as f:
        f.write(manifest_text(manifest))
    return dst, manifest, meta


def summary(dst, manifest, meta):
    lines = [f"{os.path.basename(dst)} | {meta['source_game']} | {manifest['players']} players, "
             f"local P{manifest['local_player']} | {manifest['frames']} frames | cf {manifest['cf']} | "
             f"cheats {manifest['cheats_mode']} | "
             f"{manifest['names']}"]
    lines += [describe_transmission(t) for t in meta["timeline"]]
    return "\n".join(lines)


def _gather(sources):
    files = []
    for s in sources:
        if os.path.isdir(s):
            files += [os.path.join(s, n) for n in sorted(os.listdir(s)) if n.lower().endswith(".krec")]
        else:
            files.append(s)
    return files


def main(argv=None):
    ap = argparse.ArgumentParser(description="Convert Project64k .krec files to RMG-K .krec files.")
    ap.add_argument("sources", nargs="+", help="source .krec files or directories (or manifests with --from-manifest)")
    ap.add_argument("--cf", type=int, help="counter factor the match ran on (1-6); required")
    ap.add_argument("--out", required=True, help="output directory")
    ap.add_argument("--names", help='player names for ports 1-4, "a,b,c,d"; empty entries keep what the file had')
    ap.add_argument("--cheats", choices=CHEATS_MODES, default=CHEATS_FILE,
                    help="file: the file's own cheats (default); none: no cheats; "
                         "settei: the '0_設定' cheat from the first frame")
    ap.add_argument("--from-manifest", action="store_true",
                    help="redo the conversion each manifest (SRC) describes")
    ap.add_argument("--source-dir", help="with --from-manifest: where the source krecs are")
    args = ap.parse_args(argv)

    failed = 0
    if args.from_manifest:
        if not args.source_dir:
            ap.error("--from-manifest needs --source-dir")
        for mpath in args.sources:
            try:
                with open(mpath, encoding="utf-8") as f:
                    m = json.load(f)
                src = os.path.join(args.source_dir, m["source"]["name"])
                with open(src, "rb") as f:
                    sha = _sha256(f.read())
                if sha != m["source"]["sha256"]:
                    raise ConvertError(f"{src}: source SHA-256 differs from the manifest")
                dst, manifest, meta = convert_file(src, args.out, m["cf"], m["name_overrides"],
                                                   m["output"]["name"], m.get("cheats_mode", CHEATS_FILE))
                print(summary(dst, manifest, meta))
                if manifest["output"]["sha256"] != m["output"]["sha256"]:
                    print(f"  MISMATCH: output SHA-256 differs from the manifest "
                          f"(converter {m['converter_version']} -> {CONVERTER_VERSION})", file=sys.stderr)
                    failed += 1
            except (ConvertError, OSError, KeyError, ValueError) as e:
                print(f"{mpath}: {e}", file=sys.stderr)
                failed += 1
        return 1 if failed else 0

    if args.cf is None:
        ap.error("--cf is required")
    if not 1 <= args.cf <= 6:
        ap.error("--cf must be 1-6")
    try:
        overrides = parse_names_arg(args.names)
    except ConvertError as e:
        ap.error(str(e))
    for src in _gather(args.sources):
        try:
            dst, manifest, meta = convert_file(src, args.out, args.cf, overrides, cheats=args.cheats)
            print(summary(dst, manifest, meta))
        except (ConvertError, OSError) as e:
            print(f"{src}: {e}", file=sys.stderr)
            failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
