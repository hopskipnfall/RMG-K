#!/usr/bin/env python3
"""Seed-injection re-simulation runner (JP, US, and Smash Remix 2.0.1; fv3 and fv4).

Starts a recorded match by a DIFFERENT route than the original (either following a
--krec tape up to --route-open K, or using the built-in screen-driven --route-script
with configurable --route-delay), overwrites MatchSettings (plus Remix toggles/stocks)
and sSYUtilsRandomSeed at the battle-screen switch (CURRENT_SCREEN == 0x16), feeds
the recorded InputFrames (and fv4 countdown + PauseFrames with --v4-feed), and diffs
every frame against the recorded .rmgr.

Writes <out>/<tag>.pkl (the harness match) and prints one JSON `RESULT {...}` line.
"""
import argparse
import ctypes as C
import json
import os
import pickle
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import krec
import ssb
import common
import compare
import rmgr_read as R

BTN = {
    "A": 0x8000, "B": 0x4000, "Z": 0x2000, "START": 0x1000,
    "DU": 0x0800, "DD": 0x0400, "DL": 0x0200, "DR": 0x0100,
    "L": 0x0020, "R": 0x0010,
    "CU": 0x0008, "CD": 0x0004, "CL": 0x0002, "CR": 0x0001,
}

# SCKind screen IDs (identical across JP, US, and Remix 2.0.1)
SCR_TITLE = 0x01
SCR_MODE_SELECT = 0x07
SCR_VS_MODE = 0x09
SCR_VS_OPTIONS = 0x0A
SCR_VS_CSS = 0x10
SCR_STAGE_SELECT = 0x15
SCR_VS_BATTLE = 0x16
SCR_RESULTS = 0x18


def pack(buttons, sx=0, sy=0):
    return ((buttons & 0xFFFF) << 16) | ((sx & 0xFF) << 8) | (sy & 0xFF)


