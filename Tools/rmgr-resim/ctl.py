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
import ssb
import common


def main():
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--krec", required=True)
    ap.add_argument("--out", required=True, help="output directory for match pickles")
    ap.add_argument("--max-matches", type=int, default=999)
    ap.add_argument("--max-frames", type=int, default=10**9)
    ap.add_argument("--log-screens", action="store_true", help="print every screen-id change")
    ap.add_argument("--shift", type=int, default=0,
                    help="experiment: delay (+) or advance (-) the whole input stream by this many records")
    ap.add_argument("--seed-delta", action="append", default=[], help="M:K step the seed K draws at match M scene switch (negative = back)")
    ap.add_argument("--rmgr", action="append", default=[], help="compare each closed match with this rmgr (in order)")
    ap.add_argument("--sweep", help="M:LO:HI fork at scene M, one child per k in LO..HI")
    ap.add_argument("--cap", type=int, default=2600)
    ap.add_argument("--present", type=int, default=None, help="controller ports present (default: krec players)")
    args = ap.parse_args()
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
    e = common.make_emu(args, nplayers)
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

    import compare, rmgr_read as R
    class CC(C.Structure):
        _fields_ = [("address", C.c_uint32), ("value", C.c_int)]
    e.core.CoreAddCheat.argtypes = [C.c_char_p, C.c_void_p, C.c_int]
    e.core.CoreCheatEnabled.argtypes = [C.c_char_p, C.c_int]
    chg = list(k["cheats"]); cstate = {"i": 0, "active": [], "keep": []}
    def apply_cheats():
        while cstate["i"] < len(chg) and chg[cstate["i"]][0] <= rr_idx.value:
            for nm in cstate["active"]:
                e.core.CoreCheatEnabled(nm.encode(), 0)
            cstate["active"] = []
            for j, (name, codes) in enumerate(chg[cstate["i"]][1]):
                arr = (CC * len(codes))(*[CC(a, v) for a, v in codes])
                cstate["keep"].append(arr)
                nm = "c%d_%d_%s" % (cstate["i"], j, name)
                r = e.core.CoreAddCheat(nm.encode(), C.cast(arr, C.c_void_p), len(codes))
                assert r == 0, ("addcheat", r)
                cstate["active"].append(nm)
            cstate["i"] += 1
    rr_idx = C.c_int.in_dll(rr, "rr_tape_idx")
    deltas = {}
    for d in args.seed_delta:
        m_, k_ = d.split(":"); deltas[int(m_)] = int(k_)
    rms = [R.load(p) for p in args.rmgr]
    import json as _json
    def metrics(match, k_):
        names = ssb.STATE_FIELDS
        ix = {n: i for i, n in enumerate(names)}
        fr = match["frames"]
        ports = sorted(fr[0]["ports"])
        dmg = {p: 0 for p in ports}; hitf = {p: [] for p in ports}
        deaths = []; sd = 0
        last_hit = {p: -10**9 for p in ports}
        for f in range(1, len(fr)):
            for p in ports:
                a = fr[f-1]["ports"][p][3]; b = fr[f]["ports"][p][3]
                if b[ix["damage"]] > a[ix["damage"]]:
                    dmg[p] += 1; last_hit[p] = f
                if b[ix["stocks"]] < a[ix["stocks"]]:
                    deaths.append((p, f))
                    if f - last_hit[p] > 400: sd += 1
        # unprovoked deaths: no hitstun / damage-fly state within 150 frames before the last alive frame
        prov = []
        for (p, f) in deaths:
            j = f - 1
            while j > 0 and fr[j]["ports"][p][3][ix["action"]] <= 4: j -= 1
            hit = any(0x25 <= fr[q]["ports"][p][3][ix["action"]] <= 0x39 or fr[q]["ports"][p][3][ix["hitstun"]] > 0
                      for q in range(max(0, j - 150), j + 1))
            prov.append(0 if hit else 1)
        import statistics, math
        d = []
        for f in range(len(fr)):
            pts = [(fr[f]["ports"][p][3][ix["x"]], fr[f]["ports"][p][3][ix["y"]]) for p in ports
                   if fr[f]["ports"][p][3][ix["stocks"]] >= 0 and fr[f]["ports"][p][3][ix["action"]] > 4]
            d.append(None if len(pts) < 2 else sum(min(math.hypot(a[0]-b[0], a[1]-b[1]) for b in pts if b is not a) for a in pts) / len(pts))
        best = (1.0, None)
        for s_ in range(900, len(d) - 900 + 1, 100):
            A = [x for x in d[:s_] if x is not None]; B = [x for x in d[s_:] if x is not None]
            if len(A) < 540 or len(B) < 540: continue
            r = statistics.median(B) / statistics.median(A)
            if r > best[0]: best = (round(r, 2), s_)
        wins = [round(statistics.median([x for x in d[w:w+300] if x is not None] or [0])) for w in range(0, len(d) - 299, 300)]
        return {"k": k_, "frames": len(fr), "hits": sum(dmg.values()), "deaths": deaths, "sd": sd, "unprov": prov, "split": best, "dist": wins}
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
        if "child_k" in st and i == int(args.sweep.split(":")[0]):
            print("SWEEP " + _json.dumps(metrics(match, st["child_k"])), flush=True)
            os._exit(0)
        if i <= len(rms):
            res = compare.diff(match, rms[i - 1])
            print("match %d vs rmgr: %s" % (i, compare.summary_line(res)), flush=True)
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
        apply_cheats()
        if st["rec"] is None:
            mem = ssb.Mem(e.map_rdram())
            st["rec"] = ssb.Recorder(mem, {"on_open": on_open, "on_frame": on_frame, "on_close": on_close})
        st["rec"].on_frame()
        if "child_k" in st and st["rec"].state == "recording" and len(st["rec"].matches) == int(args.sweep.split(":")[0]) and len(st["rec"].cur["frames"]) >= args.cap:
            print("SWEEP " + _json.dumps(metrics(st["rec"].cur, st["child_k"])), flush=True)
            os._exit(0)
        if args.trace and st["rec"].m.r8(ssb.CURRENT_SCREEN) == ssb.SCREEN_VS_MATCH:
            st.setdefault("trace", {}).setdefault(len(st["rec"].matches), []).append(common.trace_row(st["rec"].m, st["n"], st["rec"]))
        scr = st["rec"].m.r8(ssb.CURRENT_SCREEN)
        if scr == ssb.SCREEN_VS_MATCH and st.get("scr") != scr:
            st["scene_seed"] = st["rec"].m.r32(ssb.RNG_SEED)  # first callback on the battle scene
            st["scenes"] = st.get("scenes", 0) + 1
            print("scene %d seed %d" % (st["scenes"], ssb.s32(st["scene_seed"])), flush=True)
            kd = deltas.get(st["scenes"])
            if args.sweep and st["scenes"] == int(args.sweep.split(":")[0]):
                _, lo, hi = args.sweep.split(":")
                base = st["scene_seed"]
                for kk in sorted(range(int(lo), int(hi) + 1), key=lambda v: (abs(v), v)):
                    sys.stdout.flush()
                    pid = os.fork()
                    if pid == 0:
                        st["child_k"] = kk
                        kd = kk
                        break
                    os.waitpid(pid, 0)
                else:
                    print("sweep done", flush=True); os._exit(0)
            if kd:
                sd = st["scene_seed"]
                for _ in range(abs(kd)):
                    sd = (sd * 214013 + 2531011) & 0xFFFFFFFF if kd > 0 else ((sd - 2531011) * 0xB9B33155) & 0xFFFFFFFF
                st["rec"].m.w32(ssb.RNG_SEED, sd)
                print("  seed moved %d -> %d" % (ssb.s32(st["scene_seed"]), ssb.s32(sd)), flush=True)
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
