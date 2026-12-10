#!/usr/bin/env python3
"""Desync scoring for .rmgr files exported from a replayed krec.

Replaying inputs on a different emulator setup (wrong counter factor,
missing cheats) can desync, and a desynced replay still writes valid-looking
.rmgr files. This tool looks for the symptoms in the recorded game state and
gives each match, and each session (the .rmgr files exported from one krec,
named ``<krec name>-1.rmgr``, ``-2``, ...), a verdict:

    ok        nothing suspicious
    suspect   one weak sign; a human should watch the listed frames
    desync    an impossible/unexpected state, or several weak signs together

Usage:
    check.py [--expect stock:4,items:off] [--json OUT] [--by-stem] FILE_OR_DIR...

Heuristics are calibrated on live-recorded matches (known in sync) and on
exported replays known to have desynced; see CHECKER.md for the numbers.
Python 3 standard library only.
"""

import argparse
import json
import math
import os
import re
import statistics
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rmgr  # noqa: E402

FPS = 60

# Thresholds (see CHECKER.md for how they were chosen).
MIN_ACTIVITY_FRAMES = 3600       # engagement checks need >= 1 minute
MIN_HITS_PER_MIN = 8.0           # good samples: >= 13.7; bad: 3.0-8.9
MAX_DAMAGE_FREE_GAP = 2000       # frames; good <= 1582, bad 2250-4302
HUGE_MATCH_FRAMES = 30000        # good <= 19003 (2p, 4 stocks)
MAX_STUCK_RUN = 600              # frames; good <= 443
MAX_NEUTRAL_RUN = 600            # all ports neutral; good <= 273
PORT_NEUTRAL_FRACTION = 0.9      # per port; good <= 0.47
ODD_STOCK_SETTING = 20           # 0-based setting >= this is not played
HIT_EVIDENCE_WINDOW = 185        # frames before a stock loss; real KOs follow the last hit by up to ~180
SEVERE_UNPROVOKED_GAP = 350      # a single stock loss with no hit for this long is a clear SD (good <= 264)
UNPROVOKED_RUN = 2               # this many stock losses in a row with no hit before them
UNPROVOKED_MIN_DEATHS = 3        # ... or this share of at least this many stock losses
UNPROVOKED_FRACTION = 0.4
ORDINARY_HIT_GRACE = 50          # ignore ordinary-state KOs when hit within this many frames (edgeguards)
ORDINARY_DEATH_MIN = 3           # stock losses from ordinary jump/fall states (not knocked back): this many ...
ORDINARY_DEATH_FRACTION = 0.5    # ... and this share of all stock losses; good 0, bad 0.60-0.67
DISTANCE_SPLIT_RATIO = 2.0       # after/before median distance; calibrated <2% FP on 1,668 live Remix replays
DISTANCE_MIN_AFTER = 2600        # post-split median must also be wide (0% FP on 31 live vanilla J, 1.80% on Remix)
DISTANCE_MIN_SIDE = 900          # frames on each side of a split point
DISTANCE_MIN_MATCH = 3000
OPENING_SD_FIRST_MAX = 750       # frames; live opening SDs observed at f=295, 676 before first hit
OPENING_SD_STEP_MAX = 550        # frames between consecutive deliberate opening SDs (respawn + walk off)
COHERENCE_SCORE_SUSPECT = 9.0    # normalized suffix incoherence score (0% vanilla J FP, <1% Remix FP)
COHERENCE_SCORE_DESYNC = 12.0    # strong sustained incoherence to end of match
COHERENCE_TAIL_AIMED_MAX = 0.545 # tail aimed_attack_rate threshold (AUC 0.9989)
COHERENCE_FAR_WHIFF_MIN = 0.192  # match far_whiff_rate threshold (AUC 0.9971)
COHERENCE_DREAM_LAND_STAGE = 0x06
NETPLAY_MIN_FRAMES = 600         # netplay_desync_likely requires >= 10s played
NETPLAY_MIN_COHERENT_FRAME = 300 # and >= 5s coherent play before desync onset
LENGTH_TOLERANCE_FRAMES = 360    # ±6.0 s error bar on krec match-length estimate (confident max err 209 f)
LENGTH_QUIET_WIN = 420           # 7.0 s analog-stick quiet window marking post-match 0x18 transition
LENGTH_QUIET_MAX_STICK = 9       # max stick-motion polls inside LENGTH_QUIET_WIN
TIMER_END_SLACK = 15             # frames around time_limit * 3600
MIN_MATCH_FRAMES = 300           # shorter than 5 s is not a match
QUICK_RESET_FRAMES = 1800        # an abort this early is a player resetting
SESSION_MIN_FRACTION = 0.25      # matches / session frames (needs --session-frames); see CHECKER.md

LEVEL_DESYNC = "desync"
LEVEL_SUSPECT = "suspect"


# Weak signs that usually have one cause (players idle, paused or away) count
# once towards the "two weak signs make a desync" rule.
GROUPS = {
    "low_engagement": "inactivity", "damage_free_gap": "inactivity",
    "frozen_fighter": "inactivity", "all_neutral_run": "inactivity",
    "port_idle_inputs": "inactivity",
}


class Reason:
    def __init__(self, code, level, detail, frame=None):
        self.code, self.level, self.detail, self.frame = code, level, detail, frame
        self.group = GROUPS.get(code, code)

    def to_json(self):
        d = {"code": self.code, "level": self.level, "detail": self.detail}
        if self.frame is not None:
            d["frame"] = self.frame
        return d


# --- expectations ------------------------------------------------------------

def parse_expect(text):
    """'stock:4,items:off,mode:stock,time:3,teams:off' -> dict."""
    exp = {}
    if not text:
        return exp
    for part in text.split(","):
        part = part.strip()
        if not part:
            continue
        if ":" not in part:
            raise ValueError("bad --expect item %r (want key:value)" % part)
        k, v = part.split(":", 1)
        k, v = k.strip().lower(), v.strip().lower()
        if k == "stock":
            exp[k] = int(v)
        elif k == "items":
            names = {"off": 0, "none": 0, "verylow": 1, "low": 2, "medium": 3,
                     "med": 3, "high": 4, "veryhigh": 5}
            if v.isdigit():
                exp[k] = int(v)
            elif v in names:
                exp[k] = names[v]
            else:
                raise ValueError("bad items value %r" % v)
        elif k == "mode":
            if v not in ("stock", "time"):
                raise ValueError("mode must be stock or time")
            exp[k] = v
        elif k == "time":
            exp[k] = int(v)
        elif k == "teams":
            exp[k] = 1 if v in ("on", "1", "true") else 0
        elif k == "stage":
            exp[k] = int(v, 0)
        else:
            raise ValueError("unknown --expect key %r" % k)
    return exp


def check_expectations(m, exp):
    out = []
    s = m.settings
    if not s or not exp:
        return out
    if "stock" in exp and s["stock_setting"] + 1 != exp["stock"]:
        out.append(Reason("expect_stock", LEVEL_DESYNC, "stock count is %d, expected %d"
                          % (s["stock_setting"] + 1, exp["stock"]), 0))
    if "items" in exp and s["item_frequency"] != exp["items"]:
        out.append(Reason("expect_items", LEVEL_DESYNC, "item frequency is %d, expected %d"
                          % (s["item_frequency"], exp["items"]), 0))
    if "mode" in exp:
        is_time = s["game_type"] == 1
        if (exp["mode"] == "time") != is_time:
            out.append(Reason("expect_mode", LEVEL_DESYNC, "game type is %s, expected %s"
                              % (rmgr.GAME_TYPES.get(s["game_type"], s["game_type"]),
                                 exp["mode"]), 0))
    if "time" in exp and s["time_limit"] != exp["time"]:
        out.append(Reason("expect_time", LEVEL_DESYNC, "time limit is %d, expected %d"
                          % (s["time_limit"], exp["time"]), 0))
    if "teams" in exp and s["teams"] != exp["teams"]:
        out.append(Reason("expect_teams", LEVEL_DESYNC, "teams are %d, expected %d"
                          % (s["teams"], exp["teams"]), 0))
    if "stage" in exp and s["stage"] != exp["stage"]:
        out.append(Reason("expect_stage", LEVEL_DESYNC, "stage is 0x%02X, expected 0x%02X"
                          % (s["stage"], exp["stage"]), 0))
    return out


# --- per-match analysis ------------------------------------------------------

def _is_remix(m):
    return m.header.good_name.startswith("SmashRemix")


def _frames_since_hit(s, i):
    """Frames between the last alive frame before i and the most recent hit
    evidence (damage, hitstun, combo_hits, or knockback action), or None if
    this port was never hit before dying."""
    # The window ends at the last frame the fighter was alive: the game sets
    # 45 frames of hitstun on the death frame itself, and the KO animation
    # can run for a while before the stock count drops.
    end = i - 1
    while end > 0 and s.action[end] <= rmgr.AS_DEAD_LAST:
        end -= 1
    for j in range(end, -1, -1):
        if s.action[j] <= rmgr.AS_DEAD_LAST:
            continue
        if s.hitstun[j] > 0 or s.combo_hits[j] > 0 or 0x25 <= s.action[j] <= 0x39:
            return end - j
        if j > 0 and s.damage[j] > s.damage[j - 1]:
            return end - j
    return None


