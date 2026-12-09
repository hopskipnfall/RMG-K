#!/usr/bin/env python3
"""Re-simulate a Smash Remix .rmgr on the Smash Remix ROM itself.

Reaches a Remix VS battle from power-on with scripted controller input (title -> main
menu -> VS mode -> character select -> stage select -> battle), then, on the first
frame callback where the current screen is the VS battle (before stage setup runs),
writes the recording's match setup and its scene seed. The recorded InputFrames are fed
from the recorder's open onwards and every StateFrame field is compared on every frame.

No fighter state is patched: frame 0 has to match by itself.

    python3 -I remix_run.py --core ... --rsp ... --gfx nullgfx.so --input rr_input.so --rom Remix.z64 \
        --workdir W --rmgr M.rmgr --out OUT --tag T --k K [--cpu 2]

Writes OUT/TAG.pkl and prints one JSON `RESULT` line.
"""
import argparse
import ctypes as C
import json
import os
import pickle
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common
import compare
import remix
import rmgr_read as R
import ssb

BTN = {"A": 0x8000, "B": 0x4000, "Z": 0x2000, "START": 0x1000, "DU": 0x0800, "DD": 0x0400, "DL": 0x0200,
       "DR": 0x0100, "L": 0x0020, "R": 0x0010, "CU": 0x0008, "CD": 0x0004, "CL": 0x0002, "CR": 0x0001}

# Menu route, found by trial (see REMIX_BASELINE.md): (first frame, port, buttons, stick x, stick y, frames held).
# The game reaches the title at ~frame 760 and the VS battle screen at ~frame 1900.
#   main menu -> stick down -> A (VS Mode) -> A (VS Start) -> both pucks up onto a portrait, A -> Start
#   (character select) -> A (stage select) -> battle.
ROUTE = [
    (900, 0, "START", 0, 0, 3),
    (1000, 0, "", 0, -80, 4),
    (1050, 0, "A", 0, 0, 3),
    (1200, 0, "A", 0, 0, 3),
    (1210, 1, "A", 0, 0, 3),
    (1250, 0, "", 0, 70, 30),
    (1250, 1, "", 0, 70, 30),
    (1330, 0, "A", 0, 0, 3),
    (1330, 1, "A", 0, 0, 3),
    (1500, 0, "START", 0, 0, 3),
    (1900, 0, "A", 0, 0, 3),
]

# Remix StockMode.asm tables (found from the jal at 0x8018D4B4, see REMIX_BASELINE.md)
STOCKMODE_TABLE = 0x8050CD40     # 4 words: 0 default, 1 last, 2 manual
STOCK_COUNT_TABLE = 0x8050CD50   # 4 bytes (manual stock count per port)


def pack(buttons, sx, sy):
    return ((buttons & 0xFFFF) << 16) | ((sx & 0xFF) << 8) | (sy & 0xFF)


def route_word(frame, port):
    w = 0
    for (f, p, b, sx, sy, dur) in ROUTE:
        if p == port and f <= frame < f + dur:
            bb = 0
            for n in filter(None, b.split("+")):
                bb |= BTN[n]
            w = pack(bb, sx, sy)
    return w


def poke_settings(mem, mp, s, port_stocks=None):
    """Write the recorded MatchSettings over the battle state (MatchInfo block)."""
    mem.w8(mp + ssb.MI_STAGE_ID, s["stage"])
    mem.w8(mp + ssb.MI_TEAMS, s["teams"])
    mem.w8(mp + ssb.MI_GAME_TYPE, s["game_type"])
    mem.w8(mp + ssb.MI_TIME_LIMIT, s["time_limit"])
    mem.w8(mp + ssb.MI_STOCK_COUNT, s["stock_setting"])
    mem.w8(mp + ssb.MI_HANDICAP_MODE, s["handicap_mode"])
    mem.w8(mp + ssb.MI_TEAM_ATTACK, s["team_attack"])
    mem.w8(mp + ssb.MI_DAMAGE_RATIO, s["damage_ratio"])
    mem.w8(mp + ssb.MI_ITEM_FREQ, s["item_frequency"])
    humans = sum(1 for t in s["slot_types"] if t == 0)
    cpus = sum(1 for t in s["slot_types"] if t == 1)
    mem.w8(mp + 0x04, humans)   # SCBattleState.pl_count
    mem.w8(mp + 0x05, cpus)     # SCBattleState.cp_count
    for port in range(4):
        base = mp + ssb.MI_PORT_BASE + port * ssb.MI_PORT_STRIDE
        mem.w8(base + ssb.PORT_SLOT_TYPE, s["slot_types"][port])
        if s["slot_types"][port] == 2:
            continue
        mem.w8(base + ssb.PORT_CHAR, s["characters"][port])
        mem.w8(base + ssb.PORT_COSTUME, s["costumes"][port])
        mem.w8(base + ssb.PORT_TEAM, s["port_team"][port])
        mem.w8(base + ssb.PORT_TEAM_COLOR, s["team_color"][port])
        mem.w8(base + 0x00, s["port_cpu_level"][port])   # SCPlayerData.level
        mem.w8(base + 0x01, s["port_handicap"][port])    # SCPlayerData.handicap


