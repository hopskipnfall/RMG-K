"""Compare a harness match (pickle from control.py / inject.py) against a live/exported .rmgr."""
import rmgr_read as R
import ssb

NAMES = R.STATE_NAMES  # frame port char action x y facing ...
_IDX = {n: i for i, n in enumerate(R.STATE_NAMES)}


def diff(match, rm, max_report=5):
    """Returns a dict summarising the comparison.

    first: (frame, fields) of the first divergence (None when identical)
    per_field: {field: first frame where it differs}
    nframes: (harness, rmgr)
    """
    res = {"first": None, "per_field": {}, "frames_differing": 0, "nframes": None,
           "settings": {}, "detail": [], "pauses_diff": None, "rng_seeds_diff": None}
    frames = match["frames"]
    seated = rm.seated()
    nr = len(rm.inputs.get(seated[0], [])) if seated else 0
    res["nframes"] = (len(frames), nr)
    s = rm.settings
    ms = match["settings"]
    keys = ["stage", "game_type", "stock_setting", "time_limit", "damage_ratio",
            "item_frequency", "teams", "handicap_mode", "characters", "costumes",
            "team_color", "port_team", "rng_seed"]
    if ssb.REGION == "remix" and s.get("toggles") and ms.get("toggles"):
        keys.append("toggles")
    if rm.family_version >= 6 and "backup_error_flags" in s:
        keys.append("backup_error_flags")
    for key in keys:
        if key not in s:
            continue
        a, b = ms.get(key), s[key]
        if isinstance(b, list) and key != "toggles":  # per-port values: unseated ports hold meaningless leftovers
            a = [a[i] for i in seated] if a else a
            b = [b[i] for i in seated]
        if a != b:
            res["settings"][key] = (a, b)
    n = min(len(frames), nr)
    bad = 0
    for f in range(n):
        fr = frames[f]
        fbad = False
        for port in seated:
            got = fr["ports"].get(port)
            if got is None:
                res["per_field"].setdefault("missing_port%d" % port, f)
                fbad = True
                continue
            buttons, sx, sy, row = got
            _, rb, rsx, rsy = rm.inputs[port][f]
            exp = rm.states[port][f]
            pairs = [("buttons", buttons, rb), ("stick_x", sx, rsx), ("stick_y", sy, rsy)]
            f_char = row[0]  # STATE_FIELDS[0] == "char"
            for name, v in zip(ssb.STATE_FIELDS, row):
                # ReplayMemory.cpp:156-159: PS_PASSIVE_VAR (char_specific) is only a
                # deterministic numeric field for DK (2), Samus (3), and Kirby (8).
                # For other characters (e.g. Link=5 boomerang_gobj), it holds a raw
                # RDRAM GObj* pointer whose heap address varies across routes.
                if name == "char_specific" and f_char not in (2, 3, 8):
                    continue
                pairs.append((name, v, exp[_IDX[name]]))
            for name, a, b in pairs:
                if a != b:
                    fbad = True
                    if name not in res["per_field"]:
                        res["per_field"][name] = f
                        if len(res["detail"]) < max_report:
                            res["detail"].append((f, port, name, a, b))
        # hazards
        eh = rm.hazards.get(f, 0)
        if fr["haz"] != eh:
            fbad = True
            res["per_field"].setdefault("whispy", f)
            if len(res["detail"]) < max_report + 2:
                res["detail"].append((f, "-", "whispy", fr["haz"], eh))
        # items (kind + position; fv7 also verifies scale + holder_port; object address ignored)
        if rm.family_version >= 7:
            got_items = sorted((it[2], it[3], it[4], it[5], it[6], it[7], it[8]) for it in fr["items"])
            exp_items = sorted((it[2], it[3], it[4], it[5], it[6], it[7], it[8]) for it in rm.items.get(f, []))
        else:
            got_items = sorted((it[2], it[3], it[4], it[5]) for it in fr["items"])
            exp_items = sorted((it[2], it[3], it[4], it[5]) for it in rm.items.get(f, []))
        if got_items != exp_items:
            fbad = True
            res["per_field"].setdefault("items", f)
            if len(res["detail"]) < max_report + 2:
                res["detail"].append((f, "-", "items", got_items[:2], exp_items[:2]))
        if fbad:
            bad += 1
            if res["first"] is None:
                res["first"] = (f, min(res["per_field"], key=lambda k: res["per_field"][k]))
    res["frames_differing"] = bad
    if res["first"] is not None:
        f0 = res["first"][0]
        res["first"] = (f0, sorted(k for k, v in res["per_field"].items() if v == f0))
    # Optional fv4 pause & rng_seed verification when the harness recorded them
    if rm.pauses and match.get("pauses") is not None:
        got_p = match["pauses"]
        if got_p != rm.pauses:
            res["pauses_diff"] = {
                "got_frames": sorted(got_p.keys()),
                "exp_frames": sorted(rm.pauses.keys()),
                "got_counts": {k: len(v) for k, v in got_p.items()},
                "exp_counts": {k: len(v) for k, v in rm.pauses.items()},
            }
    if rm.rng_seeds and match.get("rng_seeds_final"):
        # Compare ongoing (frame >= 0) seed transitions
        got_s = [(f, sd & 0xFFFFFFFF) for f, sd in match["rng_seeds_final"] if f >= 0]
        exp_s = [(f, sd & 0xFFFFFFFF) for f, sd in rm.rng_seeds if f >= 0]
        if got_s != exp_s:
            first_diff = None
            for idx in range(min(len(got_s), len(exp_s))):
                if got_s[idx] != exp_s[idx]:
                    first_diff = (idx, got_s[idx], exp_s[idx])
                    break
            res["rng_seeds_diff"] = {"got_len": len(got_s), "exp_len": len(exp_s), "first": first_diff}
    return res