def _hit_evidence(s, i, window=HIT_EVIDENCE_WINDOW):
    """Was this port hit (damage, hitstun, knockback state) within window frames before i?"""
    gap = _frames_since_hit(s, i)
    return gap is not None and gap <= window


def _last_alive_action(s, i):
    end = i - 1
    while end > 0 and s.action[end] <= rmgr.AS_DEAD_LAST:
        end -= 1
    return s.action[end]


def stock_losses(m, ports):
    """Every stock loss as (frame, port, provoked, ordinary), in frame order. A loss is
    provoked when the fighter was hit (damage, hitstun or a knockback state)
    in the HIT_EVIDENCE_WINDOW frames before it; the death frame's own
    hitstun does not count. ``ordinary`` is true when its last action before
    the KO was an ordinary movement state (stand, walk, jump, fall), not a
    knockback or an attack/special, and it was not hit in the previous
    ORDINARY_HIT_GRACE frames."""
    out = []
    for p in ports:
        st = m.states[p]
        for i in range(1, len(st)):
            if st.stocks[i] < st.stocks[i - 1]:
                gap = _frames_since_hit(st, i)
                provoked = gap is not None and gap <= HIT_EVIDENCE_WINDOW
                ordinary = (_last_alive_action(st, i) < rmgr.AS_HITSTUN.start
                            and (gap is None or gap > ORDINARY_HIT_GRACE))
                out.append((st.frame[i], p, provoked, ordinary))
    out.sort()
    return out


def _max_unprovoked_gap(m, ports, exclude=None):
    """(gap, frame) of the stock loss with the longest hit-free stretch before it."""
    exclude = exclude or set()
    best_gap, best_frame = 0, None
    for p in ports:
        st = m.states[p]
        for i in range(1, len(st)):
            if st.stocks[i] < st.stocks[i - 1]:
                if (st.frame[i], p) in exclude:
                    continue
                gap = _frames_since_hit(st, i)
                g = st.frame[i] if gap is None else gap
                if g > best_gap:
                    best_gap, best_frame = g, st.frame[i]
    return best_gap, best_frame


def _first_damage_frame(m, ports):
    """First frame at which any seated port takes damage, or None."""
    best = None
    for p in ports:
        st = m.states[p]
        d = st.damage
        for i in range(1, len(st)):
            if d[i] > d[i - 1]:
                f = st.frame[i]
                if best is None or f < best:
                    best = f
                break
    return best


def _starting_stocks(m, ports):
    if m.settings and "stock_setting" in m.settings:
        return m.settings["stock_setting"] + 1
    for p in ports:
        if len(m.states[p]):
            return m.states[p].stocks[0] + 1
    return 4


def _waiting_players_clean(m, ports, sd_port, last_sd):
    """True when every non-SDing seated port stays untouched at 0% damage, loses 0
    stocks, and performs 0 attacks (action >= AS_ATTACK_FIRST) through ``last_sd``."""
    others = [p for p in ports if p != sd_port]
    if not others:
        return False
    for p in others:
        st = m.states[p]
        if not len(st):
            return False
        start_stk = st.stocks[0]
        for i in range(len(st)):
            if st.frame[i] > last_sd:
                break
            if st.damage[i] > 0:
                return False
            if st.stocks[i] < start_stk:
                return False
            if st.action[i] >= rmgr.AS_ATTACK_FIRST:
                return False
    return True


def detect_opening_sds(m, ports=None, max_first=OPENING_SD_FIRST_MAX, max_step=OPENING_SD_STEP_MAX):
    """Recognise deliberate opening SDs (12-character battle handicap) in a single match.

    Returns {"player": port+1, "port": port, "count": n, "frames": [...]} or None.
    Requires:
      - human-only match (no CPU slots)
      - a prefix of stock losses all by one port, before any damage is dealt in the match
      - real combat follows (first_damage_frame is not None)
      - every waiting player stays at 0% damage, loses 0 stocks, and does not attack
        during the opening-SD window [0 .. last_sd]
      - count < starting stocks (never a full-match SD)
      - timing fits quick deliberate SDs (first <= max_first, subsequent step <= max_step).
    """
    if ports is None:
        ports = m.seated_ports()
    if len(ports) < 2 or any(m.slot_types[p] == 1 for p in ports):
        return None
    first_dmg = _first_damage_frame(m, ports)
    if first_dmg is None:
        return None
    start_stocks = _starting_stocks(m, ports)
    raw = []
    for p in ports:
        st = m.states[p]
        for i in range(1, len(st)):
            if st.stocks[i] < st.stocks[i - 1]:
                raw.append((st.frame[i], p))
    raw.sort()
    sd_port = None
    sd_frames = []
    for fr, p in raw:
        if fr >= first_dmg:
            break
        if sd_port is None:
            if fr > max_first:
                return None
            sd_port = p
            sd_frames.append(fr)
        else:
            if p != sd_port or fr - sd_frames[-1] > max_step:
                return None
            sd_frames.append(fr)
    if not sd_frames or len(sd_frames) >= start_stocks:
        return None
    if not _waiting_players_clean(m, ports, sd_port, sd_frames[-1]):
        return None
    return {"player": sd_port + 1, "port": sd_port, "count": len(sd_frames), "frames": sd_frames}


def first_divergence_frame(matches):
    """First frame where any two candidate Matches differ in seated fighters' physics
    (x, y, damage, stocks). Returns min_length when identical through the shortest match."""
    if len(matches) < 2:
        return matches[0].length if matches else 0
    ports = matches[0].seated_ports()
    min_len = min(min((len(m.states[p]) for p in ports), default=0) for m in matches)
    ref = matches[0]
    for i in range(min_len):
        for other in matches[1:]:
            for p in ports:
                a, b = ref.states[p], other.states[p]
                if (a.x[i] != b.x[i] or a.y[i] != b.y[i]
                        or a.damage[i] != b.damage[i] or a.stocks[i] != b.stocks[i]):
                    return a.frame[i]
    return ref.states[ports[0]].frame[min_len - 1] + 1 if (min_len > 0 and ports) else 0


def consensus_opening_sds(matches):
    """Stronger multi-candidate opening SD detector (Task 1b).

    Any stock loss that occurs identically (same frame and port) in every candidate
    strictly before first_divergence_frame(matches), with no prior hit and before any
    damage is dealt, by a single port (fewer than starting stocks), while every waiting
    player stays at 0% damage, loses 0 stocks, and does not attack during that window,
    is a real seed-independent opening SD rather than desync evidence.
    Returns (diverge_frame, opening_sd_dict_or_None).
    """
    if len(matches) < 2:
        return None, None
    diverge = first_divergence_frame(matches)
    ports = matches[0].seated_ports()
    if len(ports) < 2 or any(matches[0].slot_types[p] == 1 for p in ports):
        return diverge, None
    start_stocks = _starting_stocks(matches[0], ports)
    # Require real combat to happen in at least one candidate after the pre-divergence phase.
    cand_first_dmgs = [_first_damage_frame(m, ports) for m in matches]
    real_dmgs = [d for d in cand_first_dmgs if d is not None]
    if not real_dmgs:
        return diverge, None
    # Collect per-candidate sets of pre-divergence deaths occurring before any damage is dealt.
    per_cand = []
    for m, fd in zip(matches, cand_first_dmgs):
        s = set()
        for p in ports:
            st = m.states[p]
            for i in range(1, len(st)):
                if st.stocks[i] < st.stocks[i - 1]:
                    fr = st.frame[i]
                    if fr < diverge and (fd is None or fr < fd):
                        s.add((fr, p))
        per_cand.append(s)
    common = sorted(set.intersection(*per_cand)) if per_cand else []
    if not common:
        return diverge, None
    sd_ports = {p for _, p in common}
    if len(sd_ports) != 1:
        return diverge, None
    sd_port = next(iter(sd_ports))
    frames = [fr for fr, _ in common]
    if len(frames) >= start_stocks:
        return diverge, None
    # Reject if any waiting player lost a stock, took damage, or attacked before the last SD.
    if not _waiting_players_clean(matches[0], ports, sd_port, frames[-1]):
        return diverge, None
    return diverge, {"player": sd_port + 1, "port": sd_port, "count": len(frames), "frames": frames}


