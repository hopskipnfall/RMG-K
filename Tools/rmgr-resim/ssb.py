"""SSB64 (Japanese vanilla) memory readout, mirroring Source/RMG-Core/ReplayMemory.cpp
and the state machine of Replay::OnFrame() in Source/RMG-Core/Replay.cpp, so a
frame read here is the same sample the live recorder takes.

All addresses are the JP set (kJpAddrs); struct offsets are shared with US.
"""
import struct

# --- JP absolute addresses -------------------------------------------------
CURRENT_SCREEN = 0x800A2A90
MATCH_RESET_FLAG = 0x800A2AA2
MATCH_INFO_PTR = 0x800A30A8
RNG_SEED = 0x8003BD50
GC_COMMON_LINKS = 0x800466E0
WHISPY_STATUS = 0x8012EFA6
WHISPY_LR = 0x8012EFAA
WHISPY_WIND_WAIT = 0x8012EFA0   # u16 wait, u16 duration, s16 blink wait (GRCommonGroundVarsPupupu)

SCREEN_VS_MATCH = 0x16

# --- region tables: the seven absolute addresses that move (ReplayMemory.cpp kJpAddrs/kUsAddrs).
# "remix" is the US set (Smash Remix and vanilla US share it) plus the Remix-only reads.
REGIONS = {
    "jp": dict(CURRENT_SCREEN=0x800A2A90, MATCH_RESET_FLAG=0x800A2AA2, MATCH_INFO_PTR=0x800A30A8,
               RNG_SEED=0x8003BD50, GC_COMMON_LINKS=0x800466E0, WHISPY_STATUS=0x8012EFA6, WHISPY_LR=0x8012EFAA),
    "remix": dict(CURRENT_SCREEN=0x800A4AD0, MATCH_RESET_FLAG=0x800A4AE2, MATCH_INFO_PTR=0x800A50E8,
                  RNG_SEED=0x8003B940, GC_COMMON_LINKS=0x800466F0, WHISPY_STATUS=0x80131416, WHISPY_LR=0x8013141A),
}
REGION = "jp"
# Remix-only (ReplayMemory.cpp): GameEnd.is_salty_runback, and the Toggles.asm live-value words
ADDR_SALTY_RUNBACK = 0x8048B174
REMIX_TOGGLE_ADDRS = (  # same order as rmgr_read.TOGGLE_NAMES (MatchSettings 0x24..0x4A)
    0x804623F8, 0x80462428, 0x80462458, 0x80462484, 0x804624BC, 0x804624F8, 0x80462530, 0x80462564,
    0x80462598, 0x804625D8, 0x8046260C, 0x80462640, 0x80462670, 0x804626AC, 0x804626E0, 0x80462714,
    0x8046274C, 0x80462788, 0x804627C0, 0x804627F8, 0x80462834, 0x8046286C, 0x804628A4, 0x804628DC,
    0x80462914, 0x80462948, 0x80462984, 0x804629C4, 0x80462A00, 0x80462A44, 0x80462A7C,
    0x80466ED4, 0x80466F10, 0x80466F44, 0x80466F78, 0x80466FB8, 0x80466FF4, 0x8046702C, 0x80467060)


def set_region(name):
    """Rebind the module's absolute addresses (every user reads them as ssb.NAME)."""
    global REGION
    REGION = name
    globals().update(REGIONS[name])


def read_toggles(m):
    return [m.r32(a) & 0xFF for a in REMIX_TOGGLE_ADDRS]


MI_STAGE_ID, MI_TEAMS, MI_GAME_TYPE = 0x01, 0x02, 0x03
MI_TIME_LIMIT, MI_STOCK_COUNT, MI_HANDICAP_MODE, MI_TEAM_ATTACK = 0x06, 0x07, 0x08, 0x09
MI_DAMAGE_RATIO, MI_GAME_STATUS, MI_ITEM_FREQ = 0x0B, 0x11, 0x1C
MI_PORT_BASE, MI_PORT_STRIDE = 0x20, 0x74

PORT_SLOT_TYPE, PORT_CHAR, PORT_TEAM, PORT_COSTUME, PORT_TEAM_COLOR = 0x02, 0x03, 0x05, 0x06, 0x08
PORT_STOCKS, PORT_COMBO_DAMAGE, PORT_COMBO_HITS, PORT_PLAYER_OBJ = 0x0B, 0x50, 0x54, 0x58

PS_ACTION_FRAME, PS_ACTION_STATE, PS_DAMAGE, PS_FACING = 0x1C, 0x24, 0x2C, 0x44
PS_VX, PS_VY, PS_POS_PTR, PS_JUMPS_USED, PS_ATTR_PTR = 0x48, 0x4C, 0x78, 0x148, 0x9C8
PS_KINETIC, PS_BUTTONS, PS_STICK_X, PS_STICK_Y = 0x14C, 0x1BC, 0x1C2, 0x1C3
PS_HURTBOX, PS_HITSTUN, PS_HANDICAP, PS_CPU_LEVEL = 0x5BB, 0xB1A, 0x12, 0x13
PS_TOP_JOINT, PS_PASSIVE, PS_SHIELD, PS_SPECIAL_HIT, PS_KB_RESIST = 0x8E8, 0xADC, 0x34, 0x5AF, 0x7E8
FT_ATTR_MAX_JUMPS = 0x64
DOBJ_X, DOBJ_Y, DOBJ_Z, DOBJ_SX, DOBJ_SY = 0x1C, 0x20, 0x24, 0x40, 0x44

_F = struct.Struct("<f")
_I = struct.Struct("<I")