class MenuDriver:
    """Screen-driven controller navigator from power-on to VS_BATTLE (0x16).

    Watches CURRENT_SCREEN so it works cleanly across JP, US, and Remix 2.0.1
    without fragile absolute frame counts. `extra_delay` adds idle frames on the
    Title screen so Route B arrives with a different natural RNG seed and
    Global.frame_counter % 64.
    """

    def __init__(self, region="jp", extra_delay=0, css_dx=0, stage_taps=()):
        self.region = region
        self.extra_delay = extra_delay
        self.css_dx = css_dx
        self.stage_taps = list(stage_taps)  # list of (sx, sy) directional taps on Stage Select
        self.last_scr = None
        self.scr_age = 0

    def step(self, scr):
        if scr != self.last_scr:
            self.last_scr = scr
            self.scr_age = 0
        else:
            self.scr_age += 1
        t = self.scr_age
        ws = [0, 0, 0, 0]

        # Intro / N64 logo / demo screens -> periodically tap START to reach Title
        if scr >= 0x1B or scr == 0x17:
            if t >= 30 and (t % 20) < 3:
                ws[0] = pack(BTN["START"])
            return ws

        if scr == SCR_TITLE:
            fire = 60 + self.extra_delay
            if fire <= t < fire + 3 or (t > fire + 30 and (t % 30) < 3):
                ws[0] = pack(BTN["START"])
            return ws

        if scr == SCR_MODE_SELECT:
            # Cursor starts on 1P Mode; move down once to VS Mode, then A
            if 35 <= t < 39:
                ws[0] = pack(0, 0, -80)
            elif 50 <= t < 53 or (t > 80 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == SCR_VS_MODE:
            # Cursor starts on VS Start; press A
            if 35 <= t < 38 or (t > 70 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == SCR_VS_CSS:
            # Both P1 and P2 press A to grab/activate their puck, move UP onto portraits,
            # press A to drop, then P1 presses START (works for JP, US, and Remix).
            if 20 <= t < 23:
                ws[0] = pack(BTN["A"])
            if 30 <= t < 33:
                ws[1] = pack(BTN["A"])
            if 45 <= t < 75:
                ws[0] = pack(0, self.css_dx, 70)
                ws[1] = pack(0, 0, 70)
            if 90 <= t < 93:
                ws[0] = pack(BTN["A"])
                ws[1] = pack(BTN["A"])
            if 130 <= t < 133 or (t > 160 and (t % 30) < 3):
                ws[0] = pack(BTN["START"])
            return ws

        if scr == SCR_STAGE_SELECT:
            # Apply optional directional taps (each 12 frames apart), then press A
            base = 35
            for idx, (sx, sy) in enumerate(self.stage_taps):
                st_f = base + idx * 14
                if st_f <= t < st_f + 4:
                    ws[0] = pack(0, sx, sy)
                    return ws
            confirm = base + len(self.stage_taps) * 14 + 12
            if confirm <= t < confirm + 3 or (t > confirm + 30 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == SCR_RESULTS:
            if t >= 45 and (t % 20) < 3:
                ws[0] = pack(BTN["START"])
            return ws

        return ws


def poke_settings(mem, mp, s, full_ports=False):
    """Write the recorded MatchSettings over the battle state (the match info block)."""
    mem.w8(mp + ssb.MI_STAGE_ID, s["stage"])
    mem.w8(mp + ssb.MI_TEAMS, s["teams"])
    mem.w8(mp + ssb.MI_GAME_TYPE, s["game_type"])
    mem.w8(mp + ssb.MI_TIME_LIMIT, s["time_limit"])
    mem.w8(mp + ssb.MI_STOCK_COUNT, s["stock_setting"])
    mem.w8(mp + ssb.MI_HANDICAP_MODE, s["handicap_mode"])
    mem.w8(mp + ssb.MI_TEAM_ATTACK, s["team_attack"])
    mem.w8(mp + ssb.MI_DAMAGE_RATIO, s["damage_ratio"])
    mem.w8(mp + ssb.MI_ITEM_FREQ, s["item_frequency"])
    if full_ports and "slot_types" in s:
        humans = sum(1 for t in s["slot_types"] if t == 0)
        cpus = sum(1 for t in s["slot_types"] if t == 1)
        mem.w8(mp + ssb.MI_PL_COUNT, humans)
        mem.w8(mp + ssb.MI_CP_COUNT, cpus)
    for port in range(4):
        base = mp + ssb.MI_PORT_BASE + port * ssb.MI_PORT_STRIDE
        if full_ports and "slot_types" in s:
            mem.w8(base + ssb.PORT_SLOT_TYPE, s["slot_types"][port])
            mem.w8(base + ssb.PORT_TAG, port if s["slot_types"][port] == 0 else 4)
            if s["slot_types"][port] == 2:
                continue
        mem.w8(base + ssb.PORT_CHAR, s["characters"][port])
        mem.w8(base + ssb.PORT_COSTUME, s["costumes"][port])
        if full_ports or s["teams"]:
            mem.w8(base + ssb.PORT_TEAM_ID, s["port_team"][port] if s["teams"] else (0, 0, 1, 1)[port])
            mem.w8(base + ssb.PORT_TEAM, s["port_team"][port])
            mem.w8(base + ssb.PORT_TEAM_COLOR, s["team_color"][port])
        if full_ports:
            # Replay.cpp leaves portHandicap/portCpuLevel at 0 when the file opens
            # during pre-match countdown (before fighters spawn). Never overwrite
            # the game's default handicap (9 = FTCOMMON_HANDICAP_DEFAULT) with 0!
            if s["port_cpu_level"][port]:
                mem.w8(base + ssb.PORT_CPU_LEVEL, s["port_cpu_level"][port])
            if s["port_handicap"][port]:
                mem.w8(base + ssb.PORT_HANDICAP, s["port_handicap"][port])


def apply_remix_state(mem, s, first_stocks=None, remix_settings=None,
                      require_complete=False, capture_sources=None,
                      allow_fallback=False, malformed=None):
    """Apply Remix-only state: fv5 RemixSettings (0x0F) kinds 0/1/2 when present,
    falling back to legacy 39 toggles and first_stocks for fv <= 4."""
    if ssb.REGION != "remix":
        return
    if remix_settings or require_complete or malformed:
        ssb.write_remix_settings(
            mem, remix_settings,
            require_complete=require_complete,
            capture_sources=capture_sources,
            allow_fallback=allow_fallback,
            malformed=malformed,
        )
    if (not remix_settings or 0 not in remix_settings) and s.get("toggles"):
        ssb.write_toggles(mem, s["toggles"])
    if (not remix_settings or 1 not in remix_settings or 2 not in remix_settings) and first_stocks:
        for port, stocks in first_stocks.items():
            if stocks is not None and stocks >= 0:
                mem.w32(ssb.STOCKMODE_TABLE + port * 4, 2)  # manual
                mem.w8(ssb.STOCK_COUNT_TABLE + port, stocks + 1)


def main():
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--krec", help="krec tape to follow up to --route-open (omit to use --route-script)")
    ap.add_argument("--route-script", action="store_true",
                    help="use built-in screen-driven menu route from power-on instead of a --krec tape")
    ap.add_argument("--route-delay", type=int, default=37,
                    help="extra idle frames on Title screen for --route-script (default 37, not a multiple of 64)")
    ap.add_argument("--route-css-dx", type=int, default=0,
                    help="optional stick-x hold frames on CSS for --route-script so route picks a different character")
    ap.add_argument("--rmgr", required=True, help="the live/exported .rmgr to reproduce")
    ap.add_argument("--out", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--route-open", type=int, default=1,
                    help="follow the route up to the open of this match number, then start the target from there")
    ap.add_argument("--no-seed", action="store_true", help="negative control: do not write the seed")
    ap.add_argument("--seed-phase", choices=("capture", "after-first-draw"), default="capture",
                    help="when to write the seed if --scene-seed is not used")
    ap.add_argument("--timers", help="WIND,BLINK[,MAKE_WAIT,EFFECT_ID,MAKE_QUEUE,LR]: write Dream Land timers at frame 0")
    ap.add_argument("--cap", type=int, default=0, help="stop after this many recorded frames")
    ap.add_argument("--scene-seed", type=int, help="write this seed on the first callback on the VS match screen")
    ap.add_argument("--use-rmgr-scene-seed", action="store_true",
                    help="use MatchSettings.scene_seed from the .rmgr as --scene-seed")
    ap.add_argument("--v4-feed", action="store_true",
                    help="feed v4 countdown InputFrames (-N..-1) and PauseFrames (0x0D) per RMGR_SPEC 5.1")
    ap.add_argument("--control", help="control.py pickle of the same match: feed its inputs and also compare against it")
    ap.add_argument("--no-settings", action="store_true", help="do not write settings")
    ap.add_argument("--no-toggles", action="store_true", help="Remix: do not write Toggles.asm live values")
    ap.add_argument("--allow-remix-fallback", action="store_true",
                    help="Remix: warn instead of refusing when RemixSettings captureSource == 1 (file-open fallback)")
    ap.add_argument("--frame-counter", type=int, default=None,
                    help="Remix diagnostic: overwrite Global.frame_counter (0x8003CB30) at scene entry")
    ap.add_argument("--item-toggles", type=lambda v: int(v, 0), default=None,
                    help="Diagnostic: overwrite SCBattleState.item_toggles (*MATCH_INFO_PTR + 0x0C, u32) at scene entry")
    ap.add_argument("--item-toggles-ext", type=lambda v: int(v, 0), default=None,
                    help="Remix diagnostic: overwrite Item.EXTENDED_ENABLED_BITMASK (0x8044571C, u32) at scene entry")
    ap.add_argument("--extra-frames", type=int, default=120, help="frames to run past the recorded length")
    ap.add_argument("--max-route-frames", type=int, default=8000, help="abort if route hasn't entered battle by this VI")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    rm = R.load(args.rmgr)
    region = common.resolve_region(args, good_name=rm.good_name)
    if args.use_rmgr_scene_seed:
        assert rm.settings.get("scene_seed_valid"), "rmgr has no valid scene_seed"
        args.scene_seed = rm.settings["scene_seed"]
    if args.scene_seed is not None:
        args.no_seed = True
    if not args.krec and not args.route_script:
        args.route_script = True

    seated = rm.seated()
    human_seated = [p for p in seated if rm.slot_types[p] == 0]
    cd_frames = sorted(rm.countdown_inputs.keys())
    # Pre-entry VI count (EntryNull, action 5) can vary by +-1 across routes, while
    # the entry->GO span is fixed. Anchor countdown feeding on the first countdown
    # frame where any seated fighter leaves EntryNull so frame -1 -> 0 aligns cleanly.
    ACTION_ENTRY_NULL = 5
    rm_act_idx = compare._IDX["action"]
    rec_act_idx = ssb.STATE_FIELDS.index("action")
    cd_anchor = None
    for f in sorted(rm.countdown_states.keys()):
        if any(tup[rm_act_idx] != ACTION_ENTRY_NULL for tup in rm.countdown_states[f].values()):
            cd_anchor = f
            break
    nrec = len(rm.inputs[seated[0]]) if seated and seated[0] in rm.inputs else 0
    s = dict(rm.settings)
    s["slot_types"] = list(rm.slot_types)
    first_stocks = {}
    for p in seated:
        if p in rm.states and rm.states[p]:
            first_stocks[p] = rm.states[p][0][compare._IDX["stocks"]]

    if args.krec:
        k = krec.load(args.krec)
        nplayers = k["nplayers"]
    else:
        k = None
        nplayers = max(2, max(seated) + 1 if seated else 2)

    e = common.make_emu(args, nplayers, save_data=rm.save_data)
    rr = e.rr
    rr_mode = C.c_int.in_dll(rr, "rr_mode")
    direct = (C.c_uint32 * 4).in_dll(rr, "rr_direct")
    if k is not None:
        words = (C.c_uint32 * (len(k["records"]) * k["nplayers"]))()
        for i, r in enumerate(k["records"]):
            for j, w in enumerate(r):
                words[i * k["nplayers"] + j] = w
        C.c_int.in_dll(rr, "rr_nplayers").value = k["nplayers"]
        C.c_int.in_dll(rr, "rr_tape_len").value = len(k["records"])
        C.c_void_p.in_dll(rr, "rr_tape").value = C.cast(words, C.c_void_p).value
        rr_mode.value = 0
        driver = None
    else:
        rr_mode.value = 1
        driver = MenuDriver(region=region, extra_delay=args.route_delay, css_dx=args.route_css_dx)

    full_ports = (region == "remix") or (driver is not None)
    use_v4_recorder = args.v4_feed or (rm.family_version >= 4)
    use_v5_recorder = rm.family_version >= 5
    use_v6_recorder = rm.family_version >= 6
    use_v7_recorder = rm.family_version >= 7
    fc_inject = args.frame_counter
    switch_seen = (rm.settings.get("scene_seed_valid")
                   or rm.settings.get("scene_seed", 0) != 0
                   or rm.settings.get("scene_seed_prev", 0) != 0
                   or rm.settings.get("scene_frame_counter", 0) != 0)
    if (fc_inject is None and ssb.GLOBAL_FRAME_COUNTER is not None
            and switch_seen and "scene_frame_counter" in rm.settings):
        fc_inject = rm.settings["scene_frame_counter"]
    it_lo_inject = args.item_toggles
    it_hi_inject = args.item_toggles_ext
    if "item_toggles" in rm.settings:
        if it_lo_inject is None:
            it_lo_inject = rm.settings["item_toggles"] & 0xFFFFFFFF
        if it_hi_inject is None and ssb.REGION == "remix":
            it_hi_inject = (rm.settings["item_toggles"] >> 32) & 0xFFFFFFFF

    st = {
        "n": 0, "rec": None, "opened": 0, "injected": False, "result": None, "t": time.time(),
        "natural_seed": None, "seed_after": None, "cd_seen": 0, "cd_f": None, "pause_done": 0, "pauses_fed": 0,
        "scene_frame_counter": None,
    }
    ctl = pickle.load(open(args.control, "rb")) if args.control else None

    def feed_neutral():
        for port in range(4):
            direct[port] = 0

    def feed_ongoing(frame):
        feed_neutral()
        if frame < nrec:
            ports_to_feed = human_seated if args.v4_feed else seated
            for port in ports_to_feed:
                _, b, sx, sy = rm.inputs[port][frame]
                direct[port] = pack(b, sx, sy)

    def feed_countdown(cd_frame):
        feed_neutral()
        row = rm.countdown_inputs.get(cd_frame, {})
        for port, (b, sx, sy) in row.items():
            direct[port] = pack(b, sx, sy)

    def feed_pause(frame, pidx):
        feed_neutral()
        row = rm.pauses[frame][pidx]
        for port, (b, sx, sy, _pp) in row.items():
            direct[port] = pack(b, sx, sy)
        st["pauses_fed"] += 1

    def feed_legacy(frame):
        feed_neutral()
        if ctl is not None:
            if frame < len(ctl["frames"]):
                for port, got in ctl["frames"][frame]["ports"].items():
                    direct[port] = pack(got[0], got[1], got[2])
        elif frame < nrec:
            for port in seated:
                _, b, sx, sy = rm.inputs[port][frame]
                direct[port] = pack(b, sx, sy)

    def finish(match):
        if st["result"] or not st["injected"]:
            return
        i = args.tag
        match["natural_seed"] = st["natural_seed"]
        match["injected"] = st["injected"]
        with open(os.path.join(args.out, i + ".pkl"), "wb") as f:
            pickle.dump(match, f)
        res = compare.diff(match, rm)
        out = {
            "tag": i, "region": region, "natural_seed": st["natural_seed"],
            "scene_natural": st.get("scene_natural"),
            "recorded_seed": s["rng_seed"], "scene_seed": args.scene_seed,
            "scene_frame_counter": st["scene_frame_counter"],
            "seed_written": st.get("seed_written_cb"), "scene_seed_cb": st.get("scene_cb"),
            "open_cb": st.get("open_n"), "cd_seen": st.get("cd_seen"), "pauses_fed": st.get("pauses_fed"),
            "status_log": match["status_log"], "frames": res["nframes"],
            "first": res["first"], "per_field": res["per_field"], "detail": res["detail"],
            "frames_differing": res["frames_differing"], "settings_diff": res["settings"],
            "pauses_diff": res["pauses_diff"], "rng_seeds_diff": res["rng_seeds_diff"],
            "seed_changes": [x[0] for x in match["seed_log"]],
            "vs_control": None, "summary": compare.summary_line(res),
        }
        if ctl is not None:
            rc = compare.diff_match(match, ctl)
            out["vs_control"] = {
                "first": rc["first"], "frames_differing": rc["frames_differing"],
                "nframes": rc["nframes"], "detail": rc["detail"],
            }
        st["result"] = out
        e.stop()

    def cb(fi):
        rr.rr_vi()
        st["n"] += 1
        if st["rec"] is None:
            st["mem"] = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(
                st["mem"], {"on_close": finish},
                v4=use_v4_recorder, v5=use_v5_recorder, v6=use_v6_recorder, v7=use_v7_recorder,
            )
        rec = st["rec"]
        mem = st["mem"]
        scr = mem.r8(ssb.CURRENT_SCREEN)
        if args.scene_seed is not None:
            if scr == ssb.SCREEN_VS_MATCH and st.get("pscr") != ssb.SCREEN_VS_MATCH:
                st["scene_entries"] = st.get("scene_entries", 0) + 1
                if st["scene_entries"] == args.route_open:
                    st["scene_natural"] = mem.r32(ssb.RNG_SEED)
                    st["scene_frame_counter"] = ssb.read_frame_counter(mem)
                    mem.w32(ssb.RNG_SEED, args.scene_seed & 0xFFFFFFFF)
                    if fc_inject is not None and ssb.GLOBAL_FRAME_COUNTER is not None:
                        mem.w32(ssb.GLOBAL_FRAME_COUNTER, fc_inject & 0xFFFFFFFF)
                    st["scene_cb"] = st["n"]
                    mi0 = ssb.read_match_info(mem)
                    if mi0 is not None and not args.no_settings:
                        if not args.no_toggles:
                            apply_remix_state(
                                mem, s, first_stocks,
                                remix_settings=rm.remix_settings,
                                require_complete=(rm.family_version >= 5),
                                capture_sources=rm.remix_settings_capture_source,
                                allow_fallback=args.allow_remix_fallback,
                                malformed=rm.remix_settings_malformed,
                            )
                        poke_settings(mem, mi0["ptr"], s, full_ports=full_ports)
                        if it_lo_inject is not None:
                            mem.w32(mi0["ptr"] + ssb.MI_ITEM_TOGGLES, it_lo_inject & 0xFFFFFFFF)
                        if it_hi_inject is not None and ssb.REGION == "remix":
                            mem.w32(ssb.ADDR_ITEM_TOGGLES_EXT, it_hi_inject & 0xFFFFFFFF)
        st["pscr"] = scr
        # Recorder open point: first VS-match-screen callback with status 0/1
        if rec.state == "waiting" and scr == ssb.SCREEN_VS_MATCH:
            mi = ssb.read_match_info(mem)
            if mi is not None and mi["status"] in (0, 1):
                st["opened"] += 1
                if st["opened"] == args.route_open:
                    st["natural_seed"] = mi["seed"] & 0xFFFFFFFF
                    st["injected"] = True
                    st["open_n"] = st["n"]
                    rr_mode.value = 1
                    if not args.no_settings:
                        if not args.no_toggles and st.get("scene_cb") is None:
                            apply_remix_state(
                                mem, s, first_stocks,
                                remix_settings=rm.remix_settings,
                                require_complete=(rm.family_version >= 5),
                                capture_sources=rm.remix_settings_capture_source,
                                allow_fallback=args.allow_remix_fallback,
                                malformed=rm.remix_settings_malformed,
                            )
                        poke_settings(mem, mi["ptr"], s, full_ports=full_ports)
                        if it_lo_inject is not None:
                            mem.w32(mi["ptr"] + ssb.MI_ITEM_TOGGLES, it_lo_inject & 0xFFFFFFFF)
                        if it_hi_inject is not None and ssb.REGION == "remix":
                            mem.w32(ssb.ADDR_ITEM_TOGGLES_EXT, it_hi_inject & 0xFFFFFFFF)
                    if not args.no_seed and args.seed_phase == "capture":
                        mem.w32(ssb.RNG_SEED, s["rng_seed"])
                        st["seed_written_cb"] = st["n"]
        if (st["injected"] and not args.no_seed and args.seed_phase == "after-first-draw"
                and "seed_written_cb" not in st and st["n"] > st["open_n"]
                and mem.r32(ssb.RNG_SEED) != st["natural_seed"]):
            mem.w32(ssb.RNG_SEED, s["rng_seed"])
            st["seed_written_cb"] = st["n"]
        if (args.timers and rec.state == "recording" and rec.cur is not None and not rec.cur["frames"]
                and ssb.read_match_info(mem)["status"] == 1 and not st.get("timers_done")):
            ssb.write_stage_timers(mem, [int(x) for x in args.timers.split(",")])
            st["timers_done"] = True

        rec.on_frame()

        if args.trace and (rec.state == "recording" or scr == ssb.SCREEN_VS_MATCH) and st["injected"]:
            st.setdefault("trace", []).append(common.trace_row(mem, st["n"], rec))

        if st["injected"] and rec.cur is not None and rec.state == "recording":
            if args.v4_feed:
                mi_now = ssb.read_match_info(mem)
                gst = mi_now["status"] if mi_now is not None else -1
                nf = len(rec.cur["frames"])
                if gst == 0:
                    if ssb.has_all_valid_seated_fighters(mem, mi_now["ptr"]):
                        st["cd_seen"] += 1
                        if cd_anchor is not None and st["cd_f"] is None:
                            cur_cd = rec.cur["countdown_frames"][-1] if rec.cur["countdown_frames"] else None
                            if cur_cd is not None and any(
                                got[3][rec_act_idx] != ACTION_ENTRY_NULL for got in cur_cd["ports"].values()
                            ):
                                st["cd_f"] = cd_anchor
                        elif st["cd_f"] is not None:
                            st["cd_f"] += 1

                        if st["cd_f"] is not None:
                            next_f = st["cd_f"] + 1
                            if next_f < 0:
                                feed_countdown(next_f)
                            else:
                                feed_ongoing(0)
                        elif st["cd_seen"] < len(cd_frames):
                            feed_countdown(cd_frames[st["cd_seen"]])
                        else:
                            feed_ongoing(0)
                    else:
                        feed_neutral()
                elif gst == 1:
                    st["pause_done"] = 0
                    last_f = nf - 1
                    if last_f in rm.pauses and 0 in rm.pauses[last_f]:
                        feed_pause(last_f, 0)
                    else:
                        feed_ongoing(nf)
                elif gst in (2, 3):
                    st["pause_done"] += 1
                    last_f = nf - 1
                    if last_f in rm.pauses and st["pause_done"] in rm.pauses[last_f]:
                        feed_pause(last_f, st["pause_done"])
                    elif last_f >= nrec - 1 and rm.end_reason == 0:
                        # Match was aborted/quit while paused (e.g. A+B+R+Z reset) and all
                        # recorded pause frames have been replayed.
                        finish(rec.cur)
                        return
                    else:
                        feed_ongoing(nf)
                else:
                    feed_neutral()
            else:
                feed_legacy(len(rec.cur["frames"]))
            if len(rec.cur["frames"]) > nrec + args.extra_frames or (args.cap and len(rec.cur["frames"]) >= args.cap):
                finish(rec.cur)
        elif st["injected"]:
            feed_neutral() if args.v4_feed else feed_legacy(0)
        elif driver is not None:
            ws = driver.step(scr)
            for port in range(4):
                direct[port] = ws[port]
            if st["n"] >= args.max_route_frames:
                e.stop()

    seed_rows = []
    if args.seedtrace:
        e.enable_seed_trace(seed_rows, lambda: st["n"])
    e.set_frame_callback(cb)
    e.unlimited_speed()
    e.execute()
    if args.seedtrace:
        json.dump(seed_rows, open(args.seedtrace, "w"))
    out = st["result"] or {"tag": args.tag, "region": region, "summary": "match did not finish",
                           "natural_seed": st["natural_seed"], "last_vi": st["n"]}
    out["elapsed_s"] = round(time.time() - st["t"], 1)
    if args.trace:
        json.dump(st.get("trace", []), open(args.trace, "w"))
    print("RESULT " + json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