def detect_twelve_char_series(match_records):
    """Group consecutive matches that show a 12-character battle handicap pattern.

    Each entry in match_records is a dict with keys:
      match (1-based index), characters (list of 4 char ids or None),
      placements (list of 4 remaining stocks or None), opening_sds (dict or None),
      stocks (starting stocks per player, default 4).
    Returns a list of series dicts for manifest.json.
    """
    series = []
    cur = None
    for i, rec in enumerate(match_records):
        osd = rec.get("opening_sds")
        prev = match_records[i - 1] if i > 0 else None
        carried_char = False
        stock_match = False
        if osd and prev:
            p = osd["player"] - 1
            c_cur = (rec.get("characters") or [None] * 4)[p]
            c_prev = (prev.get("characters") or [None] * 4)[p]
            carried_char = c_cur is not None and c_cur == c_prev
            pl_prev = prev.get("placements")
            start_stk = rec.get("stocks") or 4
            if pl_prev and 0 <= p < len(pl_prev) and pl_prev[p] >= 0:
                # placements stores 0-based stocks remaining at match end -> actual stocks left = pl + 1
                expected_sds = start_stk - (pl_prev[p] + 1)
                stock_match = expected_sds == osd["count"]
        if osd:
            if cur is None:
                start_idx = prev["match"] if prev else rec["match"]
                cur = {"matches": [start_idx] if prev else [],
                       "handicap_matches": [],
                       "stock_carryover_matches": 0,
                       "character_carryover_matches": 0}
                series.append(cur)
            if rec["match"] not in cur["matches"]:
                cur["matches"].append(rec["match"])
            cur["handicap_matches"].append({
                "match": rec["match"], "player": osd["player"], "count": osd["count"],
                "frames": osd["frames"], "kept_character": carried_char,
                "matches_prev_stocks": stock_match,
            })
            if stock_match:
                cur["stock_carryover_matches"] += 1
            if carried_char:
                cur["character_carryover_matches"] += 1
        else:
            cur = None
    return [s for s in series if len(s["handicap_matches"]) >= 1]


def unprovoked_summary(losses):
    """(longest run of consecutive unprovoked losses, count unprovoked, first frame
    of the worst run). An occasional self-destruct is normal; several in a row,
    or most of a match, are what two players who are each doing their own thing
    produce."""
    best = run = 0
    best_at = at = None
    for frame, _, provoked, _ordinary in losses:
        if provoked:
            run = 0
            continue
        if run == 0:
            at = frame
        run += 1
        if run > best:
            best, best_at = run, at
    return best, sum(1 for l in losses if not l[2]), best_at


def distance_series(m, ports):
    """Per frame, the mean over alive fighters of the distance to the nearest
    other alive fighter (None when fewer than two are alive)."""
    out = []
    for i in range(m.length):
        pts = []
        for p in ports:
            st = m.states[p]
            if i < len(st) and st.stocks[i] >= 0 and st.action[i] > rmgr.AS_DEAD_LAST:
                pts.append((st.x[i], st.y[i]))
        if len(pts) < 2:
            out.append(None)
            continue
        tot = 0.0
        for a in pts:
            tot += min(math.hypot(a[0] - b[0], a[1] - b[1]) for b in pts if b is not a)
        out.append(tot / len(pts))
    return out


def distance_shift(series, min_side=DISTANCE_MIN_SIDE, min_after=DISTANCE_MIN_AFTER):
    """(ratio, frame): the largest rise of the median distance after a split
    point against before it (split points every 100 frames, at least
    ``min_side`` frames on each side, and post-split median >= ``min_after``).
    Fighters who stop reacting to each other drift apart; a match that stays in
    sync keeps a steady distance. (1.0, None) when there is no valid split."""
    best, at = 1.0, None
    n = len(series)
    for cut in range(min_side, n - min_side + 1, 100):
        a = [x for x in series[:cut] if x is not None]
        b = [x for x in series[cut:] if x is not None]
        if len(a) < min_side * 0.6 or len(b) < min_side * 0.6:
            continue
        ma, mb = statistics.median(a), statistics.median(b)
        if ma > 0 and mb >= min_after and mb / ma > best:
            best, at = mb / ma, cut
    return best, at


# --- interaction coherence (Phase C port of gameplayProfile.ts) --------------

# Melee attack direction classification matching rmgr-viewer attacks.ts:
# "forward" / "back" check facing relative to opponent; "omni" checks distance only.
_ATTACK_FORWARD = frozenset((
    0x05D, 0x05F,                     # CliffAttackQuick2, CliffAttackSlow2
    0x0A6,                            # Grab (excluding post-grab GrabPull/GrabWait)
    0x0BE, 0x0BF, 0x0C0,              # Jab1, Jab2, DashAttack
    0x0C1, 0x0C2, 0x0C3, 0x0C4, 0x0C5,  # FTilt1..5
    0x0CA, 0x0CB, 0x0CC, 0x0CD, 0x0CE,  # FSmash1..5
    0x0D2,                            # Fair
))
_ATTACK_BACK = frozenset((0x0D3,))    # Bair
_ATTACK_OMNI = frozenset((
    0x04F, 0x050,                     # DownAttackD, DownAttackU
    0x0C7, 0x0C9,                     # UTilt, DTilt
    0x0CF, 0x0D0,                     # USmash, DSmash
    0x0D1, 0x0D4, 0x0D5,              # Nair, Uair, Dair
))
_CAPTURE_STATES = frozenset((0x0AB, 0x0AC, 0x0B2))
_LEDGE_STATES = frozenset(range(0x054, 0x064))
_DEAD_TOP_STATES = frozenset((0x002, 0x003, 0x004))
_SHIELD_ACTIVE = frozenset((0x098, 0x099, 0x09A))
_SHIELD_ALL = frozenset((0x098, 0x099, 0x09A, 0x09B))
# Main-stage half-widths for vanilla stages (matching stageGeometry.ts)
_STAGE_HALF_X = {
    0x00: 1950.0,  # Peach's Castle
    0x01: 4200.0,  # Sector Z
    0x02: 2050.0,  # Congo Jungle
    0x03: 1850.0,  # Planet Zebes
    0x04: 3200.0,  # Hyrule Castle
    0x05: 2000.0,  # Yoshi's Island
    0x06: 2292.0,  # Dream Land
    0x07: 2300.0,  # Saffron City
    0x08: 2200.0,  # Mushroom Kingdom
    0x09: 2292.0,
    0x0A: 2292.0,
    0x0C: 1600.0,
    0x0D: 2100.0,
    0x0E: 2100.0,
    0x10: 2100.0,
}


def _is_dead_or_resp(act):
    return act <= rmgr.AS_DEAD_LAST or act in rmgr.AS_REVIVE


def _is_hitstun(act, hitstun):
    return hitstun > 0 or (0x025 <= act <= 0x039)


def _is_dream_land_outside_zone(x, y):
    """Dream Land danger zone matching ANALYSIS_SPECIFICATIONS §2.1 / stageGeometry.ts."""
    # Main stage deck: [-2292, 2292] x [-100, inf); offstage outside deck or below ledge.
    return abs(x) > 2292.0 or y < -100.0


