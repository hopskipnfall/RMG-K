"""SSB64 memory readout (JP, US, and Smash Remix 2.0.1), mirroring
Source/RMG-Core/ReplayMemory.cpp and Replay::OnFrame() in Source/RMG-Core/Replay.cpp,
so a frame read here matches the sample the live C++ recorder takes.

Absolute addresses are selected via set_region("jp" | "us" | "remix");
struct-relative offsets are identical across JP, US, and Remix 2.0.1.
"""
import struct

# --- Region-dependent absolute addresses (ReplayMemory.cpp kJpAddrs/kUsAddrs) ---
REGIONS = {
    "jp": dict(
        CURRENT_SCREEN=0x800A2A90,
        MATCH_RESET_FLAG=0x800A2AA2,
        MATCH_INFO_PTR=0x800A30A8,
        RNG_SEED=0x8003BD50,
        GC_COMMON_LINKS=0x800466E0,
        WHISPY_WIND_WAIT=0x8012EFA0,   # gGRCommonStruct (0x8012EF80) + 0x20
        WHISPY_STATUS=0x8012EFA6,      # gGRCommonStruct + 0x26
        WHISPY_LR=0x8012EFAA,          # gGRCommonStruct + 0x2A
        EFGROUND_ACTOR=0x8012F668,     # EFGroundActor
        CONTROLLER_DEVICES=0x80045218, # gSYControllerDevices[4] (stride 0x0A)
        PAUSE_PLAYER=0x8012F374,       # sIFCommonBattlePausePlayer (u8, 0-3)
        BACKUP_ERROR_FLAGS=0x800A2A82, # gSCManagerBackupData.error_flags (u8)
        ITEM_FLAGS_OFF=0x2CA,          # ITStruct is_hold flag byte (JP lacks 4B reflect_stat)
        GLOBAL_FRAME_COUNTER=None,
    ),
    "us": dict(
        CURRENT_SCREEN=0x800A4AD0,
        MATCH_RESET_FLAG=0x800A4AE2,
        MATCH_INFO_PTR=0x800A50E8,
        RNG_SEED=0x8003B940,
        GC_COMMON_LINKS=0x800466F0,
        WHISPY_WIND_WAIT=0x80131410,   # gGRCommonStruct (0x801313F0) + 0x20
        WHISPY_STATUS=0x80131416,      # gGRCommonStruct + 0x26
        WHISPY_LR=0x8013141A,          # gGRCommonStruct + 0x2A
        EFGROUND_ACTOR=0x80131AD8,     # JP 0x8012F668 + 0x2470 (Hazards.asm:8429)
        CONTROLLER_DEVICES=0x80045228, # gSYControllerDevices[4] (stride 0x0A)
        PAUSE_PLAYER=0x801317E4,       # sIFCommonBattlePausePlayer (u8, 0-3)
        BACKUP_ERROR_FLAGS=0x800A4AC2, # gSCManagerBackupData.error_flags (u8)
        ITEM_FLAGS_OFF=0x2CE,          # ITStruct is_hold flag byte
        GLOBAL_FRAME_COUNTER=None,
    ),
    "remix": dict(
        CURRENT_SCREEN=0x800A4AD0,
        MATCH_RESET_FLAG=0x800A4AE2,
        MATCH_INFO_PTR=0x800A50E8,
        RNG_SEED=0x8003B940,
        GC_COMMON_LINKS=0x800466F0,
        WHISPY_WIND_WAIT=0x80131410,
        WHISPY_STATUS=0x80131416,
        WHISPY_LR=0x8013141A,
        EFGROUND_ACTOR=0x80131AD8,
        CONTROLLER_DEVICES=0x80045228,
        PAUSE_PLAYER=0x801317E4,       # TwelveCharBattle.asm:3540
        BACKUP_ERROR_FLAGS=0x800A4AC2, # gSCManagerBackupData.error_flags (u8)
        ITEM_FLAGS_OFF=0x2CE,          # ITStruct is_hold flag byte
        GLOBAL_FRAME_COUNTER=0x8003CB30,  # Global.asm:54 (used by get_random_int_safe_)
    ),
}

