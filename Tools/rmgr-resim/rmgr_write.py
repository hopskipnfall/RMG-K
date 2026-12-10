"""Writer for RMG-K .rmgr v6 / smash64 familyVersion 3 replay files.

Matches Source/RMG-Core/Replay.cpp byte-for-byte so matches captured by
Tools/rmgr-resim/ssb.py's Recorder can be written directly as spec-compliant
.rmgr files (see docs/RMGR_SPEC.md).
"""
import struct
import zlib

import ssb

FORMAT_VERSION = 6
SMASH64_FAMILY_VERSION = 3
DEFAULT_GOOD_NAME = "Nintendo All-Star! Dairantou Smash Brothers (J) [!]"
DEFAULT_CLIENT_NAME = "RMG-K rmgr-resim"

EV_PAYLOADS = 0x01
EV_MATCH_START = 0x02
EV_INPUT = 0x03
EV_STATE = 0x04
EV_MATCH_END = 0x05
EV_ITEM = 0x06
EV_HAZARD = 0x07
EV_SETTINGS = 0x08
EV_RESULT = 0x09
EV_SESSION_SETTINGS = 0x0A
EV_CHEAT_CODE = 0x0B
EV_RNG_SEED = 0x0C

_EVENT_SIZES = (
    (EV_MATCH_START, 132),
    (EV_INPUT, 9),
    (EV_MATCH_END, 5),
    (EV_SESSION_SETTINGS, 16),
    (EV_CHEAT_CODE, 14),
    (EV_STATE, 71),
    (EV_ITEM, 33),
    (EV_HAZARD, 5),
    (EV_SETTINGS, 87),
    (EV_RESULT, 4),
    (EV_RNG_SEED, 8),
)

_S_HEADER = struct.Struct("<4sBHB16s64s32sQII")
_S_SESSION = struct.Struct("<IIiBBBB")
_S_CHEAT = struct.Struct("<iHII")
_S_SETTINGS = struct.Struct("<8B4B4B4B4B4B4Bi39sBiBHi")
_S_INPUT = struct.Struct("<iBHbb")
_S_STATE = struct.Struct("<iBBHffiffIbBBBHI" "IIffiiBf")
_S_ITEM = struct.Struct("<iIBifffff")
_S_HAZARD = struct.Struct("<iB")
_S_RNG = struct.Struct("<ii")
_S_END = struct.Struct("<iB")
_S_RESULT = struct.Struct("<4b")

assert _S_HEADER.size == 136
assert _S_SESSION.size == 16
assert _S_CHEAT.size == 14
assert _S_SETTINGS.size == 87
assert _S_INPUT.size == 9
assert _S_STATE.size == 71
assert _S_ITEM.size == 33
assert _S_HAZARD.size == 5
assert _S_RNG.size == 8
assert _S_END.size == 5
assert _S_RESULT.size == 4


def _fixed_utf8(val, size):
    """Encode str or bytes into a fixed-size NUL-padded UTF-8 field, cutting on a char boundary."""
    if isinstance(val, bytes):
        raw = val.split(b"\0", 1)[0]
    else:
        raw = (val or "").encode("utf-8")
    if len(raw) > size:
        raw = raw[:size]
        while raw and (raw[-1] & 0xC0) == 0x80:
            raw = raw[:-1]
        if raw and (raw[-1] & 0x80):
            # Drop potentially incomplete leading multibyte sequence if truncated.
            s = raw.decode("utf-8", "ignore").encode("utf-8")
            raw = s[:size]
    return raw.ljust(size, b"\0")


def steps_to_reach_seed(scene_seed, rng_seed, limit=256):
    """Number of LCG steps from scene_seed to rng_seed (0..limit), or -1."""
    s = scene_seed & 0xFFFFFFFF
    target = rng_seed & 0xFFFFFFFF
    for k in range(limit + 1):
        if s == target:
            return k
        s = ssb.lcg(s)
    return -1