def analyze_coherence(m, ports, excused_deaths=None):
    """Compute interaction coherence metrics and suffix-sum desync onset frame.

    Pure-Python counterpart to scripts/gameplayProfile.ts:
      - Counts only human ports (slot_types[p] == 0) as actors while keeping CPU ports
        as valid targets/opponents (so a desynced human cannot hide behind a coherent CPU).
      - In FFA/teams (>1 opponent), checks aimed/far_whiff against ALL alive opponents.
      - Uses Dream Land danger-zone geometry for offstage no-recovery checks (no !grounded
        fallback on other stages where geometry is unknown).
      - Normalizes the suffix incoherence score by human actor count, prevents a single
        end-of-match GG-SD + brief idle from crossing the threshold alone, and reports
        short zero-combat matches via a separate boolean flag rather than a synthetic score.
      - Excuses deliberate 12cb opening SDs in ``excused_deaths`` from incoherence penalties.
    """
    excused_deaths = excused_deaths or set()
    n_frames = min((len(m.states[p]) for p in ports), default=0)
    human_ports = [p for p in ports if m.slot_types[p] == 0]
    if len(ports) < 2 or not human_ports or n_frames == 0:
        return {
            "attack_startups": 0, "aimed_attack_rate": None, "far_whiff_rate": None,
            "tail_attacks": 0, "tail_aimed_attack_rate": None, "tail_far_whiff_rate": None,
            "incoherence_score": 0.0, "cusum_peak": 0.0, "first_incoherent_frame": None,
            "short_zero_combat": False,
            "opening_attacks": 0, "opening_aimed_attacks": 0, "opening_connected_attacks": 0,
            "opening_aimed_rate": None, "opening_damage": 0,
        }

    s = m.settings or {}
    teams_on = bool(s.get("teams"))
    port_team = s.get("port_team") or [0, 1, 2, 3]
    opponents = {}
    for p in ports:
        if teams_on:
            opponents[p] = [q for q in ports if q != p and port_team[q] != port_team[p]]
        else:
            opponents[p] = [q for q in ports if q != p]

    stage_id = s.get("stage")
    is_dream_land = (not _is_remix(m) and stage_id == COHERENCE_DREAM_LAND_STAGE)
    has_items = m.items_per_frame_max > 0
    actor_scale = max(1.0, len(human_ports) / 2.0)

    # Pre-fetch per-port columns & input lookup aligned by index when lengths match
    states = {p: m.states[p] for p in ports}
    inputs_by_port = {}
    for p in ports:
        ins = m.inputs[p]
        if len(ins) == n_frames:
            inputs_by_port[p] = ins
        else:
            imap = {fr: (btn, sx, sy) for fr, btn, sx, sy in ins}
            inputs_by_port[p] = [imap.get(states[p].frame[i]) for i in range(n_frames)]

    last_respawn = {p: 0 for p in ports}
    last_hit_or_dmg = {p: -9999 for p in ports}
    attack_samples = []   # (idx, aimed, far_whiff)
    suffix_events = []    # (idx, frame, weight, kind)
    damage_total = 0
    opening_damage = 0
    sd_count = 0
    alive_frames = 0
    idle_all_frames = 0
    cur_idle_run = 0
    idle_run_start = -1
    idle_run_triggered = False
    cur_far_run = 0
    far_run_start = -1
    far_run_triggered = False
    far_cont_count = 0
    last_dmg_ev = -999
    ref_frames = states[ports[0]].frame

    for i in range(n_frames):
        fr_num = ref_frames[i]
        any_dmg = False
        alive_humans = []

        for p in ports:
            st = states[p]
            act = st.action[i]
            dead_or_resp = _is_dead_or_resp(act)
            is_human = (m.slot_types[p] == 0)
            if not dead_or_resp and is_human:
                alive_humans.append(p)
            if i > 0:
                prev_act = st.action[i - 1]
                if _is_dead_or_resp(prev_act) and not dead_or_resp:
                    last_respawn[p] = i
                if st.stocks[i] == st.stocks[i - 1]:
                    dd = st.damage[i] - st.damage[i - 1]
                    if dd > 0:
                        damage_total += dd
                        if fr_num < 600:
                            opening_damage += dd
                        last_hit_or_dmg[p] = i
                        any_dmg = True
            if _is_hitstun(act, st.hitstun[i]) or act in _CAPTURE_STATES:
                last_hit_or_dmg[p] = i

            if not is_human:
                continue

            # Stock loss / SD / offstage no-recovery-intent (human actors only)
            if i > 0 and st.stocks[i] < st.stocks[i - 1]:
                if (st.frame[i], p) not in excused_deaths:
                    hit_win_start = max(last_respawn[p], i - 300)
                    is_sd = last_hit_or_dmg[p] < hit_win_start
                    no_rec = False
                    offstage_start = i
                    # Only compute offstage danger-zone no-recovery on Dream Land (known geometry).
                    if is_dream_land and act not in _DEAD_TOP_STATES:
                        run_end = i - 1
                        while run_end >= 0 and st.action[run_end] <= rmgr.AS_DEAD_LAST:
                            run_end -= 1
                        run_start = run_end
                        while run_start >= 0:
                            ra = st.action[run_start]
                            if (_is_dead_or_resp(ra)
                                    or _is_hitstun(ra, st.hitstun[run_start])
                                    or ra in _CAPTURE_STATES
                                    or ra in _LEDGE_STATES):
                                break
                            if not _is_dream_land_outside_zone(st.x[run_start], st.y[run_start]):
                                break
                            run_start -= 1
                        run_start += 1
                        offstage_start = run_start
                        if run_end >= run_start:
                            act_frames = run_end - run_start + 1
                            if act_frames >= 15:
                                first_jumps = st.jumps[run_start]
                                used_jump = False
                                used_spec = False
                                toward_frames = 0
                                pins = inputs_by_port[p]
                                for k in range(run_start, run_end + 1):
                                    if k > run_start + 3 and st.jumps[k] < first_jumps:
                                        used_jump = True
                                    if st.action[k] >= 0x0DC:
                                        used_spec = True
                                    inp = pins[k]
                                    if inp is not None and st.x[k] != 0.0:
                                        sx = inp[2] if len(inp) == 4 else inp[1]
                                        toward_sign = -1 if st.x[k] > 0.0 else 1
                                        if sx * toward_sign >= 30:
                                            toward_frames += 1
                                if (not used_jump and not used_spec
                                        and toward_frames < 8
                                        and toward_frames / act_frames < 0.3):
                                    no_rec = True
                    # A single last-stock "GG" SD right at the end of a match carries lower
                    # weight so GG-SD + brief idle cannot falsely flag a healthy match.
                    is_final_gg = (st.stocks[i] < 0 and (n_frames - i) <= 180)
                    if is_sd:
                        sd_count += 1
                        if no_rec:
                            w_sd = 3.0 if is_final_gg else 4.5
                            suffix_events.append((offstage_start, ref_frames[offstage_start], w_sd, "sd"))
                        else:
                            w_sd = 2.0 if is_final_gg else 2.5
                            suffix_events.append((i, fr_num, w_sd, "sd"))
                    elif no_rec and not is_final_gg:
                        suffix_events.append((offstage_start, ref_frames[offstage_start], 1.5, "sd"))

            # Attack & shield interaction coherence (human actors vs all alive opponents)
            if not dead_or_resp and opponents[p]:
                px, py = st.x[i], st.y[i]
                alive_opps = []
                nearest_dist = 1e18
                for q in opponents[p]:
                    ost = states[q]
                    if _is_dead_or_resp(ost.action[i]):
                        continue
                    dx = ost.x[i] - px
                    dy = ost.y[i] - py
                    dist = math.hypot(dx, dy)
                    alive_opps.append((q, dx, dist))
                    if dist < nearest_dist:
                        nearest_dist = dist
                if alive_opps:
                    atk_dir = ("forward" if act in _ATTACK_FORWARD
                               else ("back" if act in _ATTACK_BACK
                                     else ("omni" if act in _ATTACK_OMNI else None)))
                    if atk_dir is not None:
                        is_jab_cont = (act == 0x0BF and i > 0 and st.action[i - 1] == 0x0BE)
                        is_new = (i == 0 or st.action[i - 1] != act
                                  or st.action_frame[i] < st.action_frame[i - 1])
                        if is_new and not is_jab_cont:
                            facing = st.facing[i]
                            aimed = False
                            any_not_far = False
                            in_range_opps = []
                            for q, dx, dist in alive_opps:
                                if atk_dir == "forward":
                                    in_dir = dx * facing >= -250.0
                                elif atk_dir == "back":
                                    in_dir = dx * (-facing) >= -250.0
                                else:
                                    in_dir = True
                                if in_dir and dist <= 1800.0:
                                    aimed = True
                                    in_range_opps.append(q)
                                opp_far = (dist > 2000.0) or ((not in_dir) and dist > 800.0)
                                if not opp_far:
                                    any_not_far = True
                            far_whiff = not any_not_far
                            connected = False
                            end_look = min(n_frames - 1, i + 20)
                            for q in in_range_opps:
                                ost = states[q]
                                opp_dmg0 = ost.damage[i]
                                prev_hs = ost.hitstun[i]
                                for k in range(i + 1, end_look + 1):
                                    oact = ost.action[k]
                                    if (ost.damage[k] > opp_dmg0
                                            or (ost.hitstun[k] > prev_hs and ost.hitstun[k] > 0)
                                            or oact == 0x09B
                                            or oact in _CAPTURE_STATES):
                                        connected = True
                                        break
                                    prev_hs = ost.hitstun[k]
                                if connected:
                                    break
                            attack_samples.append((i, aimed, far_whiff, connected))
                            if far_whiff:
                                suffix_events.append((i, fr_num, 2.0 if nearest_dist > 2400.0 else 1.5, "whiff"))
                            elif aimed:
                                suffix_events.append((i, fr_num, -1.8 if connected else -0.9, "aimed"))

                    # Shield startups
                    curr_sh = act in _SHIELD_ACTIVE
                    prev_sh = (i > 0 and st.action[i - 1] in _SHIELD_ALL)
                    if curr_sh and not prev_sh:
                        sh_thresh = 2200.0 if has_items else 1500.0
                        if nearest_dist > sh_thresh:
                            suffix_events.append((i, fr_num, 1.1 if nearest_dist > 2200.0 else 0.75, "shield"))
                        else:
                            suffix_events.append((i, fr_num, -0.4, "shield_ok"))

        # Pairwise separation, sustained idle (human actors), sustained far-apart with zero damage
        if alive_humans:
            sep_sum = 0.0
            sep_cnt = 0
            for p in alive_humans:
                st = states[p]
                px, py = st.x[i], st.y[i]
                best_d = None
                for q in opponents[p]:
                    ost = states[q]
                    if _is_dead_or_resp(ost.action[i]):
                        continue
                    d = math.hypot(ost.x[i] - px, ost.y[i] - py)
                    if best_d is None or d < best_d:
                        best_d = d
                if best_d is not None:
                    sep_sum += best_d
                    sep_cnt += 1
            if sep_cnt > 0:
                sep = sep_sum / sep_cnt
                alive_frames += 1
                all_idle = True
                for p in alive_humans:
                    inp = inputs_by_port[p][i]
                    if inp is None:
                        all_idle = False
                        break
                    if len(inp) == 4:
                        _, btn, sx, sy = inp
                    else:
                        btn, sx, sy = inp
                    if btn != 0 or abs(sx) > 15 or abs(sy) > 15:
                        all_idle = False
                        break
                if all_idle:
                    idle_all_frames += 1
                    if cur_idle_run == 0:
                        idle_run_start = i
                    cur_idle_run += 1
                    if cur_idle_run >= 180 and not idle_run_triggered:
                        idle_run_triggered = True
                        suffix_events.append((idle_run_start, ref_frames[idle_run_start], 4.5, "idle"))
                    elif cur_idle_run > 180 and cur_idle_run % 120 == 0:
                        suffix_events.append((i, fr_num, 2.5, "idle"))
                else:
                    cur_idle_run = 0
                    idle_run_start = -1
                    idle_run_triggered = False

                if any_dmg:
                    cur_far_run = 0
                    far_run_start = -1
                    far_run_triggered = False
                    far_cont_count = 0
                    if i - last_dmg_ev >= 15:
                        last_dmg_ev = i
                        suffix_events.append((i, fr_num, -1.5, "dmg"))
                elif sep > 2000.0:
                    if cur_far_run == 0:
                        far_run_start = i
                    cur_far_run += 1
                    if cur_far_run >= 360 and not far_run_triggered:
                        far_run_triggered = True
                        suffix_events.append((far_run_start, ref_frames[far_run_start], 3.0, "far"))
                    elif cur_far_run > 360 and cur_far_run % 240 == 0 and far_cont_count < 3:
                        far_cont_count += 1
                        suffix_events.append((i, fr_num, 1.5, "far"))
                else:
                    cur_far_run = 0
                    far_run_start = -1
                    far_run_triggered = False
                    far_cont_count = 0

    n_atk = len(attack_samples)
    aimed_rate = round(sum(1 for _, a, _, _ in attack_samples if a) / n_atk, 4) if n_atk else None
    far_whiff_rate = round(sum(1 for _, _, fw, _ in attack_samples if fw) / n_atk, 4) if n_atk else None

    # Opening coherence (first 600 frames)
    open_samples = [(idx, a, fw, conn) for idx, a, fw, conn in attack_samples if idx < 600]
    open_aimed_cnt = sum(1 for _, a, _, _ in open_samples if a)
    open_conn_cnt = sum(1 for _, a, _, conn in open_samples if a and conn)
    open_aimed_rate = round(open_aimed_cnt / len(open_samples), 4) if open_samples else None

    # Tail coherence (last min(1200f, 35% of match))
    tail_len = min(1200, int(n_frames * 0.35))
    tail_start = max(0, n_frames - tail_len)
    tail_samples = [(a, fw) for idx, a, fw, _ in attack_samples if idx >= tail_start]
    tail_n = len(tail_samples)
    tail_aimed = round(sum(1 for a, _ in tail_samples if a) / tail_n, 4) if tail_n >= 3 else None
    tail_far = round(sum(1 for _, fw in tail_samples if fw) / tail_n, 4) if tail_n >= 3 else None

    # Normalized suffix-sum scan for permanent desync onset (normalized by human actor scale)
    suffix_events.sort(key=lambda e: e[0])
    running = 0.0
    best_raw = 0.0
    best_start = None
    for idx in range(len(suffix_events) - 1, -1, -1):
        _, fr_ev, w, _ = suffix_events[idx]
        running += w
        if running > best_raw:
            best_raw = running
            best_start = fr_ev
    incoherence_score = round(best_raw / actor_scale, 2)
    first_incoherent = best_start if incoherence_score >= COHERENCE_SCORE_SUSPECT else None

    # Separate short zero-combat / frozen-spawn fallback (never mutates incoherence_score)
    frac_all_idle = (idle_all_frames / alive_frames) if alive_frames > 0 else None
    short_zero_combat = bool(
        60 <= n_frames <= 720
        and n_atk == 0 and damage_total == 0
        and ((frac_all_idle is not None and frac_all_idle >= 0.65) or sd_count >= 1)
    )
    if first_incoherent is None and short_zero_combat:
        first_incoherent = ref_frames[0] if n_frames else 0

    return {
        "attack_startups": n_atk,
        "aimed_attack_rate": aimed_rate,
        "far_whiff_rate": far_whiff_rate,
        "tail_attacks": tail_n,
        "tail_aimed_attack_rate": tail_aimed,
        "tail_far_whiff_rate": tail_far,
        "incoherence_score": incoherence_score,
        "cusum_peak": incoherence_score,  # backward-compatible alias
        "first_incoherent_frame": first_incoherent,
        "short_zero_combat": short_zero_combat,
        "opening_attacks": len(open_samples),
        "opening_aimed_attacks": open_aimed_cnt,
        "opening_connected_attacks": open_conn_cnt,
        "opening_aimed_rate": open_aimed_rate,
        "opening_damage": opening_damage,
    }