REGION = "jp"
CURRENT_SCREEN = REGIONS["jp"]["CURRENT_SCREEN"]
MATCH_RESET_FLAG = REGIONS["jp"]["MATCH_RESET_FLAG"]
MATCH_INFO_PTR = REGIONS["jp"]["MATCH_INFO_PTR"]
RNG_SEED = REGIONS["jp"]["RNG_SEED"]
GC_COMMON_LINKS = REGIONS["jp"]["GC_COMMON_LINKS"]
WHISPY_WIND_WAIT = REGIONS["jp"]["WHISPY_WIND_WAIT"]
WHISPY_STATUS = REGIONS["jp"]["WHISPY_STATUS"]
WHISPY_LR = REGIONS["jp"]["WHISPY_LR"]
EFGROUND_ACTOR = REGIONS["jp"]["EFGROUND_ACTOR"]
CONTROLLER_DEVICES = REGIONS["jp"]["CONTROLLER_DEVICES"]
PAUSE_PLAYER = REGIONS["jp"]["PAUSE_PLAYER"]
BACKUP_ERROR_FLAGS = REGIONS["jp"]["BACKUP_ERROR_FLAGS"]
ITEM_FLAGS_OFF = REGIONS["jp"]["ITEM_FLAGS_OFF"]
GLOBAL_FRAME_COUNTER = REGIONS["jp"]["GLOBAL_FRAME_COUNTER"]

# Smash Remix 2.0.1 only (ReplayMemory.cpp:73, 346-387; StockMode.asm; Item.asm)
ADDR_SALTY_RUNBACK = 0x8048B174
ADDR_ITEM_TOGGLES_EXT = 0x8044571C  # Item.EXTENDED_ENABLED_BITMASK (u32, bits 32+: bit 0 = Stopwatch)
ADDR_TOGGLES_BLOCK_HEAD_TABLE = 0x80469DEC  # 5 list-head pointers: remix, gameplay, music, stage, pokemon
ADDR_SRAM_REVISION = 0x80444970
STOCKMODE_TABLE = 0x8050CD40      # 4 u32s: 0 default, 1 last, 2 manual
STOCK_COUNT_TABLE = 0x8050CD50    # 4 u8s: manual starting stocks per port
REMIX_CSS_ARRAYS = (
    0x804E0808,  # 0: Shield
    0x8050ECCC,  # 1: PlayerTag
    0x80506904,  # 2: Visibility
    0x804EA154,  # 3: Skeleton
    0x80528334,  # 4: ModelDisplay
    0x8050BEAC,  # 5: InputDisplay
    0x80504F74,  # 6: Size
    0x8050CD40,  # 7: StockMode
    0x8050AB20,  # 8: Knockback
    0x8050BE9C,  # 9: InputDelay
    0x8048B178,  # 10: Handicap
    0x80453A48,  # 11: StartWith
    0x80453CA8,  # 12: TauntItem
    0x80443424,  # 13: TauntButton
    0x8058EF10,  # 14: KirbyHat
    0x80526D0C,  # 15: DpadFunctions
    0x80527410,  # 16: DpadControl
    0x80527438,  # 17: Damage
    0x805275D4,  # 18: PoisonDmg
)
REMIX_SCALAR_GLOBALS = (
    # index 0 is sramRevision (read-only schema check at ADDR_SRAM_REVISION)
    (0x804F7568, 4),  # 1: VsRemixMenu.vs_mode_flag
    (0x804F7F58, 4),  # 2: TwelveCharBattle.twelve_cb_flag
    (0x80502304, 4),  # 3: KingOfTheHill.time
    (0x80502308, 4),  # 4: KingOfTheHill.teams
    (0x8050CE6C, 4),  # 5: Stamina.TOTAL_HP
    (0x8050CD50, 1),  # 6: StockMode.stock_count_table[0]
    (0x8050CD51, 1),  # 7: StockMode.stock_count_table[1]
    (0x8050CD52, 1),  # 8: StockMode.stock_count_table[2]
    (0x8050CD53, 1),  # 9: StockMode.stock_count_table[3]
    (0x8050CD54, 1),  # 10: StockMode.previous_stock_count_table[0]
    (0x8050CD55, 1),  # 11: StockMode.previous_stock_count_table[1]
    (0x8050CD56, 1),  # 12: StockMode.previous_stock_count_table[2]
    (0x8050CD57, 1),  # 13: StockMode.previous_stock_count_table[3]
    (0x804FD228, 4),  # 14: TagTeam.stocks
    (0x80503804, 4),  # 15: Smashketball.type
    (0x80503808, 4),  # 16: Smashketball.spawn_golden
    (0x8050380C, 4),  # 17: Smashketball.winning_score
    (0x80504760, 4),  # 18: TugOfWar.stocks
    (0x80504764, 4),  # 19: TugOfWar.teams
    (0x80504788, 4),  # 20: TugOfWar.is_1v1
    (0x8048B174, 4),  # 21: GameEnd.is_salty_runback
)
REMIX_TOGGLE_ADDRS = (
    # 31 Gameplay Settings (Toggles.asm, MatchSettings 0x24..0x42)
    0x804623F8, 0x80462428, 0x80462458, 0x80462484, 0x804624BC, 0x804624F8, 0x80462530, 0x80462564,
    0x80462598, 0x804625D8, 0x8046260C, 0x80462640, 0x80462670, 0x804626AC, 0x804626E0, 0x80462714,
    0x8046274C, 0x80462788, 0x804627C0, 0x804627F8, 0x80462834, 0x8046286C, 0x804628A4, 0x804628DC,
    0x80462914, 0x80462948, 0x80462984, 0x804629C4, 0x80462A00, 0x80462A44, 0x80462A7C,
    # 8 Stage Settings (Toggles.asm, MatchSettings 0x43..0x4A)
    0x80466ED4, 0x80466F10, 0x80466F44, 0x80466F78, 0x80466FB8, 0x80466FF4, 0x8046702C, 0x80467060,
)