def serialize_rmgr(match, meta=None):
    """Serialize one Recorder match dict into .rmgr v6 (smash64 familyVersion 3) bytes.

    meta keys (all optional):
      good_name, client_name, recorded_at_ms, player_names (list of 4 str/bytes),
      session_settings (dict: count_per_op, count_per_op_denom_pot, si_dma_duration,
                        expansion_pak, save_type, randomize_interrupt, save_loading_disabled),
      cheats (list of (cheat_index, address, value)),
      scene_seed, scene_seed_prev.
    """
    meta = meta or {}
    st = match["settings"]
    buf = bytearray()

    # 0x01 EventPayloads
    buf.append(EV_PAYLOADS)
    buf.append(len(_EVENT_SIZES))
    for code, sz in _EVENT_SIZES:
        buf += struct.pack("<BH", code, sz)

    # 0x02 MatchStart
    names = list(meta.get("player_names") or [])
    while len(names) < 4:
        names.append(b"")
    buf.append(EV_MATCH_START)
    for i in range(4):
        buf += _fixed_utf8(names[i], 32)
    buf += bytes(st["slot_types"][:4])

    # 0x0A SessionSettings
    ss = meta.get("session_settings") or {}
    buf.append(EV_SESSION_SETTINGS)
    buf += _S_SESSION.pack(
        ss.get("count_per_op", 2),
        ss.get("count_per_op_denom_pot", 0),
        ss.get("si_dma_duration", 2304),
        ss.get("expansion_pak", 1),
        ss.get("save_type", 2),
        ss.get("randomize_interrupt", 0),
        ss.get("save_loading_disabled", 1),
    )

    # 0x0B CheatCode (applied at match start, frame = 0)
    for idx, addr, val in meta.get("cheats") or ():
        buf.append(EV_CHEAT_CODE)
        buf += _S_CHEAT.pack(0, min(idx, 0xFFFE), addr & 0xFFFFFFFF, val & 0xFFFFFFFF)

    # 0x08 MatchSettings
    scene_seed = meta.get("scene_seed", match.get("scene_seed"))
    scene_seed_prev = meta.get("scene_seed_prev", match.get("scene_seed_prev", scene_seed))
    ss_valid = 0
    ss_draws = 0
    ss_val = 0
    ss_prev = 0
    if scene_seed is not None:
        draws = steps_to_reach_seed(scene_seed, st["rng_seed"])
        if draws >= 0:
            ss_valid = 1
            ss_draws = draws
            ss_val = ssb.s32(scene_seed & 0xFFFFFFFF)
            ss_prev = ssb.s32((scene_seed_prev if scene_seed_prev is not None else scene_seed) & 0xFFFFFFFF)

    buf.append(EV_SETTINGS)
    buf += _S_SETTINGS.pack(
        st["stage"], st["game_type"], st["stock_setting"], st["time_limit"],
        st["damage_ratio"], st["item_frequency"], int(st["teams"]), st["handicap_mode"],
        *st["characters"][:4],
        *st["costumes"][:4],
        *st["team_color"][:4],
        *st["port_team"][:4],
        *st["port_handicap"][:4],
        *st["port_cpu_level"][:4],
        ssb.s32(st["rng_seed"] & 0xFFFFFFFF),
        b"\0" * 39,
        int(st["team_attack"]),
        ss_val,
        ss_valid,
        ss_draws,
        ss_prev,
    )

    # Per-frame events
    last_seed = None
    frames = match["frames"]
    pack_in = _S_INPUT.pack
    pack_st = _S_STATE.pack
    pack_it = _S_ITEM.pack
    pack_hz = _S_HAZARD.pack
    pack_rng = _S_RNG.pack

    for f, fr in enumerate(frames):
        ports = fr["ports"]
        for port in range(4):
            entry = ports.get(port)
            if entry is None:
                continue
            btns, sx, sy, row = entry
            buf.append(EV_INPUT)
            buf += pack_in(f, port, btns & 0xFFFF, sx, sy)
            buf.append(EV_STATE)
            buf += pack_st(
                f, port,
                row[0], row[1], row[2], row[3], row[4], row[5], row[6],
                row[7], row[8], row[9], row[10], row[11], row[12], row[13],
                row[14], row[15], row[16], row[17], row[18], row[19], row[20], row[21],
            )
        seed_now = fr.get("seed")
        if seed_now is not None:
            seed_s32 = ssb.s32(seed_now & 0xFFFFFFFF)
            if f == 0 or seed_s32 != last_seed:
                buf.append(EV_RNG_SEED)
                buf += pack_rng(f, seed_s32)
                last_seed = seed_s32
        for it in fr.get("items") or ():
            sx_i = it[6] if len(it) > 6 else 1.0
            sy_i = it[7] if len(it) > 7 else 1.0
            buf.append(EV_ITEM)
            buf += pack_it(f, it[0] & 0xFFFFFFFF, it[1], it[2], it[3], it[4], it[5], sx_i, sy_i)
        haz = fr.get("haz", 0)
        if haz:
            buf.append(EV_HAZARD)
            buf += pack_hz(f, haz)

    # 0x05 MatchEnd
    end = match.get("end")
    end_reason = end[0] if end else 0
    final_frame = len(frames) - 1 if frames else 0
    buf.append(EV_MATCH_END)
    buf += _S_END.pack(final_frame, end_reason)

    # 0x09 MatchResult
    placements = match.get("placements")
    if placements is None:
        placements = []
        last_ports = frames[-1]["ports"] if frames else {}
        for port in range(4):
            if st["slot_types"][port] != 2 and port in last_ports:
                placements.append(last_ports[port][3][8])
            else:
                placements.append(-1)
    buf.append(EV_RESULT)
    buf += _S_RESULT.pack(*placements[:4])

    raw = bytes(buf)
    comp = zlib.compress(raw, 9)
    hdr = _S_HEADER.pack(
        b"RMGR",
        FORMAT_VERSION,
        SMASH64_FAMILY_VERSION,
        0,
        _fixed_utf8("smash64", 16),
        _fixed_utf8(meta.get("good_name") or DEFAULT_GOOD_NAME, 64),
        _fixed_utf8(meta.get("client_name") or DEFAULT_CLIENT_NAME, 32),
        int(meta.get("recorded_at_ms", 0)),
        len(raw),
        len(comp),
    )
    return hdr + comp


def write_rmgr(path, match, meta=None):
    data = serialize_rmgr(match, meta)
    with open(path, "wb") as f:
        f.write(data)
    return data