def estimate_match_length(records, nplayers, go_rr_idx,
                          win=LENGTH_QUIET_WIN, max_stick=LENGTH_QUIET_MAX_STICK):
    """Estimate a match's true frame length from the krec input tape alone, starting
    at ``go_rr_idx`` (the krec poll index of gameplay frame 0, when status == 1).

    During gameplay, analog sticks move continuously; on GAME SET -> VS Results
    (0x18: ~99 GAME SET + 84 load + 370 AllowExitWait = ~553 VIs), stick motion
    drops to near-zero even if players mash START/A/B. Scanning forward from
    ``go_rr_idx`` for the first 6.0 s (360-poll) stick-quiet window (or EOF) gives
    an estimate independent of the match simulation (max |err| = 165 f / 2.75 s on
    all 11 confident calibration matches; median |err| = 41 f / 0.68 s).

    Returns ``(expected_frames, mode)`` where ``mode`` is ``"quiet"`` or ``"eof"``.
    """
    n = len(records)
    if go_rr_idx is None or go_rr_idx < 0 or go_rr_idx >= n:
        return None, None
    if go_rr_idx >= n - 180:
        return max(0, n - go_rr_idx), "eof"

    # Compute stick-motion, START-edge, and pause-quit (START -> A+B+Z+R / L+R+A+Start)
    # flags over [go_rr_idx .. n) for O(match) speed.
    m_len = n - go_rr_idx
    stick = [0] * m_len
    start_e = [0] * m_len
    pause_start = [None] * nplayers
    first_abort = None
    prev = []
    if go_rr_idx > 0:
        r0 = records[go_rr_idx - 1]
        for p in range(nplayers):
            w = r0[p]
            btn = (w >> 16) & 0xFFFF
            sx = (w >> 8) & 0xFF
            sy = w & 0xFF
            prev.append((btn, sx - 256 if sx >= 128 else sx, sy - 256 if sy >= 128 else sy))
    else:
        prev = [(0, 0, 0)] * nplayers

    for off in range(m_len):
        r = records[go_rr_idx + off]
        moved = 0
        sb = 0
        for p in range(nplayers):
            w = r[p]
            btn = (w >> 16) & 0xFFFF
            sx = (w >> 8) & 0xFF
            if sx >= 128:
                sx -= 256
            sy = w & 0xFF
            if sy >= 128:
                sy -= 256
            pb, psx, psy = prev[p]
            if abs(sx - psx) >= 6 or abs(sy - psy) >= 6:
                moved = 1
            is_start_edge = bool((btn & 0x1000) and not (pb & 0x1000))
            if is_start_edge:
                sb = 1
                if first_abort is None and off >= 20:
                    ps_at = pause_start[p]
                    if ps_at is None or off - ps_at > 600:
                        pause_start[p] = off
                    elif off - ps_at >= 15:
                        pause_start[p] = None  # unpaused
            if first_abort is None and pause_start[p] is not None:
                dt_p = off - pause_start[p]
                if dt_p > 600:
                    pause_start[p] = None
                elif (btn & 0xE010) == 0xE010 or (btn & 0x9030) == 0x9030:
                    first_abort = pause_start[p]
            prev[p] = (btn, sx, sy)
        stick[off] = moved
        start_e[off] = sb

    csum = [0] * (m_len + 1)
    for i in range(m_len):
        csum[i + 1] = csum[i] + stick[i]

    # Wait for combat stick motion to actually start so an opening AFK/wait at GO
    # is never mistaken for the post-match 0x18 quiet window.
    start_scan = 120
    for off in range(0, m_len - 60):
        if csum[off + 60] - csum[off] >= 6:
            start_scan = max(120, off + 120)
            break

    quiet_est = None
    for off in range(start_scan, m_len - 180):
        w = min(win, m_len - off)
        thresh = max_stick if w == win else max(3, int(max_stick * w / win))
        if w >= 240 and csum[off + w] - csum[off] <= thresh:
            reaches_eof = (off + w >= m_len)
            has_start = any(start_e[j] for j in range(off, min(m_len, off + 1200)))
            very_long = (off + 600 <= m_len and csum[off + 600] - csum[off] <= 12)
            if reaches_eof or (w == win and (has_start or very_long)):
                last_s = off
                hi = min(m_len - 1, off + 20)
                lo = max(0, off - 60)
                for j in range(hi, lo - 1, -1):
                    if stick[j]:
                        last_s = j
                        break
                quiet_est = last_s
                break

    if first_abort is not None and (quiet_est is None or first_abort < quiet_est):
        return first_abort, "abort"
    if quiet_est is not None:
        return quiet_est, "quiet"
    return m_len, "eof"


