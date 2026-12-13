#!/usr/bin/env python3
"""Seed-injection run: start a recorded match by a different route than the
original, optionally overwrite the RNG seed with the recorded rngSeed, feed the
recorded InputFrames, and read the match the way the live recorder does.

Route: the krec's own inputs are replayed from power-on up to the open of match
--route-open K (default 1), so the game arrives at the VS match screen with a
different pre-match history (and a different natural seed) than the target's.
At the recorder's capture point (the first callback on the VS match screen with
game_status 0 or 1) the target's MatchSettings are written over the battle state
and, unless --no-seed, sUtilsRandomSeed is set to the recorded rngSeed. From
then on the controllers return the target's InputFrames.

Writes <out>/<tag>.pkl (the harness match) and prints one JSON result line.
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


def pack(buttons, sx, sy):
    return ((buttons & 0xFFFF) << 16) | ((sx & 0xFF) << 8) | (sy & 0xFF)


def poke_settings(mem, mp, s):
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
    for port in range(4):
        base = mp + ssb.MI_PORT_BASE + port * ssb.MI_PORT_STRIDE
        mem.w8(base + ssb.PORT_CHAR, s["characters"][port])
        mem.w8(base + ssb.PORT_COSTUME, s["costumes"][port])
        if s["teams"]:  # outside team battles the recorded per-port team values are not the game's own (see README)
            mem.w8(base + ssb.PORT_TEAM, s["port_team"][port])
            mem.w8(base + ssb.PORT_TEAM_COLOR, s["team_color"][port])


def main():
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--krec", required=True)
    ap.add_argument("--rmgr", required=True, help="the live .rmgr to reproduce")
    ap.add_argument("--out", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--route-open", type=int, default=1,
                    help="follow the krec up to the open of this match number, then start the target from there")
    ap.add_argument("--no-seed", action="store_true", help="negative control: do not write the seed")
    ap.add_argument("--seed-phase", choices=("capture", "after-first-draw"), default="capture",
                    help="when to write the seed: at the recorder's capture callback, or at the first callback "
                         "after the game's first RNG draw following it (see README: the capture point's phase "
                         "relative to the stage-load draws depends on the previous match's leftover game_status)")
    ap.add_argument("--timers", help="WIND,BLINK[,MAKE_WAIT,EFFECT_ID,MAKE_QUEUE,LR]: write Dream Land whispy_wind_wait / whispy_blink_wait on the callback that records frame 0 (the missing state test)")
    ap.add_argument("--cap", type=int, default=0, help="stop after this many recorded frames (quick divergence check)")
    ap.add_argument("--scene-seed", type=int, help="write this seed on the first callback after the scene changes to the VS "
                    "match screen (before stage init draws), instead of at the recorder's capture point; implies --no-seed")
    ap.add_argument("--control", help="control.py pickle of the same match: feed the inputs the game actually received "
                    "in it (not the .rmgr InputFrames, which differ on a few frames) and also compare against it")
    ap.add_argument("--no-settings", action="store_true", help="do not write the settings either")
    ap.add_argument("--extra-frames", type=int, default=120, help="frames to run past the recorded length")
    args = ap.parse_args()
    if args.scene_seed is not None:
        args.no_seed = True
    os.makedirs(args.out, exist_ok=True)

    k = krec.load(args.krec)
    rm = R.load(args.rmgr)
    seated = rm.seated()
    nrec = len(rm.inputs[seated[0]])
    s = rm.settings
    e = common.make_emu(args, k["nplayers"])
    rr = e.rr
    words = (C.c_uint32 * (len(k["records"]) * k["nplayers"]))()
    for i, r in enumerate(k["records"]):
        for j, w in enumerate(r):
            words[i * k["nplayers"] + j] = w
    C.c_int.in_dll(rr, "rr_nplayers").value = k["nplayers"]
    C.c_int.in_dll(rr, "rr_tape_len").value = len(k["records"])
    C.c_void_p.in_dll(rr, "rr_tape").value = C.cast(words, C.c_void_p).value
    rr_mode = C.c_int.in_dll(rr, "rr_mode")
    direct = (C.c_uint32 * 4).in_dll(rr, "rr_direct")

    st = {"n": 0, "rec": None, "opened": 0, "injected": False, "result": None, "t": time.time(),
          "natural_seed": None, "seed_after": None}

    ctl = pickle.load(open(args.control, "rb")) if args.control else None

    def feed(frame):
        for port in range(4):
            direct[port] = 0
        if ctl is not None:
            if frame < len(ctl["frames"]):
                for port, got in ctl["frames"][frame]["ports"].items():
                    direct[port] = pack(got[0], got[1], got[2])
        elif frame < nrec:
            for port in seated:
                _, b, sx, sy = rm.inputs[port][frame]
                direct[port] = pack(b, sx, sy)

    def finish(match):
        if st["result"] or not st["injected"]:  # ignore route matches played before the target
            return
        i = args.tag
        match["natural_seed"] = st["natural_seed"]
        match["injected"] = st["injected"]
        with open(os.path.join(args.out, i + ".pkl"), "wb") as f:
            pickle.dump(match, f)
        res = compare.diff(match, rm)
        out = {"tag": i, "natural_seed": st["natural_seed"], "recorded_seed": s["rng_seed"],
               "seed_written": st.get("seed_written_cb"), "scene_seed_cb": st.get("scene_cb"), "open_cb": st.get("open_n"),
               "frames": res["nframes"], "first": res["first"], "per_field": res["per_field"],
               "frames_differing": res["frames_differing"], "settings_diff": res["settings"],
               "seed_changes": [x[0] for x in match["seed_log"]],
               "vs_control": None, "summary": compare.summary_line(res)}
        if ctl is not None:
            rc = compare.diff_match(match, ctl)
            out["vs_control"] = {"first": rc["first"], "frames_differing": rc["frames_differing"],
                                 "nframes": rc["nframes"], "detail": rc["detail"]}
        st["result"] = out
        e.stop()

    def cb(fi):
        rr.rr_vi()
        st["n"] += 1
        if st["rec"] is None:
            st["mem"] = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(st["mem"], {"on_close": finish})
        rec = st["rec"]
        mem = st["mem"]
        scr = mem.r8(ssb.CURRENT_SCREEN)
        if args.scene_seed is not None:
            if scr == ssb.SCREEN_VS_MATCH and st.get("pscr") != ssb.SCREEN_VS_MATCH:
                st["scene_entries"] = st.get("scene_entries", 0) + 1
                if st["scene_entries"] == args.route_open:
                    st["scene_natural"] = mem.r32(ssb.RNG_SEED)
                    mem.w32(ssb.RNG_SEED, args.scene_seed & 0xFFFFFFFF)
                    st["scene_cb"] = st["n"]
                    mi0 = ssb.read_match_info(mem)  # stale block from the previous match: poke early so stage/fighter init sees it
                    if mi0 is not None and not args.no_settings:
                        poke_settings(mem, mi0["ptr"], s)
        st["pscr"] = scr
        # the recorder's capture point: first VS-match-screen callback with status 0/1
        if (rec.state == "waiting" and mem.r8(ssb.CURRENT_SCREEN) == ssb.SCREEN_VS_MATCH):
            mi = ssb.read_match_info(mem)
            if mi is not None and mi["status"] in (0, 1):
                st["opened"] += 1
                if st["opened"] == args.route_open:
                    st["natural_seed"] = mi["seed"] & 0xFFFFFFFF
                    st["injected"] = True
                    st["open_n"] = st["n"]
                    rr_mode.value = 1
                    if not args.no_settings:
                        poke_settings(mem, mi["ptr"], s)
                    if not args.no_seed and args.seed_phase == "capture":
                        mem.w32(ssb.RNG_SEED, s["rng_seed"])
                        st["seed_written_cb"] = st["n"]
        if (st["injected"] and not args.no_seed and args.seed_phase == "after-first-draw"
                and "seed_written_cb" not in st and st["n"] > st["open_n"]
                and mem.r32(ssb.RNG_SEED) != st["natural_seed"]):
            mem.w32(ssb.RNG_SEED, s["rng_seed"])
            st["seed_written_cb"] = st["n"]
        if args.timers and rec.state == "recording" and rec.cur is not None and not rec.cur["frames"] \
                and ssb.read_match_info(mem)["status"] == 1 and not st.get("timers_done"):
            ssb.write_stage_timers(mem, [int(x) for x in args.timers.split(",")])
            st["timers_done"] = True
        rec.on_frame()
        if args.trace and (rec.state == "recording" or mem.r8(ssb.CURRENT_SCREEN) == ssb.SCREEN_VS_MATCH) and st["injected"]:
            st.setdefault("trace", []).append(common.trace_row(mem, st["n"], rec))
        if st["injected"] and rec.cur is not None and rec.state == "recording":
            feed(len(rec.cur["frames"]))
            if len(rec.cur["frames"]) > nrec + args.extra_frames or (args.cap and len(rec.cur["frames"]) >= args.cap):
                finish(rec.cur)
        elif st["injected"]:
            feed(0)

    seed_rows = []
    if args.seedtrace:
        e.enable_seed_trace(seed_rows, lambda: st["n"])
    e.set_frame_callback(cb)
    e.unlimited_speed()
    e.execute()
    if args.seedtrace:
        json.dump(seed_rows, open(args.seedtrace, "w"))
    out = st["result"] or {"tag": args.tag, "summary": "match did not finish", "natural_seed": st["natural_seed"]}
    out["elapsed_s"] = round(time.time() - st["t"], 1)
    if args.trace:
        json.dump(st.get("trace", []), open(args.trace, "w"))
    print("RESULT " + json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