GOOD_NAMES = {
    "jp": "Nintendo All-Star! Dairantou Smash Brothers (J) [!]",
    "us": "Super Smash Bros. (U) [!]",
    "remix": "SmashRemix2.0.1",
}

SCREEN_VS_MATCH = 0x16

MI_STAGE_ID, MI_TEAMS, MI_GAME_TYPE = 0x01, 0x02, 0x03
MI_PL_COUNT, MI_CP_COUNT = 0x04, 0x05
MI_TIME_LIMIT, MI_STOCK_COUNT, MI_HANDICAP_MODE, MI_TEAM_ATTACK = 0x06, 0x07, 0x08, 0x09
MI_DAMAGE_RATIO, MI_ITEM_TOGGLES, MI_GAME_STATUS, MI_ITEM_FREQ = 0x0B, 0x0C, 0x11, 0x1C
MI_PORT_BASE, MI_PORT_STRIDE = 0x20, 0x74

PORT_CPU_LEVEL, PORT_HANDICAP = 0x00, 0x01
PORT_SLOT_TYPE, PORT_CHAR, PORT_TEAM_ID, PORT_TEAM = 0x02, 0x03, 0x04, 0x05
PORT_COSTUME, PORT_TEAM_COLOR, PORT_TAG = 0x06, 0x08, 0x0A
PORT_STOCKS, PORT_COMBO_DAMAGE, PORT_COMBO_HITS, PORT_PLAYER_OBJ = 0x0B, 0x50, 0x54, 0x58

PS_ACTION_FRAME, PS_ACTION_STATE, PS_DAMAGE, PS_FACING = 0x1C, 0x24, 0x2C, 0x44
PS_VX, PS_VY, PS_POS_PTR, PS_JUMPS_USED, PS_ATTR_PTR = 0x48, 0x4C, 0x78, 0x148, 0x9C8
PS_KINETIC, PS_BUTTONS, PS_STICK_X, PS_STICK_Y = 0x14C, 0x1BC, 0x1C2, 0x1C3
PS_HURTBOX, PS_HITSTUN, PS_HANDICAP, PS_CPU_LEVEL = 0x5BB, 0xB1A, 0x12, 0x13
PS_HITSTUN_FLAGS, PS_KNOCKBACK = 0x18C, 0x7EC
PS_TOP_JOINT, PS_PASSIVE, PS_SHIELD, PS_SPECIAL_HIT, PS_KB_RESIST = 0x8E8, 0xADC, 0x34, 0x5AF, 0x7E8
FT_ATTR_MAX_JUMPS = 0x64
DOBJ_CHILD, DOBJ_X, DOBJ_Y, DOBJ_Z, DOBJ_SX, DOBJ_SY = 0x10, 0x1C, 0x20, 0x24, 0x40, 0x44
IT_PLAYER = 0x15
IT_IS_HOLD_MASK = 0x40
ITEM_NOT_HELD = 0xFF

SY_CONTROLLER_STRIDE = 0x0A
SY_CONTROLLER_BUTTON_HOLD = 0x00
SY_CONTROLLER_STICK_X = 0x08
SY_CONTROLLER_STICK_Y = 0x09

_F = struct.Struct("<f")
_I = struct.Struct("<I")

STATE_FIELDS = ("char", "action", "x", "y", "facing", "vx", "vy", "damage", "stocks",
                "jumps", "grounded", "hurtbox", "hitstun", "action_frame", "combo_hits",
                "combo_damage", "scale_x", "scale_y", "char_specific", "shield",
                "special_hit", "kb_resist")


def set_region(name):
    """Rebind the module's absolute addresses (every caller reads ssb.NAME)."""
    global REGION
    if name not in REGIONS:
        raise ValueError("unknown region %r (expected one of %s)" % (name, sorted(REGIONS)))
    REGION = name
    globals().update(REGIONS[name])


