"""Shared command-line plumbing: where the core / plugins / ROM are, region
selection (jp / us / remix), and the core configuration the harness uses
(mirrors apply_kaillera_deterministic_settings in Emulation.cpp)."""
import os

import emu
import ssb

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))


def add_common_args(ap):
    ap.add_argument("--core", required=True, help="path to libmupen64plus.so (built from Source/3rdParty/mupen64plus-core)")
    ap.add_argument("--rsp", required=True, help="path to mupen64plus-rsp-hle.so")
    ap.add_argument("--gfx", required=True, help="path to the no-op video plugin (nullgfx.so)")
    ap.add_argument("--input", required=True, help="path to rr_input.so")
    ap.add_argument("--rom", required=True, help="SSB64 ROM (JP, US, or Smash Remix 2.0.1)")
    ap.add_argument("--region", default="auto", choices=("auto", "jp", "us", "remix"),
                    help="memory address table to use (default: auto-detect from .rmgr goodName / ROM name)")
    ap.add_argument("--workdir", required=True, help="scratch directory (core config goes here)")
    ap.add_argument("--data", default=os.path.join(REPO, "Source/3rdParty/mupen64plus-core/data"),
                    help="directory holding mupen64plus.ini")
    ap.add_argument("--cpu", type=int, default=1, choices=(0, 1, 2),
                    help="R4300Emulator: 0 pure interpreter, 1 cached interpreter (default), 2 dynarec")
    ap.add_argument("--count-per-op", type=int, default=1,
                    help="CountPerOp (the J/US/Remix ROM database value is 1)")
    ap.add_argument("--sram", default="auto",
                    help="starting SRAM image path, 'blank', or 'auto' (uses unlock_all.sram next to scripts for JP if present, else blank)")
    ap.add_argument("--seedtrace", help="log (callback, pc, ra) of every seed write here (json); needs a DEBUGGER core and --cpu 0")
    ap.add_argument("--trace", help="write a per-callback trace of the stage timers (json) here")
    ap.add_argument("--verbose", action="store_true")


def resolve_region(args, good_name=None):
    reg = args.region
    if reg == "auto":
        reg = ssb.detect_region(good_name=good_name, rom_path=getattr(args, "rom", None))
    ssb.set_region(reg)
    return reg


def core_config(args):
    return {"R4300Emulator": args.cpu, "RandomizeInterrupt": False, "CountPerOp": args.count_per_op,
            "CountPerOpDenomPot": 0, "SiDmaDuration": -1, "DisableExtraMem": False,
            "DisableSaveFileLoading": True}


def trace_row(mem, n, rec):
    """Dream Land timers, for diagnosing the wind schedule."""
    return (n, mem.r8(ssb.CURRENT_SCREEN), ssb.s32(mem.r32(ssb.RNG_SEED)), mem.r16(ssb.WHISPY_WIND_WAIT),
            mem.r16(ssb.WHISPY_WIND_WAIT + 2), mem.r16(ssb.WHISPY_WIND_WAIT + 4), mem.r8(ssb.WHISPY_STATUS))


def make_emu(args, nplayers):
    # the number of present controllers must be set before the core calls InitiateControllers
    e = emu.Emu(args.core, args.data, os.path.join(args.workdir, "cfg"), args.rom, args.gfx, args.rsp,
                args.input, core_config(args), verbose=args.verbose, nplayers=nplayers)
    sram_arg = args.sram
    if sram_arg == "auto":
        default_sram = os.path.join(HERE, "unlock_all.sram")
        sram_arg = default_sram if (ssb.REGION == "jp" and os.path.exists(default_sram)) else "blank"
    if sram_arg != "blank":
        with open(sram_arg, "rb") as f:
            e.set_sram(f.read())
    return e
