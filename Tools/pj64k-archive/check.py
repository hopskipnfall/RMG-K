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
DISTANCE_SPLIT_RATIO = 1.7       # after/before median distance; good 1.09, bad 1.85-2.77
DISTANCE_MIN_AFTER = 2400        # post-split median must also be wide (good <= 2393, bad >= 2465)
DISTANCE_MIN_SIDE = 900          # frames on each side of a split point
DISTANCE_MIN_MATCH = 3000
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


def _max_unprovoked_gap(m, ports):
    """(gap, frame) of the stock loss with the longest hit-free stretch before it."""
    best_gap, best_frame = 0, None
    for p in ports:
        st = m.states[p]
        for i in range(1, len(st)):
            if st.stocks[i] < st.stocks[i - 1]:
                gap = _frames_since_hit(st, i)
                g = st.frame[i] if gap is None else gap
                if g > best_gap:
                    best_gap, best_frame = g, st.frame[i]
    return best_gap, best_frame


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


def analyze_match(m, exp=None, is_last=False, humans=None):
    """Return (reasons, stats) for a parsed Match."""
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
    if humans != 1 and any(m.slot_types[p] == 1 for p in ports):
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

    # -- ending
    if m.end_reason == 0:
        reasons.append(Reason("aborted", "note" if (is_last or quick_reset) else LEVEL_SUSPECT,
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
    # longest stretch with nobody taking damage
    marks = [0] + ev + [L]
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
    run, unprov, run_at = unprovoked_summary(losses)
    stats["deaths"] = len(losses)
    stats["unprovoked_deaths"] = unprov
    stats["max_unprovoked_run"] = run
    if stuck_best > MAX_STUCK_RUN:
        reasons.append(Reason("frozen_fighter", LEVEL_SUSPECT,
                              "port %d did not move for %d frames" % (stuck_port + 1, stuck_best),
                              stuck_at))
    ordinary = [l for l in losses if l[3]]
    stats["ordinary_state_deaths"] = len(ordinary)
    max_gap, max_gap_frame = _max_unprovoked_gap(m, ports)
    stats["max_death_hit_gap"] = max_gap
    if run >= UNPROVOKED_RUN or (len(losses) >= UNPROVOKED_MIN_DEATHS
                                 and unprov >= UNPROVOKED_FRACTION * len(losses) and unprov >= 2):
        first = next(l[0] for l in losses if not l[2]) if run < UNPROVOKED_RUN else run_at
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "%d of %d stock losses with no hit in the previous %d frames "
                              "(%d in a row)" % (unprov, len(losses), HIT_EVIDENCE_WINDOW, run), first))
    elif max_gap >= SEVERE_UNPROVOKED_GAP:
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "stock loss with no hit for %d frames" % max_gap, max_gap_frame))
    elif len(ordinary) >= ORDINARY_DEATH_MIN and len(ordinary) >= ORDINARY_DEATH_FRACTION * len(losses):
        reasons.append(Reason("unprovoked_deaths", LEVEL_SUSPECT,
                              "%d of %d stock losses from ordinary jump/fall states, not knocked back"
                              % (len(ordinary), len(losses)), ordinary[0][0]))
    if L >= DISTANCE_MIN_MATCH:
        ratio, cut = distance_shift(distance_series(m, ports))
        stats["distance_shift"] = round(ratio, 2)
        if ratio >= DISTANCE_SPLIT_RATIO:
            reasons.append(Reason("distance_shift", LEVEL_SUSPECT,
                                  "the fighters' median distance is %.1fx larger after frame %d than "
                                  "before (they stopped reacting to each other?)" % (ratio, cut), cut))

    reasons.extend(check_expectations(m, exp))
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
