"""Minimal reader for RMG-K ``.rmgr`` replay files (see docs/RMGR_SPEC.md).

Reads what the desync checker needs: header, MatchStart, InputFrame,
MatchEnd and the smash64 events MatchSettings, StateFrame, ItemUpdate and
MatchResult. Event sizes always come from the file's own EventPayloads
event; unknown events and trailing fields are skipped. Format versions 5
(108-byte header, no familyVersion/clientName) and 6 are supported.
Python 3 standard library only.
"""

import struct
import zlib

MAGIC = b"RMGR"
HEADER_SIZE_V5 = 108
HEADER_SIZE_V6 = 136
HEADER_SIZE_V7 = 152

EV_PAYLOADS = 0x01
EV_MATCH_START = 0x02
EV_INPUT = 0x03
EV_STATE = 0x04
EV_MATCH_END = 0x05
EV_ITEM = 0x06
EV_HAZARD = 0x07
EV_SETTINGS = 0x08
EV_RESULT = 0x09
EV_RNG_SEED = 0x0C


class RmgrError(Exception):
    """The file is not a readable .rmgr."""


# --- reference tables (spec section 8) -------------------------------------

VANILLA_CHARACTERS = {
    0x00: "Mario", 0x01: "Fox", 0x02: "Donkey Kong", 0x03: "Samus",
    0x04: "Luigi", 0x05: "Link", 0x06: "Yoshi", 0x07: "Captain Falcon",
    0x08: "Kirby", 0x09: "Pikachu", 0x0A: "Jigglypuff", 0x0B: "Ness",
    0x0C: "Master Hand", 0x0D: "Metal Mario", 0x0E: "Polygon Mario",
    0x0F: "Polygon Fox", 0x10: "Polygon Donkey Kong", 0x11: "Polygon Samus",
    0x12: "Polygon Luigi", 0x13: "Polygon Link", 0x14: "Polygon Yoshi",
    0x15: "Polygon Captain Falcon", 0x16: "Polygon Kirby",
    0x17: "Polygon Pikachu", 0x18: "Polygon Jigglypuff", 0x19: "Polygon Ness",
    0x1A: "Giant DK", 0x1B: "Random", 0x1C: "(unused)",
}
CHARACTER_MAX_ID = 0x60  # valid range 0x00-0x60 (Remix included)
# Characters selectable in the vanilla roster.
VANILLA_PLAYABLE = range(0x00, 0x0C)

VANILLA_STAGES = {
    0x00: "Peach's Castle", 0x01: "Sector Z", 0x02: "Congo Jungle",
    0x03: "Planet Zebes", 0x04: "Hyrule Castle", 0x05: "Yoshi's Island",
    0x06: "Dream Land", 0x07: "Saffron City", 0x08: "Mushroom Kingdom",
    0x09: "Dream Land Beta 1", 0x0A: "Dream Land Beta 2", 0x0B: "How to Play",
    0x0C: "Mini Yoshi's Island", 0x0D: "Meta Crystal", 0x0E: "Duel Zone",
    0x0F: "Race to the Finish", 0x10: "Final Destination",
}

GAME_TYPES = {1: "time", 2: "stock", 3: "both"}
SLOT_TYPES = {0: "human", 1: "cpu", 2: "empty"}

# Shared action states (spec 8.3).
AS_DEAD_LAST = 0x004          # 0x000-0x004: being KO'd
AS_REVIVE = (0x005, 0x007, 0x008, 0x009)  # entry / revive
AS_HITSTUN = range(0x025, 0x03A)          # damage / fly / tumble
AS_SHIELD = range(0x098, 0x09C)
AS_ATTACK_FIRST = 0x0BE


def character_name(c):
    return VANILLA_CHARACTERS.get(c, "0x%02X" % c)


def stage_name(s):
    return VANILLA_STAGES.get(s, "0x%02X" % s)


# --- data model ------------------------------------------------------------

class Header:
    def __init__(self):
        self.version = 0
        self.family_version = 0
        self.game_family = ""
        self.good_name = ""
        self.client_name = ""
        self.recorded_at_ms = 0
        self.uncompressed_length = 0
        self.compressed_length = 0
        self.file_id = None
        self.header_size = 0