def detect_region(good_name=None, rom_path=None):
    """Infer 'jp' | 'us' | 'remix' from an .rmgr goodName or ROM filename."""
    for s in (good_name or "", rom_path or ""):
        low = s.lower()
        if "remix" in low:
            return "remix"
        if "(j)" in low or "japan" in low or "dairantou" in low or "19xxtej" in low:
            return "jp"
        if "(u)" in low or "usa" in low or "19xx te" in low:
            return "us"
    return "jp"


def lcg(seed):
    return (seed * 214013 + 2531011) & 0xFFFFFFFF


def lcg_steps(old, new, limit=200):
    """Number of LCG steps taking old -> new (None when more than limit)."""
    s = old & 0xFFFFFFFF
    new &= 0xFFFFFFFF
    for k in range(1, limit + 1):
        s = lcg(s)
        if s == new:
            return k
    return None


class Mem:
    """Word-array view of RDRAM (host-endian words holding big-endian values)."""

    def __init__(self, words):
        self.w = words

    def r32(self, a):
        return self.w[(a & 0x7FFFFF) >> 2]

    def r16(self, a):
        return (self.w[(a & 0x7FFFFF) >> 2] >> (16 - 8 * (a & 2))) & 0xFFFF

    def r8(self, a):
        return (self.w[(a & 0x7FFFFF) >> 2] >> (24 - 8 * (a & 3))) & 0xFF

    def rf(self, a):
        return _F.unpack(_I.pack(self.w[(a & 0x7FFFFF) >> 2]))[0]

    def w32(self, a, v):
        self.w[(a & 0x7FFFFF) >> 2] = v & 0xFFFFFFFF

    def w8(self, a, v):
        i = (a & 0x7FFFFF) >> 2
        sh = 24 - 8 * (a & 3)
        self.w[i] = (self.w[i] & ~(0xFF << sh) & 0xFFFFFFFF) | ((v & 0xFF) << sh)

    def w16(self, a, v):
        i = (a & 0x7FFFFF) >> 2
        sh = 16 - 8 * (a & 2)
        self.w[i] = (self.w[i] & ~(0xFFFF << sh) & 0xFFFFFFFF) | ((v & 0xFFFF) << sh)


def valid_ptr(p):
    return 0x80000000 <= p < 0x80800000


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


def s8(v):
    return v - 256 if v & 0x80 else v


def read_controller_device(m, port):
    """Reads gSYControllerDevices[port]: raw (buttons, stickX, stickY)."""
    base = CONTROLLER_DEVICES + port * SY_CONTROLLER_STRIDE
    return (
        m.r16(base + SY_CONTROLLER_BUTTON_HOLD),
        s8(m.r8(base + SY_CONTROLLER_STICK_X)),
        s8(m.r8(base + SY_CONTROLLER_STICK_Y)),
    )


def read_pausing_port(m):
    return m.r8(PAUSE_PLAYER)


def read_toggles(m):
    if REGION != "remix":
        return []
    return [m.r32(a) & 0xFF for a in REMIX_TOGGLE_ADDRS]


def write_toggles(m, toggles):
    if REGION != "remix":
        return
    for addr, v in zip(REMIX_TOGGLE_ADDRS, toggles):
        m.w32(addr, v & 0xFF)