def analyze_match(m, exp=None, is_last=False, humans=None, opening_sds=None,
                  expected_frames=None, length_tolerance=LENGTH_TOLERANCE_FRAMES,
                  expected_mode=None, capped=False):
    """Return (reasons, stats) for a parsed Match.

    ``opening_sds`` may be passed from multi-candidate consensus_opening_sds()
    (a dict ``{"player": p+1, "port": p, "count": n, "frames": [...]}``);
    when omitted, single-match detect_opening_sds() is used.
    ``expected_frames`` is the krec-based match-length estimate (independent of
    match simulation); when provided, a mismatch beyond ``length_tolerance``
    raises ``length_mismatch`` (desync).
    """
    reasons = []
    stats = {"frames": m.length, "end_reason": m.end_reason,
             "good_name": m.header.good_name, "client": m.header.client_name,
             "format_version": m.header.version}
    s = m.settings
    if m.header.game_family != "smash64" or s is None or not m.has_state:
        reasons.append(Reason("no_game_state", LEVEL_SUSPECT,
                              "no smash64 game state in the file; dynamics not checked"))
        return reasons, stats
    ports = m.seated_ports()
    remix = _is_remix(m)
    L = m.length
    stats.update({
        "stage": s["stage"], "game_type": rmgr.GAME_TYPES.get(s["game_type"], s["game_type"]),
        "stocks": s["stock_setting"] + 1, "time_limit": s["time_limit"],
        "items": s["item_frequency"], "teams": s["teams"],
        "characters": [s["characters"][p] if p in ports else None for p in range(4)],
        "slot_types": m.slot_types, "placements": m.placements,
    })

    # -- impossible ids / odd settings
    for p in ports:
        c = s["characters"][p]
        if c > rmgr.CHARACTER_MAX_ID or c in (0x1B, 0x1C):
            reasons.append(Reason("bad_character", LEVEL_DESYNC,
                                  "port %d character id 0x%02X is not selectable" % (p + 1, c), 0))
        elif not remix and c > 0x0B:
            reasons.append(Reason("bad_character", LEVEL_DESYNC,
                                  "port %d character id 0x%02X is outside the vanilla roster"
                                  % (p + 1, c), 0))
        st = m.states[p]
        if len(st) and st.char[0] != c:
            reasons.append(Reason("character_mismatch", LEVEL_DESYNC,
                                  "port %d fights as 0x%02X but settings say 0x%02X"
                                  % (p + 1, st.char[0], c), 0))
    if not remix and (s["stage"] > 0x10 or s["stage"] in (0x0B, 0x0F)):
        reasons.append(Reason("bad_stage", LEVEL_DESYNC,
                              "stage id 0x%02X is not a versus stage" % s["stage"], 0))
    if len(ports) < 2:
        reasons.append(Reason("few_players", LEVEL_DESYNC, "%d seated port(s)" % len(ports), 0))
    # a krec with one human (a 1P krec) is played against CPUs: not a sign
    has_cpu = any(m.slot_types[p] == 1 for p in ports)
    stats["has_cpu"] = has_cpu
    if humans != 1 and has_cpu:
        reasons.append(Reason("cpu_slot", LEVEL_SUSPECT,
                              "a CPU player is seated; krec sessions are human-only", 0))
    if s["stock_setting"] >= ODD_STOCK_SETTING and s["game_type"] != 1:
        reasons.append(Reason("odd_stock_count", LEVEL_SUSPECT,
                              "%d stocks per player" % (s["stock_setting"] + 1), 0))
    # A match that is reset within seconds is a player backing out, not a desync.
    quick_reset = m.end_reason == 0 and L < QUICK_RESET_FRAMES
    if L < MIN_MATCH_FRAMES:
        reasons.append(Reason("tiny_match", "note" if quick_reset else LEVEL_SUSPECT,
                              "match is only %d frames" % L, 0))
    if L >= HUGE_MATCH_FRAMES:
        reasons.append(Reason("huge_match", LEVEL_SUSPECT,
                              "match is %d frames (%.1f min)" % (L, L / FPS / 60), HUGE_MATCH_FRAMES))

    # -- krec match-length consistency (Task 1) and CPU verification requirement (Task 1c)
    length_checked = False
    if expected_frames is not None:
        diff = L - expected_frames
        stats["expected_frames"] = expected_frames
        stats["length_diff"] = diff
        if not (m.end_reason == 0 and L < MIN_MATCH_FRAMES):
            length_checked = True
            if abs(diff) > length_tolerance:
                reasons.append(Reason(
                    "length_mismatch", LEVEL_DESYNC,
                    "match lasted %d frames vs krec-estimated %d (%+d frames, tolerance +/-%d)"
                    % (L, expected_frames, diff, length_tolerance),
                    min(L, expected_frames),
                ))
    else:
        stats["expected_frames"] = None
        stats["length_diff"] = None
    if has_cpu and not length_checked:
        reasons.append(Reason(
            "cpu_unverified", LEVEL_SUSPECT,
            "CPU match requires krec length verification and cannot be marked clean on heuristics alone",
            0,
        ))

    # -- ending
    # Players frequently quit out of a real match (wrong stage, rematch, etc.);
    # aborting on its own is informational only — judge the frames played instead.
    # Genuine Project64k netplay desyncs on the final EOF-cut match are classified
    # after activity + coherence analysis so we only apply the label when the match
    # actually ran in sync for a meaningful stretch first (and never on cap/timeout).
    stats["expected_mode"] = expected_mode
    stats["capped"] = bool(capped)
    stats["netplay_desync_likely"] = False
    if m.end_reason == 0:
        reasons.append(Reason("aborted", "note",
                              "match ended by abort/reset" +
                              (" (last match of the session: the krec may just end)" if is_last else ""),
                              L))
    elif s["game_type"] == 1 and s["time_limit"] < 100 and \
            abs(L - s["time_limit"] * 3600) <= TIMER_END_SLACK:
        reasons.append(Reason("timer_end", LEVEL_SUSPECT,
                              "time match ran to its %d-minute limit (%d frames)"
                              % (s["time_limit"], L), L))
    # Smash Remix can end a stock match early (pause menu, Salty Runback), so
    # this only applies to the vanilla ROM.
    if m.end_reason == 1 and not remix and s["game_type"] in (2, 3) and m.placements:
        alive = [p for p in ports if m.placements[p] >= 0]
        teams = {s["port_team"][p] if s["teams"] else p for p in alive}
        if len(teams) > 1 and not (s["game_type"] == 3 and L >= s["time_limit"] * 3600 - TIMER_END_SLACK):
            reasons.append(Reason("stock_match_no_winner", LEVEL_SUSPECT,
                                  "stock match ended with several sides alive (ports %s)"
                                  % ",".join(str(p + 1) for p in alive), L))
        if not alive:
            reasons.append(Reason("stock_match_no_winner", LEVEL_SUSPECT,
                                  "stock match ended with nobody alive", L))

    # -- opening SDs (12-character battle handicap)
    detected_osd = detect_opening_sds(m, ports)
    if opening_sds is None:
        eff_osd = detected_osd
    else:
        eff_osd = opening_sds
        # Even when consensus_opening_sds passed an opening_sd, require this match
        # itself to contain real combat after the opening SDs and clean waiting players.
        if eff_osd and eff_osd.get("frames"):
            p_osd = eff_osd.get("port", eff_osd["player"] - 1)
            fd_self = _first_damage_frame(m, ports)
            if (fd_self is None or max(eff_osd["frames"]) >= fd_self
                    or not _waiting_players_clean(m, ports, p_osd, max(eff_osd["frames"]))):
                eff_osd = None
    excused_deaths = set()
    if eff_osd and eff_osd.get("frames"):
        p_osd = eff_osd.get("port", eff_osd["player"] - 1)
        excused_deaths = {(fr, p_osd) for fr in eff_osd["frames"]}
        stats["opening_sds"] = {
            "player": p_osd + 1, "count": len(eff_osd["frames"]),
            "frames": list(eff_osd["frames"]),
        }
    else:
        stats["opening_sds"] = None

    # -- activity
    ev = []   # frames at which any port took damage
    for p in ports:
        st = m.states[p]
        d = st.damage
        fr = st.frame
        for i in range(1, len(st)):
            if d[i] > d[i - 1]:
                ev.append(fr[i])
    ev.sort()
    hit_clusters = sum(1 for a, b in zip(ev, ev[1:]) if b - a > 10) + (1 if ev else 0)
    stats["hit_clusters"] = hit_clusters
    mins = L / FPS / 60
    stats["hits_per_min"] = round(hit_clusters / mins, 1) if mins else None
    # longest stretch with nobody taking damage (after any opening handicap SDs)
    gap_start = max(eff_osd["frames"]) if (eff_osd and eff_osd.get("frames")) else 0
    ev_after = [f for f in ev if f >= gap_start]
    marks = [gap_start] + ev_after + [L]
    gap, gap_at = 0, 0
    for a, b in zip(marks, marks[1:]):
        if b - a > gap:
            gap, gap_at = b - a, a
    stats["max_damage_free_gap"] = gap
    if L >= MIN_ACTIVITY_FRAMES:
        if mins and hit_clusters / mins < MIN_HITS_PER_MIN:
            reasons.append(Reason("low_engagement", LEVEL_SUSPECT,
                                  "only %.1f hits/min (live matches show >= 13)"
                                  % (hit_clusters / mins), 0))
        if gap > MAX_DAMAGE_FREE_GAP:
            reasons.append(Reason("damage_free_gap", LEVEL_SUSPECT,
                                  "%d frames (%.0f s) with nobody taking damage"
                                  % (gap, gap / FPS), gap_at))

    # -- inputs and movement
    for p in ports:
        ins = m.inputs[p]
        if not ins:
            reasons.append(Reason("no_inputs", LEVEL_DESYNC, "port %d has no inputs" % (p + 1), 0))
            continue
        neu = sum(1 for _, b, x, y in ins if b == 0 and abs(x) < 8 and abs(y) < 8)
        frac = neu / len(ins)
        stats.setdefault("neutral_fraction", {})[str(p + 1)] = round(frac, 2)
        if frac > PORT_NEUTRAL_FRACTION and len(ins) >= MIN_ACTIVITY_FRAMES:
            reasons.append(Reason("port_idle_inputs", LEVEL_SUSPECT,
                                  "port %d is neutral on %.0f%% of frames" % (p + 1, frac * 100), 0))
    n_in = min(len(m.inputs[p]) for p in ports) if ports else 0
    run = best = best_at = 0
    for i in range(n_in):
        if all(m.inputs[p][i][1] == 0 and abs(m.inputs[p][i][2]) < 8 and abs(m.inputs[p][i][3]) < 8
               for p in ports):
            run += 1
            if run > best:
                best, best_at = run, m.inputs[ports[0]][i][0] - run + 1
        else:
            run = 0
    stats["max_all_neutral_run"] = best
    if best > MAX_NEUTRAL_RUN:
        reasons.append(Reason("all_neutral_run", LEVEL_SUSPECT,
                              "all players neutral for %d frames" % best, best_at))
    # Tiny or short aborted match with zero input activity (desynced menu-mash matches
    # like 66f28cb20303 M3 f=82 or 689ae8500102 M7 f=218, unlike real wrong-stage quits
    # where players actively move/press Start).
    if L >= 30 and (L < MIN_MATCH_FRAMES or (m.end_reason == 0 and L < QUICK_RESET_FRAMES)):
        human_ports = [p for p in ports if m.slot_types[p] == 0]
        if human_ports:
            non_neu = [
                sum(1 for _, b, x, y in m.inputs[p] if b != 0 or abs(x) >= 8 or abs(y) >= 8)
                for p in human_ports
            ]
            if all(c == 0 for c in non_neu):
                reasons.append(Reason("tiny_no_inputs", LEVEL_SUSPECT,
                                      "short/aborted match (%d frames) with zero stick or button activity" % L, 0))
            elif L >= 120 and any(c == 0 for c in non_neu):
                idle_p = human_ports[next(idx for idx, c in enumerate(non_neu) if c == 0)]
                reasons.append(Reason("tiny_no_inputs", LEVEL_SUSPECT,
                                      "short/aborted match (%d frames) where port %d has zero inputs"
                                      % (L, idle_p + 1), 0))

    stuck_best, stuck_port, stuck_at = 0, None, 0
    for p in ports:
        st = m.states[p]
        run = 0
        for i in range(1, len(st)):
            same = (st.x[i] == st.x[i - 1] and st.y[i] == st.y[i - 1]
                    and st.action[i] > rmgr.AS_DEAD_LAST and st.action[i] not in rmgr.AS_REVIVE
                    and st.stocks[i] >= 0)
            run = run + 1 if same else 0
            if run > stuck_best:
                stuck_best, stuck_port, stuck_at = run, p, st.frame[i] - run
    stats["max_stuck_run"] = stuck_best
    losses = stock_losses(m, ports)
    eval_losses = [l for l in losses if (l[0], l[1]) not in excused_deaths]
    run, unprov, run_at = unprovoked_summary(eval_losses)
    stats["deaths"] = len(losses)
    stats["unprovoked_deaths"] = unprov
    stats["max_unprovoked_run"] = run
    if stuck_best > MAX_STUCK_RUN:
        reasons.append(Reason("frozen_fighter", LEVEL_SUSPECT,
                              "port %d did not move for %d frames" % (stuck_port + 1, stuck_best),
                              stuck_at))
    ordinary = [l for l in eval_losses if l[3]]
    stats["ordinary_state_deaths"] = len(ordinary)
    max_gap, max_gap_frame = _max_unprovoked_gap(m, ports, exclude=excused_deaths)
    stats["max_death_hit_gap"] = max_gap
    if run >= UNPROVOKED_RUN or (len(eval_losses) >= UNPROVOKED_MIN_DEATHS
                                 and unprov >= UNPROVOKED_FRACTION * len(eval_losses) and unprov >= 2):
        first = next(l[0] for l in eval_losses if not l[2]) if run < UNPROVOKED_RUN else run_at
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "%d of %d stock losses with no hit in the previous %d frames "
                              "(%d in a row)" % (unprov, len(eval_losses), HIT_EVIDENCE_WINDOW, run), first))
    elif max_gap >= SEVERE_UNPROVOKED_GAP:
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "stock loss with no hit for %d frames" % max_gap, max_gap_frame))
    elif len(ordinary) >= ORDINARY_DEATH_MIN and len(ordinary) >= ORDINARY_DEATH_FRACTION * len(eval_losses):
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "%d of %d stock losses from ordinary jump/fall states, not knocked back"
                              % (len(ordinary), len(eval_losses)), ordinary[0][0]))
    if L >= DISTANCE_MIN_MATCH:
        ratio, cut = distance_shift(distance_series(m, ports))
        stats["distance_shift"] = round(ratio, 2)
        if ratio >= DISTANCE_SPLIT_RATIO:
            reasons.append(Reason("distance_shift", LEVEL_SUSPECT,
                                  "the fighters' median distance is %.1fx larger after frame %d than "
                                  "before (they stopped reacting to each other?)" % (ratio, cut), cut))

    reasons.extend(check_expectations(m, exp))

    # -- interaction coherence
    coh = analyze_coherence(m, ports, excused_deaths=excused_deaths)
    stats.update(coh)
    iscore = coh["incoherence_score"]
    tail_aimed = coh["tail_aimed_attack_rate"]
    far_whiff = coh["far_whiff_rate"]
    first_inc = coh["first_incoherent_frame"]
    short_zero = coh["short_zero_combat"]
    strong_tail_bad = (
        (tail_aimed is not None and tail_aimed <= COHERENCE_TAIL_AIMED_MAX)
        or (far_whiff is not None and far_whiff >= COHERENCE_FAR_WHIFF_MIN)
    )
    if iscore >= COHERENCE_SCORE_DESYNC or (iscore >= COHERENCE_SCORE_SUSPECT and strong_tail_bad):
        reasons.append(Reason(
            "incoherent_play", LEVEL_DESYNC,
            "sustained incoherent interaction (score=%.1f, aimed=%s, far_whiff=%s, tail_aimed=%s)"
            % (iscore, coh["aimed_attack_rate"], far_whiff, tail_aimed),
            first_inc if first_inc is not None else 0,
        ))
    elif iscore >= COHERENCE_SCORE_SUSPECT or short_zero:
        reasons.append(Reason(
            "incoherent_play", LEVEL_SUSPECT,
            "short match with zero combat or inputs" if short_zero else
            "incoherent interaction tail (score=%.1f, aimed=%s, far_whiff=%s)"
            % (iscore, coh["aimed_attack_rate"], far_whiff),
            first_inc if first_inc is not None else 0,
        ))

    # -- genuine netplay desync tail (0019 + 0021 #5 + 0024 #1)
    # Only classify an EOF-cut final match as netplay_desync_likely when it is a
    # genuine krec EOF (never a VI cap or timeout), shows positive evidence of in-sync
    # play in the opening (aimed + connected attacks and real combat), and has NO
    # non-note desync/suspect reasons firing before the incoherent onset frame.
    onset_cutoff = first_inc if first_inc is not None else L
    has_prior_err = any(
        r.level != "note"
        and r.code != "incoherent_play"
        and (r.frame is None or r.frame < onset_cutoff)
        for r in reasons
    )
    coherent_opening = (
        L >= NETPLAY_MIN_FRAMES
        and hit_clusters >= 2
        and coh["opening_aimed_attacks"] >= 3
        and coh["opening_connected_attacks"] >= 1
        and coh["opening_aimed_rate"] is not None
        and coh["opening_aimed_rate"] >= 0.60
        and (first_inc is None or first_inc >= NETPLAY_MIN_COHERENT_FRAME)
        and not short_zero
    )
    netplay_tail = bool(
        is_last and not capped and m.end_reason == 0 and expected_mode == "eof"
        and not has_cpu and not has_prior_err and coherent_opening
    )
    stats["netplay_desync_likely"] = netplay_tail
    if netplay_tail:
        reasons.append(Reason(
            "netplay_desync_likely", LEVEL_SUSPECT,
            "final match ran in sync then cut off at krec EOF with no ending or pause-quit "
            "(likely genuine netplay desync%s)"
            % (", incoherent from f%d" % first_inc if first_inc is not None else ""),
            first_inc if first_inc is not None else L,
        ))

    return reasons, stats


