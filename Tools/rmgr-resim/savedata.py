"""Build the SRAM image the original sessions' game had (item switch unlocked).

The recorded krecs carry no save data (they were made before the netplay save
sandbox), so each player's own SRAM was used. The recorded menu inputs only
reproduce with Item Switch unlocked in the VS options menu, which a blank save
doesn't have. Layout (JP, decomp LBBackupData, size 0x5ec): the core stores SRAM
byte-swapped within each 32-bit word.
"""
import struct

STRUCT_SIZE = 0x5EC
COPY2 = 0x5F0          # ALIGN(sizeof, 0x10)
UNLOCK_MASK = 0x457    # logical byte offsets
FIGHTER_MASK = 0x458   # u16
CHECKSUM = 0x5E8
UNLOCK_ITEMSWITCH = 1 << 6


def _unswap(b):
    b = bytearray(b)
    for i in range(0, len(b) - 3, 4):
        b[i:i + 4] = b[i:i + 4][::-1]
    return b


def checksum(logical):
    return sum(logical[i] * (i + 1) for i in range(STRUCT_SIZE - 4)) & 0xFFFFFFFF


def make_sram(blank, unlock_mask=0x7F, fighter_mask=0xC90):
    """blank: SRAM bytes dumped from a game that formatted its own save."""
    out = bytearray(blank)
    for base in (0, COPY2):
        logical = _unswap(out[base:base + STRUCT_SIZE + 4])
        assert checksum(logical) == struct.unpack(">I", logical[CHECKSUM:CHECKSUM + 4])[0], "checksum model"
        logical[UNLOCK_MASK] |= unlock_mask
        logical[FIGHTER_MASK:FIGHTER_MASK + 2] = struct.pack(">H", fighter_mask)
        logical[CHECKSUM:CHECKSUM + 4] = struct.pack(">I", checksum(logical))
        out[base:base + STRUCT_SIZE] = _unswap(logical)[:STRUCT_SIZE]
    return bytes(out)


if __name__ == "__main__":
    # python3 -I savedata.py <common args> --out unlock_all.sram
    # Boots the game once with a blank save so it formats its own, dumps the
    # SRAM, and writes the unlock-all version of it.
    import argparse
    import common
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    args.sram = "blank"
    e = common.make_emu(args, 2)
    n = {"n": 0}

    def cb(_):
        e.rr.rr_vi()
        n["n"] += 1
        if n["n"] == 200:
            with open(args.out, "wb") as f:
                f.write(make_sram(e.get_sram()))
            e.stop()

    e.set_frame_callback(cb)
    e.unlimited_speed()
    e.execute()