def write_remix_settings(m, remix_settings, require_complete=False, capture_sources=None,
                         allow_fallback=False, malformed=None):
    """Apply fv5 RemixSettings (0x0F) kinds 0 (Toggles.asm walk), 1 (VS CSS debug menu),
    and 2 (scalar Remix mode/match globals) to Smash Remix 2.0.1 RDRAM.

    Validates malformed groups, captureSource, sramRevision, and every kind's
    element count (including the live Toggles.asm walked entry count) BEFORE
    writing anything, failing loudly on any mismatch per RMGR_SPEC 5.8."""
    if REGION != "remix":
        return
    malformed = set(malformed or ())
    capture_sources = dict(capture_sources or {})
    if not remix_settings and not require_complete and not malformed:
        return

    bad_known = sorted(k for k in (0, 1, 2) if k in malformed)
    if bad_known:
        raise RuntimeError("RemixSettings malformed group(s): %s" % (bad_known,))

    if require_complete:
        for req_k in (2, 0, 1):
            if req_k not in remix_settings:
                raise RuntimeError("RemixSettings missing required kind %d" % req_k)

    # Check captureSource (0 = 0x16 switch, 1 = file-open fallback)
    for k in (0, 1, 2):
        cs = capture_sources.get(k, 0)
        if cs != 0:
            msg = ("RemixSettings kind %d has captureSource=%d (file-open fallback; "
                   "battle init may have mutated values)" % (k, cs))
            if not allow_fallback:
                raise RuntimeError(msg + " — pass --allow-remix-fallback to replay anyway")
            import sys
            print("WARNING:", msg, file=sys.stderr, flush=True)

    # 1. Validate kind 2 sramRevision and count before writing any kind.
    if 2 in remix_settings:
        vals2 = remix_settings[2]
        expected_k2 = len(REMIX_SCALAR_GLOBALS) + 1  # index 0 is sramRevision
        if len(vals2) != expected_k2:
            raise RuntimeError(
                "RemixSettings kind 2 count mismatch: file=%d expected=%d"
                % (len(vals2), expected_k2)
            )
        live_rev = m.r32(ADDR_SRAM_REVISION)
        if vals2[0] != live_rev:
            raise RuntimeError(
                "RemixSettings sramRevision mismatch: file=0x%08x rom=0x%08x"
                % (vals2[0], live_rev)
            )

    # 2. Walk kind 0 target addresses first and validate walked count == totalCount.
    k0_addrs = None
    if 0 in remix_settings:
        vals0 = remix_settings[0]
        if len(vals0) == 0:
            raise RuntimeError("RemixSettings kind 0 has totalCount == 0 (invalid/unknown toggle list)")
        k0_addrs = []
        steps = 0
        for head_idx in range(5):
            node = m.r32(ADDR_TOGGLES_BLOCK_HEAD_TABLE + head_idx * 4)
            while node != 0:
                if not valid_ptr(node) or (node & 3) != 0:
                    raise RuntimeError(
                        "RemixSettings kind 0 walk hit invalid node pointer 0x%08x in list %d"
                        % (node, head_idx)
                    )
                if steps >= 4096:
                    raise RuntimeError(
                        "RemixSettings kind 0 walk exceeded 4096-node cycle cap in list %d"
                        % head_idx
                    )
                steps += 1
                typ = m.r32(node)
                nxt = m.r32(node + 0x1C)
                if typ != 0 and typ != 11:  # skip TITLE (0) and INPUT (11)
                    k0_addrs.append(node + 0x04)
                node = nxt
        if len(k0_addrs) != len(vals0):
            raise RuntimeError(
                "RemixSettings kind 0 count mismatch: file=%d walked=%d"
                % (len(vals0), len(k0_addrs))
            )

    # 3. Validate kind 1 count.
    if 1 in remix_settings:
        vals1 = remix_settings[1]
        expected_k1 = len(REMIX_CSS_ARRAYS) * 4
        if len(vals1) != expected_k1:
            raise RuntimeError(
                "RemixSettings kind 1 count mismatch: file=%d expected=%d"
                % (len(vals1), expected_k1)
            )

    # All validation passed — perform write-backs.
    if k0_addrs is not None:
        for addr, val in zip(k0_addrs, remix_settings[0]):
            m.w32(addr, val)
    if 1 in remix_settings:
        vals1 = remix_settings[1]
        for i, base_addr in enumerate(REMIX_CSS_ARRAYS):
            for port in range(4):
                m.w32(base_addr + port * 4, vals1[i * 4 + port])
    if 2 in remix_settings:
        vals2 = remix_settings[2]
        # index 0 is sramRevision (verify-only, never written back)
        for i, (addr, width) in enumerate(REMIX_SCALAR_GLOBALS, start=1):
            if width == 1:
                m.w8(addr, vals2[i] & 0xFF)
            else:
                m.w32(addr, vals2[i])


def read_frame_counter(m):
    if GLOBAL_FRAME_COUNTER is None:
        return None
    return m.r32(GLOBAL_FRAME_COUNTER)


def read_match_info(m):
    p = m.r32(MATCH_INFO_PTR)
    if not valid_ptr(p):
        return None
    return {
        "ptr": p, "stage": m.r8(p + MI_STAGE_ID), "game_type": m.r8(p + MI_GAME_TYPE),
        "time_limit": m.r8(p + MI_TIME_LIMIT), "stock_setting": m.r8(p + MI_STOCK_COUNT),
        "damage_ratio": m.r8(p + MI_DAMAGE_RATIO), "item_frequency": m.r8(p + MI_ITEM_FREQ),
        "status": m.r8(p + MI_GAME_STATUS), "was_reset": m.r8(MATCH_RESET_FLAG) != 0,
        "teams": m.r8(p + MI_TEAMS) != 0, "handicap_mode": m.r8(p + MI_HANDICAP_MODE),
        "team_attack": m.r8(p + MI_TEAM_ATTACK) != 0,
        "seed": s32(m.r32(RNG_SEED)),
    }


