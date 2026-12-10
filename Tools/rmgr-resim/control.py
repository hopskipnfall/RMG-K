#!/usr/bin/env python3
"""Control run: replay a .krec's inputs from power-on exactly as recorded and
read every match the way the live recorder does. Writes one pickle per match."""
import argparse
import ctypes as C
import os
import pickle
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu
import krec
import rmgr_read as R
import ssb
import common


def main():
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--krec", required=True)
    ap.add_argument("--rmgr", help="optional .rmgr to load SaveData (0x0E) from before boot")
    ap.add_argument("--out", required=True, help="output directory for match pickles")
    ap.add_argument("--max-matches", type=int, default=999)
    ap.add_argument("--max-frames", type=int, default=10**9)
    ap.add_argument("--log-screens", action="store_true", help="print every screen-id change")
    ap.add_argument("--shift", type=int, default=0,
                    help="experiment: delay (+) or advance (-) the whole input stream by this many records")
    ap.add_argument("--present", type=int, default=None, help="controller ports present (default: krec players)")
    args = ap.parse_args()
    common.resolve_region(args)
    os.makedirs(args.out, exist_ok=True)

    k = krec.load(args.krec)
    if args.shift > 0:
        k["records"] = [[0] * k["nplayers"]] * args.shift + k["records"]
    elif args.shift < 0:
        k["records"] = k["records"][-args.shift:]
    import os as _os
    for spec in filter(None, _os.environ.get("RR_MASK", "").split(",")):
        lo, hi, bits = (int(x, 0) for x in spec.split(":"))
        for i in range(lo, hi):
            k["records"][i] = [w & ~(bits << 16) for w in k["records"][i]]
    nplayers = args.present if args.present is not None else k["nplayers"]
    save_data = R.load(args.rmgr).save_data if args.rmgr else None
    e = common.make_emu(args, nplayers, save_data=save_data)
    rr = e.rr
    words = (C.c_uint32 * (len(k["records"]) * k["nplayers"]))()
    for i, r in enumerate(k["records"]):
        for j, w in enumerate(r):
            words[i * k["nplayers"] + j] = w
    C.c_int.in_dll(rr, "rr_nplayers").value = k["nplayers"]
    C.c_int.in_dll(rr, "rr_tape_len").value = len(k["records"])
    C.c_void_p.in_dll(rr, "rr_tape").value = C.cast(words, C.c_void_p).value
    polls = C.c_int.in_dll(rr, "rr_polls")
    print("krec records", len(k["records"]), "players", k["nplayers"], "present", nplayers, flush=True)

    st = {"n": 0, "t": time.time(), "rec": None, "closed": 0, "screens": []}

    def on_open(match, mi):
        match["scene_seed"] = st.get("scene_seed")
        match["open_polls"] = polls.value
        match["open_vi"] = st["n"]
        print("match %d open at vi %d polls %d seed %d stage %d" % (
            len(st["rec"].matches), st["n"], polls.value, mi["seed"], mi["stage"]), flush=True)

    def on_frame(match, f):
        if f == 0:
            match["f0_polls"] = polls.value
            match["f0_vi"] = st["n"]
            m = st["rec"].m
            # Dream Land timers on the callback that recorded frame 0
            match["f0_timers"] = ssb.read_stage_timers(m)

    def on_close(match):
        i = len(st["rec"].matches)
        match["close_polls"] = polls.value
        with open(os.path.join(args.out, "match%02d.pkl" % i), "wb") as f:
            pickle.dump(match, f)
        st["closed"] += 1
        print("match %d closed: frames %d end %s vi %d (%.0f fps)" % (
            i, len(match["frames"]), match["end"], st["n"], st["n"] / (time.time() - st["t"])), flush=True)
        if st["closed"] >= args.max_matches:
            e.stop()

    def cb(fi):
        rr.rr_vi()
        st["n"] += 1
        if st["rec"] is None:
            mem = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(mem, {"on_open": on_open, "on_frame": on_frame, "on_close": on_close})
        st["rec"].on_frame()
        if args.trace and st["rec"].m.r8(ssb.CURRENT_SCREEN) == ssb.SCREEN_VS_MATCH:
            st.setdefault("trace", {}).setdefault(len(st["rec"].matches), []).append(common.trace_row(st["rec"].m, st["n"], st["rec"]))
        scr = st["rec"].m.r8(ssb.CURRENT_SCREEN)
        if scr == ssb.SCREEN_VS_MATCH and st.get("scr") != scr:
            st["scene_seed"] = st["rec"].m.r32(ssb.RNG_SEED)  # first callback on the battle scene
        if scr != st.get("scr"):
            st["scr"] = scr
            st["screens"].append((st["n"], polls.value, scr))
            if args.log_screens:
                print("vi %d polls %d screen 0x%02x seed %d prev_cb_seed %d" % (st["n"], polls.value, scr, ssb.s32(st["rec"].m.r32(ssb.RNG_SEED)), st.get("pseed", 0)), flush=True)
        st["pseed"] = ssb.s32(st["rec"].m.r32(ssb.RNG_SEED))
        if st["n"] >= args.max_frames or rr.rr_finished and C.c_int.in_dll(rr, "rr_finished").value:
            e.stop()

    seed_rows = []
    if args.seedtrace:
        e.enable_seed_trace(seed_rows, lambda: st["n"])
    e.set_frame_callback(cb)
    e.unlimited_speed()
    print("exec", e.execute(), flush=True)
    if args.seedtrace:
        import json as _j
        _j.dump(seed_rows, open(args.seedtrace, "w"))
    if args.trace:
        import json
        json.dump(st.get("trace", {}), open(args.trace, "w"))


if __name__ == "__main__":
    main()