def verdict_of(reasons):
    desync = sum(1 for r in reasons if r.level == LEVEL_DESYNC)
    suspect = len({r.group for r in reasons if r.level == LEVEL_SUSPECT})
    if desync or suspect >= 2:
        return "desync"
    if suspect:
        return "suspect"
    return "ok"


def score_of(reasons):
    return sum(3 if r.level == LEVEL_DESYNC else 1 for r in reasons if r.level != "note")


# --- sessions ---------------------------------------------------------------

_NUM = re.compile(r"(\d+)")


def natural_key(path):
    return [int(t) if t.isdigit() else t for t in _NUM.split(os.path.basename(path))]


def session_stem(path):
    return re.sub(r"-\d+\.rmgr$", "", os.path.basename(path), flags=re.I)


def expand(paths):
    out = []
    for p in paths:
        if os.path.isdir(p):
            for root, _, files in os.walk(p):
                out += [os.path.join(root, f) for f in files if f.lower().endswith(".rmgr")]
        else:
            out.append(p)
    return sorted(out, key=natural_key)


def check_session(files, name=None, exp=None, session_frames=None, humans=None):
    """Score the .rmgr files of one session. Returns a JSON-able dict."""
    files = sorted(files, key=natural_key)
    exp = exp or {}
    parsed = []
    unreadable = []
    for f in files:
        try:
            parsed.append((f, rmgr.load(f)))
        except (rmgr.RmgrError, OSError) as e:
            unreadable.append({"file": f, "error": str(e)})
    matches = []
    for idx, (f, m) in enumerate(parsed):
        reasons, stats = analyze_match(m, exp, is_last=(idx == len(parsed) - 1), humans=humans)
        matches.append({"file": f, "index": idx + 1, "reasons": reasons, "stats": stats})

    # session-level: settings outliers against the session's usual rules
    keyed = []
    for mm, (f, m) in zip(matches, parsed):
        s = m.settings
        keyed.append((s["game_type"], s["stock_setting"], s["item_frequency"], s["time_limit"], s["teams"])
                     if s else None)
    counts = Counter(k for k in keyed if k)
    session_reasons = []
    if counts:
        mode, mode_n = counts.most_common(1)[0]
        if len(keyed) >= 4 and mode_n >= 0.6 * len(keyed):
            for mm, k in zip(matches, keyed):
                if k and k != mode:
                    mm["reasons"].append(Reason(
                        "setting_outlier", LEVEL_SUSPECT,
                        "rules %s differ from the session's usual %s"
                        % (_fmt_rules(k), _fmt_rules(mode)), 0))
    total = sum(mm["stats"]["frames"] for mm in matches)
    if session_frames:
        frac = total / session_frames
        if frac > 1.0:
            session_reasons.append(Reason(
                "matches_exceed_session", LEVEL_DESYNC,
                "matches add up to %d frames but the session is %d" % (total, session_frames)))
        elif frac < SESSION_MIN_FRACTION:
            session_reasons.append(Reason(
                "little_match_time", LEVEL_SUSPECT,
                "matches cover only %.0f%% of the session's %d frames" % (frac * 100, session_frames)))
    if not parsed:
        session_reasons.append(Reason("no_readable_files", LEVEL_DESYNC,
                                      "none of the %d file(s) could be read" % len(files)))

    for mm in matches:
        mm["verdict"] = verdict_of(mm["reasons"])
        mm["score"] = score_of(mm["reasons"])
    order = ["ok", "suspect", "desync"]
    worst = "ok"
    for mm in matches:
        if order.index(mm["verdict"]) > order.index(worst):
            worst = mm["verdict"]
    for r in session_reasons:
        v = "desync" if r.level == LEVEL_DESYNC else "suspect"
        if order.index(v) > order.index(worst):
            worst = v
    score = sum(mm["score"] for mm in matches) + score_of(session_reasons)
    if not parsed:
        score += 100
    return {
        "name": name or (session_stem(files[0]) if files else ""),
        "verdict": worst,
        "score": score,
        "match_count": len(matches),
        "total_frames": total,
        "mean_match_frames": round(total / len(matches)) if matches else 0,
        "session_frames": session_frames,
        "reasons": session_reasons,
        "matches": matches,
        "unreadable": unreadable,
    }