def read_port_info(m, mp, port):
    base = mp + MI_PORT_BASE + port * MI_PORT_STRIDE
    slot = m.r8(base + PORT_SLOT_TYPE)
    return {
        "slot": slot, "seated": slot != 2, "char": m.r8(base + PORT_CHAR),
        "costume": m.r8(base + PORT_COSTUME), "team": m.r8(base + PORT_TEAM),
        "team_color": m.r8(base + PORT_TEAM_COLOR),
        "stocks": s8(m.r8(base + PORT_STOCKS)),
        "combo_damage": m.r32(base + PORT_COMBO_DAMAGE),
        "combo_hits": m.r32(base + PORT_COMBO_HITS),
    }


def read_player(m, mp, port, mask_hitstun=False):
    """Returns None if the player struct isn't reachable (ReadPortPlayerState)."""
    base = mp + MI_PORT_BASE + port * MI_PORT_STRIDE
    pobj = m.r32(base + PORT_PLAYER_OBJ)
    if not valid_ptr(pobj):
        return None
    ps = m.r32(pobj + 0x84)
    if not valid_ptr(ps):
        return None
    hitstun = m.r16(ps + PS_HITSTUN)
    if mask_hitstun:
        in_hs = (m.r32(ps + PS_HITSTUN_FLAGS) & 1) != 0 or m.r32(ps + PS_KNOCKBACK) != 0
        if not in_hs:
            hitstun = 0
    d = {
        "action": m.r32(ps + PS_ACTION_STATE) & 0xFFFF,
        "action_frame": m.r32(ps + PS_ACTION_FRAME),
        "facing": s32(m.r32(ps + PS_FACING)),
        "vx": m.rf(ps + PS_VX), "vy": m.rf(ps + PS_VY),
        "grounded": m.r32(ps + PS_KINETIC) & 0xFF,
        "buttons": m.r16(ps + PS_BUTTONS), "sx": s8(m.r8(ps + PS_STICK_X)),
        "sy": s8(m.r8(ps + PS_STICK_Y)),
        "hurtbox": m.r8(ps + PS_HURTBOX), "hitstun": hitstun,
        "damage": m.r32(ps + PS_DAMAGE), "handicap": m.r8(ps + PS_HANDICAP),
        "cpu_level": m.r8(ps + PS_CPU_LEVEL),
        "char_specific": s32(m.r32(ps + PS_PASSIVE)), "shield": s32(m.r32(ps + PS_SHIELD)),
        "special_hit": m.r8(ps + PS_SPECIAL_HIT), "kb_resist": m.rf(ps + PS_KB_RESIST),
        "scale_x": 0.0, "scale_y": 0.0, "x": 0.0, "y": 0.0, "jumps": 0, "ps": ps,
    }
    tj = m.r32(ps + PS_TOP_JOINT)
    if valid_ptr(tj):
        d["scale_x"] = m.rf(tj + DOBJ_SX)
        d["scale_y"] = m.rf(tj + DOBJ_SY)
    pp = m.r32(ps + PS_POS_PTR)
    if valid_ptr(pp):
        d["x"] = m.rf(pp)
        d["y"] = m.rf(pp + 4)
    used = m.r8(ps + PS_JUMPS_USED)
    ap = m.r32(ps + PS_ATTR_PTR)
    if valid_ptr(ap):
        d["jumps"] = max(0, min(255, s32(m.r32(ap + FT_ATTR_MAX_JUMPS)) - used))
    return d


def read_items(m, include_held=False):
    out = []
    for link in (4, 5):
        cur = m.r32(GC_COMMON_LINKS + link * 4)
        for _ in range(32):
            if not valid_ptr(cur):
                break
            nxt = m.r32(cur + 4)
            if m.r8(cur + 0x0C) == link:
                ud = m.r32(cur + 0x84)
                dobj = m.r32(cur + 0x74)
                if valid_ptr(dobj):
                    x, y, z = m.rf(dobj + DOBJ_X), m.rf(dobj + DOBJ_Y), m.rf(dobj + DOBJ_Z)
                    sx, sy = m.rf(dobj + DOBJ_SX), m.rf(dobj + DOBJ_SY)
                    if not include_held:
                        held = link == 4 and abs(x) < 10 and abs(y) < 10 and abs(z) < 10
                        if not held:
                            kind = s32(m.r32(ud + 0x0C)) if valid_ptr(ud) else 0
                            out.append((cur, link, kind, x, y, z, sx, sy, ITEM_NOT_HELD))
                    else:
                        kind = 0
                        holder = ITEM_NOT_HELD
                        if valid_ptr(ud):
                            kind = s32(m.r32(ud + 0x0C))
                            if link == 4:
                                flags = m.r8(ud + ITEM_FLAGS_OFF)
                                player = m.r8(ud + IT_PLAYER)
                                if (flags & IT_IS_HOLD_MASK) != 0 and player < 4:
                                    holder = player
                                    child = m.r32(dobj + DOBJ_CHILD)
                                    if valid_ptr(child):
                                        sx, sy = m.rf(child + DOBJ_SX), m.rf(child + DOBJ_SY)
                        out.append((cur, link, kind, x, y, z, sx, sy, holder))
            cur = nxt
    return out