# StateFrame fields kept per port, as parallel lists (name, struct offset,
# struct format). A field beyond the file's declared size reads as 0.
_STATE_FIELDS = (
    ("frame", 0x00, "<i"), ("char", 0x05, "<B"), ("action", 0x06, "<H"),
    ("x", 0x08, "<f"), ("y", 0x0C, "<f"), ("facing", 0x10, "<i"),
    ("vx", 0x14, "<f"), ("vy", 0x18, "<f"), ("damage", 0x1C, "<I"),
    ("stocks", 0x20, "<b"), ("jumps", 0x21, "<B"), ("grounded", 0x22, "<B"),
    ("hurtbox", 0x23, "<B"), ("hitstun", 0x24, "<H"),
    ("action_frame", 0x26, "<I"), ("combo_hits", 0x2A, "<I"),
    ("shield", 0x3E, "<i"), ("special_hit", 0x42, "<B"),
)
STATE_COLUMNS = tuple(f[0] for f in _STATE_FIELDS)
_STATE_STRUCTS = tuple((i, f[1], struct.Struct(f[2]))
                       for i, f in enumerate(_STATE_FIELDS))

_SETTINGS_FIELDS = (
    ("stage", 0x00), ("game_type", 0x01), ("stock_setting", 0x02),
    ("time_limit", 0x03), ("damage_ratio", 0x04), ("item_frequency", 0x05),
    ("teams", 0x06), ("handicap_mode", 0x07),
)


class PortState:
    """Per-port StateFrame columns (parallel lists, one entry per frame)."""

    def __init__(self):
        for n in STATE_COLUMNS:
            setattr(self, n, [])

    def __len__(self):
        return len(self.frame)


class Match:
    def __init__(self):
        self.path = None
        self.header = Header()
        self.event_sizes = {}
        self.player_names = ["", "", "", ""]
        self.slot_types = [2, 2, 2, 2]
        self.settings = None            # dict, smash64 only
        self.inputs = [[], [], [], []]  # per port: (frame, buttons, sx, sy)
        self.states = [PortState() for _ in range(4)]
        self.item_events = 0
        self.items_per_frame_max = 0
        self.final_frame = None
        self.end_reason = None
        self.placements = None          # per-port stocks remaining
        self.rng_seeds = []             # (frame, seed) from RngSeed events, familyVersion 3+
        self.unknown_events = {}        # code -> count

    @property
    def has_state(self):
        return self.header.game_family == "smash64" and any(
            len(s) for s in self.states)

    def seated_ports(self):
        return [p for p in range(4) if self.slot_types[p] != 2]

    @property
    def length(self):
        """Match length in frames."""
        if self.final_frame is not None:
            return self.final_frame
        n = 0
        for p in range(4):
            if self.inputs[p]:
                n = max(n, self.inputs[p][-1][0])
        return n


def _cstr(b):
    return bytes(b).split(b"\0", 1)[0].decode("utf-8", "replace")


def parse_header(data):
    if len(data) < 5 or data[:4] != MAGIC:
        raise RmgrError("not an .rmgr file (bad magic)")
    h = Header()
    h.version = data[4]
    if h.version == 5:
        h.header_size = HEADER_SIZE_V5
    elif h.version == 6:
        h.header_size = HEADER_SIZE_V6
    elif h.version == 7:
        h.header_size = HEADER_SIZE_V7
    else:
        raise RmgrError("unsupported format version %d" % h.version)
    if len(data) < h.header_size:
        raise RmgrError("truncated header (%d bytes)" % len(data))
    h.game_family = _cstr(data[0x08:0x18])
    h.good_name = _cstr(data[0x18:0x58])
    if h.version == 5:
        # 0x58: u32 recorder schema version, then time and lengths.
        h.recorded_at_ms, h.uncompressed_length, h.compressed_length = \
            struct.unpack_from("<QII", data, 0x5C)
    else:
        h.family_version = struct.unpack_from("<H", data, 0x05)[0]
        h.client_name = _cstr(data[0x58:0x78])
        h.recorded_at_ms, h.uncompressed_length, h.compressed_length = \
            struct.unpack_from("<QII", data, 0x78)
        if h.version >= 7:
            h.file_id = bytes(data[0x88:0x98])
    return h


def read_header(path):
    with open(path, "rb") as f:
        return parse_header(f.read(HEADER_SIZE_V7))