def _fmt_rules(k):
    gt, stk, items, tl, teams = k
    return "%s/%d stocks/items %d/time %d%s" % (
        rmgr.GAME_TYPES.get(gt, gt), stk + 1, items, tl, "/teams" if teams else "")


def to_json(obj):
    if isinstance(obj, Reason):
        return obj.to_json()
    if isinstance(obj, dict):
        return {k: to_json(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [to_json(v) for v in obj]
    return obj


def format_summary(res, verbose=False):
    lines = []
    lines.append("%s: %s (score %d; %d match(es), %d frames, mean %d)"
                 % (res["name"], res["verdict"].upper(), res["score"], res["match_count"],
                    res["total_frames"], res["mean_match_frames"]))
    for r in res["reasons"]:
        lines.append("  session: [%s] %s: %s" % (r.level, r.code, r.detail))
    for u in res["unreadable"]:
        lines.append("  UNREADABLE %s: %s" % (os.path.basename(u["file"]), u["error"]))
    for mm in res["matches"]:
        if mm["verdict"] == "ok" and not verbose:
            continue
        lines.append("  match %d %s: %s (%d frames)" % (
            mm["index"], os.path.basename(mm["file"]), mm["verdict"], mm["stats"]["frames"]))
        for r in mm["reasons"]:
            where = " @frame %d" % r.frame if r.frame is not None else ""
            lines.append("    [%s] %s%s: %s" % (r.level, r.code, where, r.detail))
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("paths", nargs="+", help=".rmgr files or directories")
    ap.add_argument("--expect", help="known rules, e.g. stock:4,items:off,mode:stock,time:3,teams:off,stage:6")
    ap.add_argument("--session-frames", type=int,
                    help="length of the source krec in frames, to sanity-check match coverage")
    ap.add_argument("--humans", type=int,
                    help="human players in the krec; 1 means CPU opponents are expected")
    ap.add_argument("--by-stem", action="store_true",
                    help="group files into sessions by '<name>-N.rmgr' stem (default: one session)")
    ap.add_argument("--name", help="session name (default: file stem)")
    ap.add_argument("--json", help="write the full report to this JSON file")
    ap.add_argument("-v", "--verbose", action="store_true", help="also list ok matches")
    a = ap.parse_args(argv)
    try:
        exp = parse_expect(a.expect)
    except ValueError as e:
        ap.error(str(e))
    files = expand(a.paths)
    if not files:
        ap.error("no .rmgr files found")
    groups = {}
    if a.by_stem:
        for f in files:
            groups.setdefault(session_stem(f), []).append(f)
    else:
        groups[a.name or session_stem(files[0])] = files
    sessions = [check_session(fs, n, exp, a.session_frames, a.humans) for n, fs in groups.items()]
    report = {"expect": exp, "sessions": to_json(sessions)}
    if a.json:
        with open(a.json, "w") as f:
            json.dump(report, f, indent=1)
    for s in sessions:
        print(format_summary(s, a.verbose))
    return 0 if all(s["verdict"] == "ok" for s in sessions) else 1


if __name__ == "__main__":
    sys.exit(main())