def read_stage_timers(m):
    """Stage-init state drawn before the recorder captures rngSeed (Dream Land):
    whispy_wind_wait, whispy_blink_wait, background-actor make_wait, effect_id, make_queue, lr."""
    a = EFGROUND_ACTOR
    return (m.r16(WHISPY_WIND_WAIT), m.r16(WHISPY_WIND_WAIT + 4), m.r32(a), m.r16(a + 4), m.r16(a + 6), m.r32(a + 0x10))


def write_stage_timers(m, t):
    a = EFGROUND_ACTOR
    m.w16(WHISPY_WIND_WAIT, t[0])
    m.w16(WHISPY_WIND_WAIT + 4, t[1])
    if len(t) > 2:
        m.w32(a, t[2])
        m.w16(a + 4, t[3])
        m.w16(a + 6, t[4])
        m.w32(a + 0x10, t[5])


def read_hazards(m, stage):
    if stage == 0x06:
        blowing = m.r8(WHISPY_STATUS) == 4
        return (1 if blowing else 0) | (2 if blowing and m.r8(WHISPY_LR) != 0 else 0)
    return 0


def has_all_valid_seated_fighters(m, mp):
    any_seated = False
    for port in range(4):
        pi = read_port_info(m, mp, port)
        if not pi["seated"]:
            continue
        any_seated = True
        if read_player(m, mp, port) is None:
            return False
    return any_seated