def parse(data, path=None):
    """Parse .rmgr bytes into a Match. Raises RmgrError when unreadable."""
    h = parse_header(data)
    comp = data[h.header_size:h.header_size + h.compressed_length]
    if len(comp) != h.compressed_length:
        raise RmgrError("truncated event stream")
    try:
        ev = zlib.decompress(comp)
    except zlib.error as e:
        raise RmgrError("bad deflate stream: %s" % e)
    m = Match()
    m.path = path
    m.header = h
    n = len(ev)
    if n < 2 or ev[0] != EV_PAYLOADS:
        raise RmgrError("event stream does not start with EventPayloads")
    pos = 2
    sizes = {}
    try:
        for _ in range(ev[1]):
            code, size = struct.unpack_from("<BH", ev, pos)
            sizes[code] = size
            pos += 3
    except struct.error:
        raise RmgrError("truncated EventPayloads")
    m.event_sizes = sizes

    inputs = m.inputs
    cols = [[getattr(s, f[0]) for f in _STATE_FIELDS] for s in m.states]
    ssize = sizes.get(EV_STATE, 0)
    present = [(i, off, st) for i, off, st in _STATE_STRUCTS
               if off + st.size <= ssize]
    missing = [i for i in range(len(_STATE_FIELDS))
               if i not in {p[0] for p in present}]
    unpack_from = struct.unpack_from
    cur_item_frame = None
    cur_items = 0
    while pos < n:
        code = ev[pos]
        size = sizes.get(code)
        if size is None:
            raise RmgrError("event 0x%02X at %d has no declared size" % (code, pos))
        pos += 1
        if pos + size > n:
            raise RmgrError("event 0x%02X is truncated" % code)
        if code == EV_INPUT and size >= 9:
            frame, port, buttons, sx, sy = unpack_from("<iBHbb", ev, pos)
            if port < 4:
                inputs[port].append((frame, buttons, sx, sy))
        elif code == EV_STATE and size >= 5:
            port = ev[pos + 4]
            if port < 4:
                c = cols[port]
                for i, off, st in present:
                    c[i].append(st.unpack_from(ev, pos + off)[0])
                for i in missing:
                    c[i].append(0)
        elif code == EV_MATCH_START and size >= 0x84:
            for p in range(4):
                m.player_names[p] = _cstr(ev[pos + p * 32:pos + p * 32 + 32])
            m.slot_types = list(ev[pos + 0x80:pos + 0x84])
        elif code == EV_SETTINGS:
            s = {name: (ev[pos + off] if off < size else 0)
                 for name, off in _SETTINGS_FIELDS}
            if size >= 0x18:
                s["characters"] = list(ev[pos + 0x08:pos + 0x0C])
                s["costumes"] = list(ev[pos + 0x0C:pos + 0x10])
                s["port_team"] = list(ev[pos + 0x14:pos + 0x18])
            if size >= 0x24:
                s["rng_seed"] = unpack_from("<i", ev, pos + 0x20)[0]
            # familyVersion 3+: the seed a replayer must load. None when the
            # file predates it or the recorder couldn't capture it.
            s["scene_seed"] = None
            s["scene_seed_draws"] = None
            s["scene_seed_prev"] = None
            if size >= 0x51 and ev[pos + 0x50]:
                s["scene_seed"] = unpack_from("<i", ev, pos + 0x4C)[0]
                if size >= 0x57:
                    s["scene_seed_draws"] = unpack_from("<H", ev, pos + 0x51)[0]
                    s["scene_seed_prev"] = unpack_from("<i", ev, pos + 0x53)[0]
            m.settings = s
        elif code == EV_ITEM:
            m.item_events += 1
            if size >= 4:
                f = unpack_from("<i", ev, pos)[0]
                if f == cur_item_frame:
                    cur_items += 1
                else:
                    cur_item_frame, cur_items = f, 1
                if cur_items > m.items_per_frame_max:
                    m.items_per_frame_max = cur_items
        elif code == EV_MATCH_END and size >= 5:
            m.final_frame, m.end_reason = unpack_from("<iB", ev, pos)
        elif code == EV_RNG_SEED and size >= 8:
            m.rng_seeds.append(unpack_from("<ii", ev, pos))
        elif code == EV_RESULT and size >= 4:
            m.placements = list(unpack_from("<4b", ev, pos))
        elif code not in (EV_PAYLOADS, EV_HAZARD, EV_MATCH_START):
            m.unknown_events[code] = m.unknown_events.get(code, 0) + 1
        pos += size
    return m


def load(path):
    with open(path, "rb") as f:
        data = f.read()
    if not data:
        raise RmgrError("empty file")
    return parse(data, path)
