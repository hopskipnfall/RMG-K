"""Build an unlock-all SRAM image (all characters + Item Switch + Mushroom Kingdom)
for vanilla JP or US SSB64, and serialize SRAM into RMG-K's 0x16 netplay save record.

Layout (JP & US, decomp LBBackupData, size 0x5ec): the core stores SRAM
byte-swapped within each 32-bit word.
"""
import struct

STRUCT_SIZE = 0x5EC
COPY2 = 0x5F0          # ALIGN(sizeof, 0x10)
UNLOCK_MASK = 0x457    # logical byte offsets (bits 0..6: Luigi, Ness, Jigglypuff, Falcon, Mushroom Kingdom, Sound Test, Item Switch)
FIGHTER_MASK = 0x458   # u16 (bits for unlockable characters)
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


def serialize_netplay_save_sram(sram_bytes):
    """Serialize raw SRAM bytes into RMG-K's CoreSerializeNetplaySaveData format
    for embedding in a .krec 0x16 record (EEPROM=0 bytes, SRAM=sram_bytes, FlashRAM=0 bytes)."""
    return (
        b"RMGKSAV1"
        + struct.pack("<II", 3, 0)               # kindCount=3, eeprom len=0
        + struct.pack("<I", len(sram_bytes))
        + bytes(sram_bytes)
        + struct.pack("<I", 0)                   # flashram len=0
    )


if __name__ == "__main__":
    # python3 -I savedata.py <common args> --out unlock_all.sram
    import argparse
    import os
    import sys
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import common
    ap = argparse.ArgumentParser()
    common.add_common_args(ap)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    common.resolve_region(args)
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