class Recorder:
    """The Replay::OnFrame() state machine. Call on_frame() from every frame callback.

    When v4=True, mirrors familyVersion 4 semantics:
      - records countdown frames (game_status == 0 once all seated fighters exist)
      - records raw gSYControllerDevices[port] input on countdown frames and frame 0
      - records PauseFrame events on game_status in (2, 3) with pausingPort
      - records per-frame RngSeed changes in cur["rng_seeds"]
    """

    def __init__(self, mem, hooks=None, v4=False, v5=False, v6=False, v7=False):
        self.m = mem
        self.state = "waiting"
        self.matches = []
        self.cur = None
        self.hooks = hooks or {}
        self.cb_index = 0
        self.prev_salty = False
        self.v4 = v4
        self.v5 = v5
        self.v6 = v6
        self.v7 = v7

    def _open(self, mi, cbn):
        m = self.m
        mp = mi["ptr"]
        ports = [read_port_info(m, mp, p) for p in range(4)]
        players = [read_player(m, mp, p) for p in range(4)]
        s = {
            "stage": mi["stage"], "game_type": mi["game_type"], "stock_setting": mi["stock_setting"],
            "time_limit": mi["time_limit"], "damage_ratio": mi["damage_ratio"],
            "item_frequency": mi["item_frequency"], "teams": int(mi["teams"]),
            "handicap_mode": mi["handicap_mode"], "team_attack": int(mi["team_attack"]),
            "rng_seed": mi["seed"],
            "characters": [p["char"] for p in ports], "costumes": [p["costume"] for p in ports],
            "team_color": [p["team_color"] for p in ports], "port_team": [p["team"] for p in ports],
            "port_handicap": [pl["handicap"] if pl else 0 for pl in players],
            "port_cpu_level": [pl["cpu_level"] if pl else 0 for pl in players],
            "slot_types": [p["slot"] for p in ports],
            "backup_error_flags": m.r8(BACKUP_ERROR_FLAGS),
        }
        if REGION == "remix":
            s["toggles"] = read_toggles(m)
        self.cur = {
            "settings": s, "open_cb": cbn, "frames": [], "countdown_frames": [],
            "pauses": {}, "rng_seeds": [], "seed_log": [], "status_log": [],
            "end": None, "mem_ptr": mp, "countdown_flushed": False, "pause_index": 0,
            "last_recorded_seed": None,
        }
        self.matches.append(self.cur)
        if "on_open" in self.hooks:
            self.hooks["on_open"](self.cur, mi)

    def on_frame(self):
        m = self.m
        self.cb_index += 1
        cbn = self.cb_index
        if m.r8(CURRENT_SCREEN) != SCREEN_VS_MATCH:
            if self.state == "recording":
                self._finalize(0, cbn)
            self.state = "waiting"
            return
        mi = read_match_info(m)
        if mi is None:
            return
        if self.state == "waiting":
            if mi["status"] in (0, 1):
                self._open(mi, cbn)
                self.state = "recording"
                self.prev_salty = REGION == "remix" and m.r32(ADDR_SALTY_RUNBACK) != 0
                if not self.v4:
                    return
            else:
                return
        cur = self.cur
        seed = mi["seed"] & 0xFFFFFFFF
        last = cur.get("last_seed", cur["settings"]["rng_seed"] & 0xFFFFFFFF)
        if seed != last:
            cur["seed_log"].append((len(cur["frames"]), cbn, mi["status"], lcg_steps(last, seed), seed))
        cur["last_seed"] = seed
        if mi["status"] != cur.get("last_status"):
            cur["status_log"].append((len(cur["frames"]), cbn, mi["status"]))
            cur["last_status"] = mi["status"]
        salty = False
        if REGION == "remix":
            active = m.r32(ADDR_SALTY_RUNBACK) != 0
            salty = active and not self.prev_salty
            self.prev_salty = active
        if mi["status"] == 5 or (mi["status"] == 7 and mi["was_reset"]) or salty:
            self._finalize(0 if mi["was_reset"] else 1, cbn)
            self.state = "waiting"
            return
        if self.v4 and mi["status"] == 0 and not cur["countdown_flushed"]:
            if cur["countdown_frames"] or has_all_valid_seated_fighters(m, mi["ptr"]):
                self._record(mi, is_countdown=True)
        elif mi["status"] == 1:
            self._record(mi, is_countdown=False)
        elif self.v4 and mi["status"] in (2, 3):
            self._record_pause()

    def _record(self, mi, is_countdown=False):
        m = self.m
        mp = mi["ptr"]
        cur = self.cur
        if not is_countdown:
            cur["countdown_flushed"] = True
            cur["pause_index"] = 0
        fidx = len(cur["countdown_frames"]) if is_countdown else len(cur["frames"])
        use_raw = self.v6 or (self.v4 and (is_countdown or fidx == 0))
        seed_now = m.r32(RNG_SEED)
        fr = {"ports": {}, "items": None, "haz": 0, "seed": seed_now}
        for port in range(4):
            pi = read_port_info(m, mp, port)
            if not pi["seated"]:
                continue
            ps = read_player(m, mp, port, mask_hitstun=self.v5)
            if ps is None:
                continue
            row = (pi["char"], ps["action"], ps["x"], ps["y"], ps["facing"], ps["vx"], ps["vy"],
                   ps["damage"], pi["stocks"], ps["jumps"], ps["grounded"], ps["hurtbox"],
                   ps["hitstun"], ps["action_frame"], pi["combo_hits"], pi["combo_damage"],
                   ps["scale_x"], ps["scale_y"], ps["char_specific"], ps["shield"],
                   ps["special_hit"], ps["kb_resist"])
            if use_raw:
                b, sx, sy = read_controller_device(m, port)
            else:
                b, sx, sy = ps["buttons"], ps["sx"], ps["sy"]
            fr["ports"][port] = (b, sx, sy, row)
        fr["items"] = read_items(m, include_held=self.v7)
        fr["haz"] = read_hazards(m, mi["stage"])
        if cur["last_recorded_seed"] is None or seed_now != cur["last_recorded_seed"]:
            cur["rng_seeds"].append(("cd" if is_countdown else "on", fidx, seed_now))
            cur["last_recorded_seed"] = seed_now
        if is_countdown:
            cur["countdown_frames"].append(fr)
        else:
            cur["frames"].append(fr)
            if "on_frame" in self.hooks:
                self.hooks["on_frame"](cur, len(cur["frames"]) - 1)

    def _record_pause(self):
        cur = self.cur
        if not cur["frames"]:
            return
        last_f = len(cur["frames"]) - 1
        pidx = cur["pause_index"]
        pport = read_pausing_port(self.m)
        row = {}
        for port in range(4):
            b, sx, sy = read_controller_device(self.m, port)
            row[port] = (b, sx, sy, pport)
        cur["pauses"].setdefault(last_f, {})[pidx] = row
        cur["pause_index"] += 1

    def _finalize(self, reason, cbn):
        if self.cur is not None and self.cur["end"] is None:
            # Renumber countdown rng_seeds to -N..-1 matching Replay.cpp FlushCountdownFrames
            ncd = len(self.cur["countdown_frames"])
            self.cur["rng_seeds_final"] = [
                (idx - ncd if kind == "cd" else idx, seed)
                for kind, idx, seed in self.cur["rng_seeds"]
            ]
            self.cur["end"] = (reason, cbn, len(self.cur["frames"]))
            if "on_close" in self.hooks:
                self.hooks["on_close"](self.cur)
