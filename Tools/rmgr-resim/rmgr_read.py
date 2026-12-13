"""Full-fidelity .rmgr reader (format version 5/6/7, smash64 family v1..v7) for rmgr-resim.

Reads every StateFrame field, MatchSettings (including Remix toggles, v3 sceneSeed,
v5 sceneFrameCounter/itemToggles, v6 backupErrorFlags), ItemUpdate (including v7
scale and holderPort), StageHazardUpdate, RngSeed (0x0C), v4 countdown/PauseFrame (0x0D),
and SessionSettings (including v7 gfxPlugin/rspPlugin/frameBufferEmulation).
Event sizes always come from the file's own EventPayloads event.
"""
import struct
import zlib

HEADER_SIZE_V6 = 136
HEADER_SIZE_V7 = 152
HEADER_SIZE = HEADER_SIZE_V6
ITEM_NOT_HELD = 0xFF

# (name, offset, struct fmt) - see docs/RMGR_SPEC.md 5.2
STATE_FIELDS = (
    ("frame", 0x00, "<i"), ("port", 0x04, "<B"), ("char", 0x05, "<B"),
    ("action", 0x06, "<H"),
    ("x", 0x08, "<f"), ("y", 0x0C, "<f"), ("facing", 0x10, "<i"),
    ("vx", 0x14, "<f"), ("vy", 0x18, "<f"), ("damage", 0x1C, "<I"),
    ("stocks", 0x20, "<b"), ("jumps", 0x21, "<B"), ("grounded", 0x22, "<B"),
    ("hurtbox", 0x23, "<B"), ("hitstun", 0x24, "<H"),
    ("action_frame", 0x26, "<I"), ("combo_hits", 0x2A, "<I"),
    ("combo_damage", 0x2E, "<I"), ("scale_x", 0x32, "<f"),
    ("scale_y", 0x36, "<f"), ("char_specific", 0x3A, "<i"),
    ("shield", 0x3E, "<i"), ("special_hit", 0x42, "<B"),
    ("kb_resist", 0x43, "<f"),
)
STATE_NAMES = tuple(f[0] for f in STATE_FIELDS)
_STATE_ST = tuple((n, o, struct.Struct(f)) for n, o, f in STATE_FIELDS)

SETTINGS_U8 = (
    ("stage", 0x00), ("game_type", 0x01), ("stock_setting", 0x02),
    ("time_limit", 0x03), ("damage_ratio", 0x04), ("item_frequency", 0x05),
    ("teams", 0x06), ("handicap_mode", 0x07), ("team_attack", 0x4B),
)
SETTINGS_ARR = (
    ("characters", 0x08), ("costumes", 0x0C), ("team_color", 0x10),
    ("port_team", 0x14), ("port_handicap", 0x18), ("port_cpu_level", 0x1C),
)
TOGGLE_NAMES = (
    "hitstun", "hitlag", "di", "japanese_sounds", "japanese_stun_sleep", "momentum_slide",
    "shield_stun", "z_cancel", "punish_failed_z_cancel", "improved_ai", "tripping", "rage",
    "footstool_jumping", "air_dodging", "jab_locking", "edge_c_jumping", "perfect_shielding",
    "parrying", "spot_dodging", "fast_fall_aerials", "ledge_trumping", "wall_teching",
    "charge_smashes", "item_containers", "game_speed", "special_zoom", "blastzone_warp",
    "single_button_mode", "all_items_r_drop_aerial", "move_staling", "stopwatch_item",
    "stage_select_layout", "hazard_mode", "whispy_mode", "saffron_pokemon_rate",
    "pokemon_announcer", "dragon_king_hud", "camera_mode", "yoshi_island_cloud_anims",
)
TOGGLE_OFF = 0x24