def apply_remix_state(mem, s, first_stocks):
    """Remix-only state: the Toggles.asm live values and the per-port starting stocks."""
    for addr, v in zip(ssb.REMIX_TOGGLE_ADDRS, s["toggles"]):
        mem.w32(addr, v)
    # per-port starting stocks: StockMode manual mode where the recorded frame-0 stocks differ from the setting
    for port in range(4):
        mem.w32(STOCKMODE_TABLE + 4 * port, 0)
        mem.w8(STOCK_COUNT_TABLE + port, 0xFF)
    for port, st in first_stocks.items():
        if st != s["stock_setting"]:
            mem.w32(STOCKMODE_TABLE + 4 * port, 2)
            mem.w8(STOCK_COUNT_TABLE + port, st)


def main():
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--rmgr", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--k", type=int, default=0,
                    help="scene seed = the file's rngSeed stepped back this many LCG draws")
    ap.add_argument("--cap", type=int, default=0, help="stop after this many recorded frames")
    ap.add_argument("--extra-frames", type=int, default=120, help="frames to run past the recorded length")
    ap.add_argument("--no-toggles", action="store_true", help="do not write the Remix toggles (negative control)")
    ap.add_argument("--no-stocks", action="store_true", help="do not write the per-port stocks")
    ap.add_argument("--no-seed", action="store_true")
    ap.add_argument("--late", type=int, default=0, help="write the setup this many callbacks after the screen switch")
    ap.add_argument("--pre-trace", help="json: per-callback status/fighter state from the screen switch to the open")
    args = ap.parse_args()
    ssb.set_region("remix")
    os.makedirs(args.out, exist_ok=True)

    rm = R.load(args.rmgr)
    seated = rm.seated()
    nrec = len(rm.inputs[seated[0]])
    s = rm.settings
    s["slot_types"] = list(rm.slot_types)
    first_stocks = {p: rm.states[p][0][R.STATE_NAMES.index("stocks")] for p in seated}
    scene_seed = remix.step_back(s["rng_seed"], args.k)

    e = common.make_emu(args, 4)
    rr = e.rr
    C.c_int.in_dll(rr, "rr_mode").value = 1
    direct = (C.c_uint32 * 4).in_dll(rr, "rr_direct")
    st = {"n": 0, "rec": None, "result": None, "t": time.time(), "setup_cb": None, "injected": False,
          "pscr": None, "mem": None, "pre": []}

    def finish(match):
        if st["result"]:
            return
        match["scene_seed_written"] = scene_seed
        with open(os.path.join(args.out, args.tag + ".pkl"), "wb") as f:
            pickle.dump(match, f)
        res = compare.diff(match, rm)
        got_s = match["settings"]
        out = {"tag": args.tag, "k": args.k, "recorded_seed": s["rng_seed"], "setup_cb": st["setup_cb"],
               "open_cb": match["open_cb"], "frames": res["nframes"], "first": res["first"],
               "per_field": res["per_field"], "frames_differing": res["frames_differing"],
               "detail": res["detail"], "settings_diff": res["settings"],
               "toggles_equal": got_s.get("toggles") == s["toggles"],
               "seed_changes": [x[0] for x in match["seed_log"]][:8],
               "summary": compare.summary_line(res)}
        st["result"] = out
        e.stop()

    def cb(fi):
        rr.rr_vi()
        st["n"] += 1
        n = st["n"]
        if st["rec"] is None:
            st["mem"] = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(st["mem"], {"on_close": finish})
        mem, rec = st["mem"], st["rec"]
        scr = mem.r8(ssb.CURRENT_SCREEN)
        if scr == ssb.SCREEN_VS_MATCH and st["pscr"] != ssb.SCREEN_VS_MATCH and not st["injected"]:
            st["switch_cb"] = n
        st["pscr"] = scr
        if (st.get("switch_cb") is not None and not st["injected"] and n >= st["switch_cb"] + args.late):
            mi0 = ssb.read_match_info(mem)
            if mi0 is not None:
                if not args.no_toggles:
                    apply_remix_state(mem, s, {} if args.no_stocks else first_stocks)
                poke_settings(mem, mi0["ptr"], s)
                if not args.no_seed:
                    mem.w32(ssb.RNG_SEED, scene_seed)
                st["injected"] = True
                st["setup_cb"] = n
        if args.pre_trace and st["injected"] and rec.state == "waiting" and scr == ssb.SCREEN_VS_MATCH:
            mi1 = ssb.read_match_info(mem)
            if mi1 is not None:
                row = [n, mi1["status"], mem.r32(ssb.RNG_SEED)]
                for port in seated:
                    pl = ssb.read_player(mem, mi1["ptr"], port)
                    row.append(None if pl is None else (pl["x"], pl["y"], pl["facing"], pl["action"], pl["action_frame"]))
                st["pre"].append(row)
        rec.on_frame()
        # controllers: recorded inputs once the recorder is recording, the menu route before
        ws = [0, 0, 0, 0]
        if rec.state == "recording" and rec.cur is not None:
            f = len(rec.cur["frames"])
            if f < nrec:
                for port in seated:
                    _, b, sx, sy = rm.inputs[port][f]
                    ws[port] = pack(b, sx, sy)
            if f > nrec + args.extra_frames or (args.cap and f >= args.cap):
                finish(rec.cur)
        elif not st["injected"]:
            for p in range(2):
                ws[p] = route_word(n, p)
        for i in range(4):
            direct[i] = ws[i]
        if n > 6000 and not st["injected"]:
            e.stop()

    e.set_frame_callback(cb)
    e.unlimited_speed()
    e.execute()
    out = st["result"] or {"tag": args.tag, "summary": "match did not finish"}
    out["elapsed_s"] = round(time.time() - st["t"], 1)
    if args.pre_trace:
        json.dump(st["pre"], open(args.pre_trace, "w"))
    print("RESULT " + json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
