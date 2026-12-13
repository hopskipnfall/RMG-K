"""Builds small synthetic .rmgr files (format version 6, smash64) for tests."""

import struct
import zlib

SIZES = {0x02: 132, 0x03: 9, 0x04: 71, 0x05: 5, 0x08: 76, 0x09: 4}


def build_rmgr(frames=7200, stage=6, game_type=2, stock_setting=3, item_frequency=0,
               time_limit=3, characters=(1, 2), hit_every=100, end_reason=1,
               good_name="Nintendo All-Star! Dairantou Smash Brothers (J) [!]",
               slot_types=None, neutral=False, extra_event=False,
               scene_seed=None, scene_seed_valid=True, scene_seed_draws=3, scene_seed_prev=None,
               sd_events=None, combat_start=0, diverge_at=None, diverge_dx=0.0,
               pre_combat_attack_port=None):
    """scene_seed=None writes a familyVersion 2 style 76-byte MatchSettings;
    an int writes the 87-byte familyVersion 3 layout (valid flag per
    scene_seed_valid)."""
    ports = list(range(len(characters)))
    slot_types = slot_types or [0 if p in ports else 2 for p in range(4)]
    chars4 = list(characters) + [28] * (4 - len(characters))
    ev = bytearray()
    sizes = dict(SIZES)
    settings_size = 76 if scene_seed is None else 87
    sizes[0x08] = settings_size
    if scene_seed is not None:
        sizes[0x0C] = 8  # RngSeed (familyVersion 3)
    if extra_event:
        sizes[0x20] = 6
    ev += bytes([0x01, len(sizes)])
    for code, size in sizes.items():
        ev += struct.pack("<BH", code, size)
    ev += bytes([0x02]) + b"\0" * 128 + bytes(slot_types)
    settings = bytearray(settings_size)
    settings[0:8] = bytes([stage, game_type, stock_setting, time_limit, 100,
                           item_frequency, 0, 0])
    settings[8:12] = bytes(chars4)
    settings[0x14:0x18] = bytes([0, 1, 2, 3])
    struct.pack_into("<i", settings, 0x20, 12345)
    if scene_seed is not None:
        struct.pack_into("<i", settings, 0x4C, scene_seed)
        settings[0x50] = 1 if scene_seed_valid else 0
        struct.pack_into("<H", settings, 0x51, scene_seed_draws)
        struct.pack_into("<i", settings, 0x53, scene_seed if scene_seed_prev is None else scene_seed_prev)
    ev += bytes([0x08]) + bytes(settings)
    damage = {p: 0 for p in ports}
    stocks = {p: stock_setting for p in ports}
    hurt = {p: 0 for p in ports}
    ko_at = {}   # port -> frame its stock is lost (a KO comes after the hit)
    sd_map = {}
    for sd_port, sd_frame in (sd_events or ()):
        sd_map.setdefault(sd_frame, []).append(sd_port)
    for f in range(frames):
        if extra_event and f == 10:
            ev += bytes([0x20]) + b"\1" * 6
        for p in sd_map.get(f, ()):
            if stocks[p] > 0:
                stocks[p] -= 1
                damage[p] = 0
        for p, at in list(ko_at.items()):
            if f == at:
                stocks[p] -= 1
                damage[p] = 0
                del ko_at[p]
        if hit_every and f >= combat_start and f and f % hit_every == 0:
            victim = (f // hit_every) % len(ports)
            damage[victim] += 12
            hurt[victim] = 20
            if damage[victim] > 150 and stocks[victim] > 0 and victim not in ko_at:
                ko_at[victim] = f + 10
        for p in ports:
            btn = 0 if neutral else (1 if (f // 7 + p) % 2 else 0x8000)
            sx = 0 if neutral else ((f * 3 + p * 40) % 120) - 60
            ev += bytes([0x03]) + struct.pack("<iBHbb", f, p, btn, sx, 0)
            x = 0.0 if neutral else float(((f * 5 + p * 900) % 6000) - 3000)
            if diverge_at is not None and f >= diverge_at and p == 0:
                x += diverge_dx
            st = bytearray(71)
            st[0:4] = struct.pack("<i", f)
            st[4] = p
            st[5] = chars4[p]
            action = 0x26 if hurt[p] else 0x0A
            if pre_combat_attack_port == p and f < combat_start and f % 20 == 5:
                action = 0x0BE  # AS_ATTACK_FIRST
            struct.pack_into("<H", st, 6, action)
            struct.pack_into("<ff", st, 8, x, 0.0)
            struct.pack_into("<i", st, 0x10, 1)
            struct.pack_into("<I", st, 0x1C, damage[p])
            struct.pack_into("<b", st, 0x20, stocks[p])
            struct.pack_into("<H", st, 0x24, hurt[p])
            ev += bytes([0x04]) + bytes(st)
        if scene_seed is not None and f in (0, 5):
            ev += bytes([0x0C]) + struct.pack("<ii", f, 1000 + f)
        for p in ports:
            if hurt[p]:
                hurt[p] -= 1
    if end_reason == 1 and game_type != 1:
        stocks[ports[-1]] = -1  # a stock match ends with one side eliminated
    ev += bytes([0x05]) + struct.pack("<iB", frames - 1, end_reason)
    ev += bytes([0x09]) + struct.pack("<4b", *[stocks.get(p, -1) for p in range(4)])
    comp = zlib.compress(bytes(ev), 6)
    hdr = bytearray(136)
    hdr[0:4] = b"RMGR"
    hdr[4] = 6
    struct.pack_into("<H", hdr, 5, 2 if scene_seed is None else 3)
    hdr[8:8 + 7] = b"smash64"
    name = good_name.encode()
    hdr[0x18:0x18 + len(name)] = name
    hdr[0x58:0x58 + 9] = b"test-0.0\0"[:9]
    struct.pack_into("<QII", hdr, 0x78, 1700000000000, len(ev), len(comp))
    return bytes(hdr) + comp