class Match:
    def __init__(self):
        self.path = None
        self.version = 0
        self.family_version = 0
        self.file_id = None         # 16-byte UUID (bytes) in container v7, None in v5/v6
        self.client_name = ""
        self.good_name = ""
        self.player_names = ["", "", "", ""]
        self.slot_types = [2, 2, 2, 2]
        self.session_settings = {}
        self.save_data = {}         # kind (0=EEPROM, 1=SRAM, 2=FlashRAM, ...) -> bytes (cartridge byte order)
        self.has_save_data_event = False
        self.remix_settings = {}    # kind (0=Toggles, 1=VS CSS Debug, 2=Mode globals) -> list[int] of u32
        self.remix_settings_capture_source = {}  # kind -> captureSource u8 (0 = 0x16 switch, 1 = file-open fallback)
        self.remix_settings_malformed = set()    # kinds whose chunk group violated RMGR_SPEC 5.8
        self.has_remix_settings_event = False
        self.settings = {}
        self.inputs = {}            # port -> list of (frame, buttons, sx, sy) for frame >= 0
        self.countdown_inputs = {}  # frame (<0) -> {port: (buttons, sx, sy)}
        self.states = {}            # port -> list of tuples in STATE_NAMES order for frame >= 0
        self.countdown_states = {}  # frame (<0) -> {port: tuple}
        self.pauses = {}            # frame -> {pauseIndex: {port: (buttons, sx, sy, pausingPort)}}
        self.rng_seeds = []         # list of (frame, seed_u32)
        self.items = {}             # frame -> list of (addr, linkid, kind, x, y, z, sx, sy, holder_port)
        self.hazards = {}           # frame -> flags
        self.final_frame = None
        self.end_reason = None
        self.placements = None

    def seated(self):
        return [p for p in range(4) if self.slot_types[p] != 2]


def _cstr(b):
    return bytes(b).split(b"\0", 1)[0].decode("utf-8", "replace")


