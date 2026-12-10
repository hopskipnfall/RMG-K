"""Compare a harness match (pickle from control.py / inject.py) against a live .rmgr."""
import rmgr_read as R
import ssb

NAMES = R.STATE_NAMES  # frame port char action x y facing ...
# harness row order is ssb.STATE_FIELDS; map to rmgr STATE_NAMES indexes
_IDX = {n: i for i, n in enumerate(R.STATE_NAMES)}


def diff(match, rm, max_report=5):
    """Returns a dict summarising the comparison.

    first: (frame, field) of the first divergence (None when identical)
    per_field: {field: first frame where it differs}
    nframes: (harness, rmgr)
    """
    res = {"first": None, "per_field": {}, "frames_differing": 0, "nframes": None,
           "settings": {}, "detail": []}
    frames = match["frames"]
    seated = rm.seated()
    nr = len(rm.inputs.get(seated[0], [])) if seated else 0
    res["nframes"] = (len(frames), nr)
    s = rm.settings
    ms = match["settings"]
    for key in ("stage", "game_type", "stock_setting", "time_limit", "damage_ratio",
                "item_frequency", "teams", "handicap_mode", "characters", "costumes",
                "team_color", "port_team", "rng_seed"):
        if key not in s:
            continue
        a, b = ms.get(key), s[key]
        if isinstance(b, list):  # per-port values: unseated ports hold meaningless leftovers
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
            for name, v in zip(ssb.STATE_FIELDS, row):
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
        # items (kind + position; object address ignored)
        got_items = sorted((it[2], it[3], it[4], it[5]) for it in fr["items"])
        exp_items = sorted((it[2], it[3], it[4], it[5]) for it in rm.items.get(f, []))
        if got_items != exp_items:
            fbad = True
            res["per_field"].setdefault("items", f)
        if fbad:
            bad += 1
            if res["first"] is None:
                res["first"] = (f, min(res["per_field"], key=lambda k: res["per_field"][k]))
    res["frames_differing"] = bad
    if res["first"] is not None:
        f0 = res["first"][0]
        res["first"] = (f0, sorted(k for k, v in res["per_field"].items() if v == f0))
    return res


def summary_line(res):
    if res["first"] is None and res["nframes"][0] == res["nframes"][1] and not res["settings"]:
        return "IDENTICAL (%d frames)" % res["nframes"][0]
    parts = []
    if res["first"] is not None:
        parts.append("first divergent frame %d fields %s; %d frames differ" % (
            res["first"][0], ",".join(res["first"][1]), res["frames_differing"]))
    if res["nframes"][0] != res["nframes"][1]:
        parts.append("length %d vs recorded %d" % res["nframes"])
    if res["settings"]:
        parts.append("settings differ %s" % res["settings"])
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
        ia = sorted((it[2], it[3], it[4], it[5]) for it in a["items"])
        ib = sorted((it[2], it[3], it[4], it[5]) for it in b["items"])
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