def summary_line(res):
    if (res["first"] is None and res["nframes"][0] == res["nframes"][1]
            and not res["settings"] and not res.get("pauses_diff") and not res.get("rng_seeds_diff")):
        return "IDENTICAL (%d frames)" % res["nframes"][0]
    parts = []
    if res["first"] is not None:
        parts.append("first divergent frame %d fields %s; %d frames differ" % (
            res["first"][0], ",".join(res["first"][1]), res["frames_differing"]))
    if res["nframes"][0] != res["nframes"][1]:
        parts.append("length %d vs recorded %d" % res["nframes"])
    if res["settings"]:
        parts.append("settings differ %s" % res["settings"])
    if res.get("pauses_diff"):
        parts.append("pauses differ %s" % res["pauses_diff"])
    if res.get("rng_seeds_diff"):
        parts.append("rng_seeds differ %s" % res["rng_seeds_diff"])
    return "; ".join(parts) or "frames identical, settings/length noted"


def diff_match(match, ref, max_report=5):
    """Compare two harness matches (e.g. an injection against its control run)."""
    res = {"first": None, "per_field": {}, "frames_differing": 0, "nframes": (len(match["frames"]), len(ref["frames"])),
           "detail": []}
    n = min(len(match["frames"]), len(ref["frames"]))
    for f in range(n):
        a, b = match["frames"][f], ref["frames"][f]
        fbad = False
        for port in sorted(set(a["ports"]) | set(b["ports"])):
            pa, pb = a["ports"].get(port), b["ports"].get(port)
            if pa is None or pb is None:
                fbad = True
                res["per_field"].setdefault("missing_port%d" % port, f)
                continue
            pairs = [("buttons", pa[0], pb[0]), ("stick_x", pa[1], pb[1]), ("stick_y", pa[2], pb[2])]
            pairs += list(zip(ssb.STATE_FIELDS, pa[3], pb[3]))
            for name, x, y in pairs:
                if x != y:
                    fbad = True
                    if name not in res["per_field"]:
                        res["per_field"][name] = f
                        if len(res["detail"]) < max_report:
                            res["detail"].append((f, port, name, x, y))
        if a["haz"] != b["haz"]:
            fbad = True
            res["per_field"].setdefault("whispy", f)
        ia = sorted((it[2], it[3], it[4], it[5], it[6], it[7], it[8]) if len(it) >= 9 else (it[2], it[3], it[4], it[5]) for it in a["items"])
        ib = sorted((it[2], it[3], it[4], it[5], it[6], it[7], it[8]) if len(it) >= 9 else (it[2], it[3], it[4], it[5]) for it in b["items"])
        if ia != ib:
            fbad = True
            res["per_field"].setdefault("items", f)
        if fbad:
            res["frames_differing"] += 1
            if res["first"] is None:
                res["first"] = f
    if res["first"] is not None:
        res["first"] = (res["first"], sorted(k for k, v in res["per_field"].items() if v == res["first"]))
    return res