def parse(data, path=None):
    if data[:4] != b"RMGR" or data[4] not in (5, 6, 7):
        raise ValueError("not a v5/v6/v7 .rmgr")
    m = Match()
    m.path = path
    m.version = data[4]
    m.good_name = _cstr(data[0x18:0x58])
    if data[4] >= 6:
        hsize = HEADER_SIZE_V7 if data[4] >= 7 else HEADER_SIZE_V6
        m.family_version = struct.unpack_from("<H", data, 0x05)[0]
        m.client_name = _cstr(data[0x58:0x78])
        ulen, clen = struct.unpack_from("<II", data, 0x80)
        if data[4] >= 7:
            m.file_id = bytes(data[0x88:0x98])
    else:  # v5: 108-byte header, u32 schema version at 0x58, time at 0x5C
        hsize = 108
        m.family_version = 0
        ulen, clen = struct.unpack_from("<II", data, 0x64)
    ev = zlib.decompress(data[hsize:hsize + clen])
    assert len(ev) == ulen
    assert ev[0] == 1
    pos = 2
    sizes = {}
    for _ in range(ev[1]):
        code, size = struct.unpack_from("<BH", ev, pos)
        sizes[code] = size
        pos += 3
    n = len(ev)
    m.has_save_data_event = (0x0E in sizes)
    m.has_remix_settings_event = (0x0F in sizes)
    ssz = sizes.get(4, 0)
    sfields = [(nm, o, st) for nm, o, st in _STATE_ST if o + st.size <= ssz]
    # Reassemble SaveData (0x0E) groups per RMGR_SPEC.md 4.6: consecutive chunks
    # for the same (frame, kind) in ascending offset (step 256), or 1 all-zero
    # chunk when totalSize == 0. Earliest valid group per kind applies at match start.
    save_groups = {}      # kind -> list of (frame, bytes_or_None)
    cur_save = None       # (frame, kind, total_size, next_offset, buf, valid)
    # Reassemble RemixSettings (0x0F) groups: consecutive chunks per kind in
    # ascending offset (step 64 u32s) with identical captureSource and
    # totalCount and zero reserved bytes; totalCount == 0 is 1 all-zero chunk.
    remix_groups = {}     # kind -> (list[int], cap_src) or None (malformed)
    cur_remix = None      # [kind, cap_src, total_count, next_offset, vals, valid]

    def _finish_save_group():
        nonlocal cur_save
        if cur_save is None:
            return
        frame, kind, total_size, next_off, buf, valid = cur_save
        exp_chunks = 1 if total_size == 0 else (total_size + 255) // 256
        if valid and next_off == exp_chunks * 256:
            save_groups.setdefault(kind, []).append((frame, bytes(buf[:total_size])))
        else:
            save_groups.setdefault(kind, []).append((frame, None))
        cur_save = None

    def _finish_remix_group():
        nonlocal cur_remix
        if cur_remix is None:
            return
        kind, cap_src, total_count, next_off, vals, valid = cur_remix
        exp_chunks = 1 if total_count == 0 else (total_count + 63) // 64
        ok = valid and next_off == exp_chunks * 64
        if kind in remix_groups:
            remix_groups[kind] = None  # duplicate non-consecutive group -> invalid
        else:
            remix_groups[kind] = (vals[:total_count], cap_src) if ok else None
        cur_remix = None

    while pos < n:
        code = ev[pos]
        size = sizes[code]
        pos += 1
        if code != 0x0E and cur_save is not None:
            _finish_save_group()
        if code != 0x0F and cur_remix is not None:
            _finish_remix_group()
        if code == 3:
            frame, port, buttons, sx, sy = struct.unpack_from("<iBHbb", ev, pos)
            if frame < 0:
                m.countdown_inputs.setdefault(frame, {})[port] = (buttons, sx, sy)
            else:
                m.inputs.setdefault(port, []).append((frame, buttons, sx, sy))
        elif code == 4:
            rec = {nm: st.unpack_from(ev, pos + o)[0] for nm, o, st in sfields}
            port = rec["port"]
            tup = tuple(rec.get(nm, 0) for nm in STATE_NAMES)
            if rec["frame"] < 0:
                m.countdown_states.setdefault(rec["frame"], {})[port] = tup
            else:
                m.states.setdefault(port, []).append(tup)
        elif code == 2:
            for p in range(4):
                m.player_names[p] = _cstr(ev[pos + p * 32:pos + p * 32 + 32])
            m.slot_types = list(ev[pos + 0x80:pos + 0x84])
        elif code == 8:
            s = {nm: (ev[pos + o] if o < size else 0) for nm, o in SETTINGS_U8}
            for nm, o in SETTINGS_ARR:
                s[nm] = list(ev[pos + o:pos + o + 4])
            s["rng_seed"] = struct.unpack_from("<i", ev, pos + 0x20)[0]
            s["toggles"] = [ev[pos + TOGGLE_OFF + i] if TOGGLE_OFF + i < size else 0
                            for i in range(len(TOGGLE_NAMES))]
            if size >= 0x51:
                s["scene_seed"] = struct.unpack_from("<i", ev, pos + 0x4C)[0]
                s["scene_seed_valid"] = ev[pos + 0x50]
            if size >= 0x57:
                s["scene_seed_draws"] = struct.unpack_from("<H", ev, pos + 0x51)[0]
                s["scene_seed_prev"] = struct.unpack_from("<i", ev, pos + 0x53)[0]
            if size >= 0x5B:
                s["scene_frame_counter"] = struct.unpack_from("<I", ev, pos + 0x57)[0]
            if size >= 0x63:
                s["item_toggles"] = struct.unpack_from("<Q", ev, pos + 0x5B)[0]
            if size >= 0x64:
                s["backup_error_flags"] = ev[pos + 0x63]
            m.settings = s
        elif code == 6:
            f, addr, link, kind, x, y, z, sx, sy = struct.unpack_from("<iIBifffff", ev, pos)
            holder = ev[pos + 0x21] if size >= 34 else ITEM_NOT_HELD
            m.items.setdefault(f, []).append((addr, link, kind, x, y, z, sx, sy, holder))
        elif code == 7:
            f, flags = struct.unpack_from("<iB", ev, pos)
            m.hazards[f] = flags
        elif code == 5:
            m.final_frame, m.end_reason = struct.unpack_from("<iB", ev, pos)
        elif code == 9:
            m.placements = list(struct.unpack_from("<4b", ev, pos))
        elif code == 0x0A:
            cpo, denom, si, expak, stype, rand_int = struct.unpack_from("<IIiBBB", ev, pos)
            ss = {
                "count_per_op": cpo,
                "count_per_op_denom_pot": denom,
                "si_dma_duration": si,
                "expansion_pak": expak,
                "save_type": stype,
                "randomize_interrupt": rand_int,
            }
            if size >= 16:
                ss["save_source"] = ev[pos + 0x0F]
            if size >= 81:
                ss["gfx_plugin"] = _cstr(ev[pos + 0x10:pos + 0x30])
                ss["rsp_plugin"] = _cstr(ev[pos + 0x30:pos + 0x50])
                ss["frame_buffer_emulation"] = ev[pos + 0x50]
            m.session_settings = ss
        elif code == 0x0C:
            f, seed = struct.unpack_from("<iI", ev, pos)
            m.rng_seeds.append((f, seed))
        elif code == 0x0D:
            f, pidx, port, buttons, sx, sy, pport = struct.unpack_from("<iIBHbbB", ev, pos)
            m.pauses.setdefault(f, {}).setdefault(pidx, {})[port] = (buttons, sx, sy, pport)
        elif code == 0x0E:
            f, kind, total_size, offset = struct.unpack_from("<iB3xII", ev, pos)
            chunk = ev[pos + 0x10:pos + 0x10 + 256]
            if cur_save is not None and (cur_save[0] != f or cur_save[1] != kind):
                _finish_save_group()
            if cur_save is None:
                valid = (offset == 0) and (total_size > 0 or not any(chunk))
                buf = bytearray(chunk[:min(256, total_size)]) if total_size > 0 else bytearray()
                cur_save = [f, kind, total_size, 256, buf, valid]
            else:
                exp_bytes = 256 if cur_save[2] == 0 else ((cur_save[2] + 255) // 256) * 256
                if total_size != cur_save[2] or offset != cur_save[3] or cur_save[2] == 0 or offset >= exp_bytes:
                    cur_save[5] = False
                else:
                    take = min(256, max(0, total_size - offset))
                    cur_save[4].extend(chunk[:take])
                    cur_save[3] += 256
        elif code == 0x0F:
            kind, cap_src, res0, res1, total_count, offset = struct.unpack_from("<BBBBII", ev, pos)
            words = struct.unpack_from("<64I", ev, pos + 0x0C)
            if cur_remix is not None and cur_remix[0] != kind:
                _finish_remix_group()
            if cur_remix is None:
                valid = (offset == 0) and (res0 == 0 and res1 == 0) and (total_count > 0 or not any(words))
                take = min(64, total_count)
                vals = list(words[:take]) if total_count > 0 else []
                cur_remix = [kind, cap_src, total_count, 64, vals, valid]
            else:
                exp_elems = 64 if cur_remix[2] == 0 else ((cur_remix[2] + 63) // 64) * 64
                if (cap_src != cur_remix[1] or res0 != 0 or res1 != 0
                        or total_count != cur_remix[2] or offset != cur_remix[3]
                        or cur_remix[2] == 0 or offset >= exp_elems):
                    cur_remix[5] = False
                else:
                    take = min(64, max(0, total_count - offset))
                    cur_remix[4].extend(words[:take])
                    cur_remix[3] += 64
        pos += size
    _finish_save_group()
    _finish_remix_group()
    for kind, groups in save_groups.items():
        # Earliest group with frame <= 0 (or earliest overall per spec 4.6)
        le0 = [g for g in groups if g[0] <= 0]
        chosen = max(le0, key=lambda g: g[0]) if le0 else min(groups, key=lambda g: g[0])
        if chosen[1] is not None:
            m.save_data[kind] = chosen[1]
    for kind, entry in remix_groups.items():
        if entry is None:
            m.remix_settings_malformed.add(kind)
        else:
            vals, cap_src = entry
            m.remix_settings[kind] = vals
            m.remix_settings_capture_source[kind] = cap_src
    return m


def load(path):
    with open(path, "rb") as f:
        return parse(f.read(), path)
