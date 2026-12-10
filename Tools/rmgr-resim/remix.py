"""Smash Remix .rmgr -> vanilla Japanese ROM mapping used by inject.py --remix."""
import ssb

# Remix's Japanese-version fighters (docs/RMGR_SPEC.md 8.1) -> vanilla ids 0x00-0x0B
JP_TO_VANILLA = {0x2A: 0x00, 0x29: 0x01, 0x2C: 0x02, 0x24: 0x03, 0x2B: 0x04, 0x27: 0x05,
                 0x31: 0x06, 0x28: 0x07, 0x30: 0x08, 0x32: 0x09, 0x2E: 0x0A, 0x25: 0x0B}


def step_back(seed, k):
    """The LCG state k draws before `seed` (the LCG is a bijection mod 2^32)."""
    s = seed & 0xFFFFFFFF
    for _ in range(k):
        s = ((s - 2531011) * 0xB9B33155) & 0xFFFFFFFF
    return s


def to_vanilla(rm):
    """Rewrite a loaded Remix Match in place so it reads as a vanilla J one. Keeps the
    originals in rm.remix_settings / rm.remix_chars."""
    s = rm.settings
    rm.remix_settings = dict(s)
    seated = rm.seated()
    chars = list(s["characters"])
    for p in seated:
        chars[p] = JP_TO_VANILLA[chars[p]]
        assert s["costumes"][p] <= 3, "costume %d has no vanilla J equivalent" % s["costumes"][p]
    s["characters"] = chars
    for p, rows in rm.states.items():
        i = 2  # STATE_NAMES index of "char"
        rm.remix_chars = getattr(rm, "remix_chars", {})
        rm.remix_chars[p] = rows[0][i] if rows else None
        rm.states[p] = [r[:i] + (JP_TO_VANILLA.get(r[i], r[i]),) + r[i + 1:] for r in rows]