STATE_FIELDS = ("char", "action", "x", "y", "facing", "vx", "vy", "damage", "stocks",
                "jumps", "grounded", "hurtbox", "hitstun", "action_frame", "combo_hits",
                "combo_damage", "scale_x", "scale_y", "char_specific", "shield",
                "special_hit", "kb_resist")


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

    def wf(self, a, v):
        self.w[(a & 0x7FFFFF) >> 2] = _I.unpack(_F.pack(v))[0]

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


def read_player(m, mp, port):
    """Returns None if the player struct isn't reachable (ReadPortPlayerState)."""
    base = mp + MI_PORT_BASE + port * MI_PORT_STRIDE
    pobj = m.r32(base + PORT_PLAYER_OBJ)
    if not valid_ptr(pobj):
        return None
    ps = m.r32(pobj + 0x84)
    if not valid_ptr(ps):
        return None
    d = {
        "action": m.r32(ps + PS_ACTION_STATE) & 0xFFFF,
        "action_frame": m.r32(ps + PS_ACTION_FRAME),
        "facing": s32(m.r32(ps + PS_FACING)),
        "vx": m.rf(ps + PS_VX), "vy": m.rf(ps + PS_VY),
        "grounded": m.r32(ps + PS_KINETIC) & 0xFF,
        "buttons": m.r16(ps + PS_BUTTONS), "sx": s8(m.r8(ps + PS_STICK_X)),
        "sy": s8(m.r8(ps + PS_STICK_Y)),
        "hurtbox": m.r8(ps + PS_HURTBOX), "hitstun": m.r16(ps + PS_HITSTUN),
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


def read_items(m):
    out = []
    for link in (4, 5):
        cur = m.r32(GC_COMMON_LINKS + link * 4)
        for _ in range(32):
            if not valid_ptr(cur):
                break
            nxt = m.r32(cur + 4)
            if m.r8(cur + 0x0C) == link:
                ud = m.r32(cur + 0x84)
                kind = s32(m.r32(ud + 0x0C)) if valid_ptr(ud) else 0
                dobj = m.r32(cur + 0x74)
                if valid_ptr(dobj):
                    x, y, z = m.rf(dobj + DOBJ_X), m.rf(dobj + DOBJ_Y), m.rf(dobj + DOBJ_Z)
                    held = link == 4 and abs(x) < 10 and abs(y) < 10 and abs(z) < 10
                    if not held:
                        out.append((cur, link, kind, x, y, z))
            cur = nxt
    return out


EFGROUND_ACTOR = 0x8012F668   # JP: EFGroundActor {s32 make_wait; u16 effect_id; u16 make_queue; ...; s32 lr @0x10}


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


class Recorder:
    """The Replay::OnFrame() state machine. Call on_frame() from every frame callback.

    Produces self.matches: a list of dicts, one per match opened, with
      settings (as captured at open), frames: list of per-frame dicts
      {port: statetuple}, inputs, items, hazard flags, seed_log, ...
    """

    def __init__(self, mem, hooks=None):
        self.m = mem
        self.state = "waiting"
        self.matches = []
        self.cur = None
        self.hooks = hooks or {}
        self.cb_index = 0
        self.prev_salty = False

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
        }
        if REGION == "remix":
            s["toggles"] = read_toggles(m)
        self.cur = {"settings": s, "open_cb": cbn, "frames": [], "seed_log": [], "status_log": [],
                    "end": None, "mem_ptr": mp}
        self.matches.append(self.cur)
        if "on_open" in self.hooks:
            self.hooks["on_open"](self.cur, mi)

    def on_frame(self):
        m = self.m
        self.cb_index += 1
        cbn = self.cb_index
        cur = self.cur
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
                # Replay.cpp re-baselines the Salty Runback level when it opens a match
                self.prev_salty = REGION == "remix" and m.r32(ADDR_SALTY_RUNBACK) != 0
            return
        cur = self.cur
        # seed bookkeeping (net change per frame callback)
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
        if mi["status"] == 5 or salty:
            self._finalize(0 if mi["was_reset"] else 1, cbn)
            self.state = "waiting"
            return
        if mi["status"] == 1:
            self._record(mi)

    def _record(self, mi):
        m = self.m
        mp = mi["ptr"]
        fr = {"ports": {}, "items": None, "haz": 0}
        for port in range(4):
            pi = read_port_info(m, mp, port)
            if not pi["seated"]:
                continue
            ps = read_player(m, mp, port)
            if ps is None:
                continue
            row = (pi["char"], ps["action"], ps["x"], ps["y"], ps["facing"], ps["vx"], ps["vy"],
                   ps["damage"], pi["stocks"], ps["jumps"], ps["grounded"], ps["hurtbox"],
                   ps["hitstun"], ps["action_frame"], pi["combo_hits"], pi["combo_damage"],
                   ps["scale_x"], ps["scale_y"], ps["char_specific"], ps["shield"],
                   ps["special_hit"], ps["kb_resist"])
            fr["ports"][port] = (ps["buttons"], ps["sx"], ps["sy"], row)
        fr["items"] = read_items(m)
        fr["haz"] = read_hazards(m, mi["stage"])
        self.cur["frames"].append(fr)
        if "on_frame" in self.hooks:
            self.hooks["on_frame"](self.cur, len(self.cur["frames"]) - 1)

    def _finalize(self, reason, cbn):
        if self.cur is not None and self.cur["end"] is None:
            self.cur["end"] = (reason, cbn, len(self.cur["frames"]))
            if "on_close" in self.hooks:
                self.hooks["on_close"](self.cur)
