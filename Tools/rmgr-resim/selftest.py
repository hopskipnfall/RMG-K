#!/usr/bin/env python3
"""Checklist 2.5 — Scripted per-stage self-test runner for Vanilla J, Vanilla US,
and Smash Remix 2.0.1.

For each (ROM, stage) test case, strictly sequentially (1 emulator at a time):
  1. Generates a poll-aligned KRC1 .krec (Route A) using libmupen64plus + rr_input
     with unlock-all SRAM (for JP/US), items ON, Link (bomb items), countdown input,
     mid-match pause/unpause, and normal match end (or pause-quit).
  2. Runs the real C++ headless RMG-K exporter:
       RMG-K --export-krec <routeA.krec> --export-rom <ROM> --export-rmgr-output <out.rmgr>
     so the reference .rmgr is produced by the real C++ Replay::OnFrame() recorder.
  3. Runs inject.py from a DIFFERENT route (Route B: +37 extra Title idle frames,
     not a multiple of 64; different CSS/stage selection) writing ONLY MatchSettings
     (+ Remix toggles/stocks) and MatchSettings.sceneSeed at CURRENT_SCREEN == 0x16,
     feeding only the .rmgr's recorded inputs, and diffs every frame (all 22 StateFrame
     fields + inputs + items + hazards + pauses + RngSeed).

Usage:
  python3 -I selftest.py --rmg-k /path/to/RMG-K --core /path/to/libmupen64plus.so \
      --rsp /path/to/mupen64plus-rsp-hle.so --gfx /path/to/nullgfx.so \
      --input /path/to/rr_input.so --rom-dir "/path/to/krecs" --out /tmp/selftest \
      [--roms jp,us,remix] [--stages 0,1,2,3,4,5,6,7,8]
"""
import argparse
import ctypes as C
import glob
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import common
import inject
import krec
import rmgr_read as R
import savedata
import ssb

BTN = inject.BTN
pack = inject.pack

DEFAULT_ROMS = {
    "jp": "Nintendo All-Star! Dairantou Smash Brothers (Japan).n64",
    "us": "Super Smash Bros. (USA).z64",
    "remix": "Smash_Remix_2.0.1.z64",
}

# Vanilla JP & US 9 VS stages (Stage Select 2-row grid starting on Peach's Castle = 0x00)
# Stage IDs from Stages.asm: 00 Peach, 01 SectorZ, 02 Congo, 03 Zebes, 04 Hyrule, 05 Yoshi, 06 DreamLand, 07 Saffron, 08 Mushroom
R_TAP = (0, 80, 0)
D_TAP = (0, 0, -80)
PAGE_R = (BTN["R"], 0, 0)
VANILLA_STAGES = {
    0: ("PeachsCastle", []),
    2: ("CongoJungle", [R_TAP]),
    4: ("HyruleCastle", [R_TAP, R_TAP]),
    3: ("PlanetZebes", [R_TAP, R_TAP, R_TAP]),
    8: ("MushroomKingdom", [R_TAP, R_TAP, R_TAP, R_TAP]),
    5: ("YoshisIsland", [D_TAP]),
    6: ("DreamLand", [D_TAP, R_TAP]),
    1: ("SectorZ", [D_TAP, R_TAP, R_TAP]),
    7: ("SaffronCity", [D_TAP, R_TAP, R_TAP, R_TAP]),
}

# Smash Remix 2.0.1 representative vanilla + custom hazard stages (Page 1..3 of stage_table_normal)
REMIX_STAGES = [
    ("PeachsCastle", []),
    ("CongoJungle", [R_TAP]),
    ("HyruleCastle", [R_TAP, R_TAP]),
    ("PlanetZebes", [R_TAP, R_TAP, R_TAP]),
    ("MushroomKingdom", [R_TAP, R_TAP, R_TAP, R_TAP]),
    ("YoshisIsland", [D_TAP]),
    ("DreamLand", [D_TAP, R_TAP]),
    ("SectorZ", [D_TAP, R_TAP, R_TAP]),
    ("SaffronCity", [D_TAP, R_TAP, R_TAP, R_TAP]),
    # Page 2 Remix custom hazard stages
    ("ZebesLanding", [PAGE_R]),
    ("CoolCoolMtn", [PAGE_R, R_TAP, R_TAP, R_TAP]),
    ("WarioWare", [PAGE_R, D_TAP, D_TAP, R_TAP, R_TAP]),
    # Page 3 Remix custom hazard stages
    ("GreatBay", [PAGE_R, PAGE_R, R_TAP, R_TAP, R_TAP, R_TAP]),
    ("Onett", [PAGE_R, PAGE_R, D_TAP, D_TAP]),
]


class RouteABuilder:
    """Screen-driven controller script for Route A:
      - Navigates to VS Mode -> switches to Stock (1 stock) -> VS CSS (P1 + P2)
      - Navigates Stage Select via `stage_taps` -> Battle
      - Holds countdown input during game_status == 0
      - Runs combat + down-B (Link bombs) + attacks + movement
      - Triggers a mid-match pause (START), tilts stick while paused, unpauses
      - Ends cleanly via SD (or A+B+R+Z pause-quit when end_mode == 'pause-quit')
    """

    def __init__(self, region, stage_taps=(), css_p1_taps=(), pause_at=540,
                 end_at=1050, end_mode="sd", use_stock=True, pause_port=0,
                 item_switch_mode="none"):
        self.region = region
        self.stage_taps = list(stage_taps)
        self.css_p1_taps = list(css_p1_taps)
        self.pause_at = pause_at
        self.end_at = end_at
        self.end_mode = end_mode
        self.use_stock = use_stock
        self.pause_port = pause_port
        self.item_switch_mode = item_switch_mode
        self.did_item_switch = False
        self.last_scr = None
        self.scr_age = 0
        self.battle_ongoing = 0
        self.pause_frames = 0
        self.did_pause = False
        self.match_done = False

    def step(self, mem):
        scr = mem.r8(ssb.CURRENT_SCREEN)
        if scr != self.last_scr:
            self.last_scr = scr
            self.scr_age = 0
        else:
            self.scr_age += 1
        t = self.scr_age
        ws = [0, 0, 0, 0]

        if scr >= 0x1B or scr == 0x17:
            if t >= 25 and (t % 20) < 3:
                ws[0] = pack(BTN["START"])
            return ws

        if scr == inject.SCR_TITLE:
            if 45 <= t < 48 or (t > 80 and (t % 30) < 3):
                ws[0] = pack(BTN["START"])
            return ws

        if scr == inject.SCR_MODE_SELECT:
            if 35 <= t < 39:
                ws[0] = pack(0, 0, -80)
            elif 50 <= t < 53 or (t > 80 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == inject.SCR_VS_MODE:
            # VS Mode menu: row 0 = VS Start, row 1 = Rule (Time <-> Stock), row 2 = Time/Stock count, row 3 = VS Options.
            # Note: sMNVSModeChangeWait is 14 frames (x2 = 28 on direction reversal), so space taps >= 34f.
            if self.item_switch_mode != "none" and self.did_item_switch:
                # Returning from VS Options (cursor is on row 3 = Options): UP x3 to row 0 (VS Start) -> A
                seq = [(30, 0, 0, 80), (66, 0, 0, 80), (102, 0, 0, 80)]
                for sf, b, sx, sy in seq:
                    if sf <= t < sf + 4:
                        ws[0] = pack(b, sx, sy)
                        return ws
                if 140 <= t < 143 or (t > 175 and (t % 30) < 3):
                    ws[0] = pack(BTN["A"])
                return ws
            if not self.use_stock:
                if self.item_switch_mode != "none":
                    seq = [(30, 0, 0, -80), (66, 0, 0, -80), (102, 0, 0, -80)]
                    for sf, b, sx, sy in seq:
                        if sf <= t < sf + 4:
                            ws[0] = pack(b, sx, sy)
                            return ws
                    if 140 <= t < 143 or (t > 175 and (t % 30) < 3):
                        ws[0] = pack(BTN["A"])
                elif 35 <= t < 38 or (t > 70 and (t % 30) < 3):
                    ws[0] = pack(BTN["A"])
            elif self.region == "remix":
                # Remix defaults to Stock (4 stocks): down x2 to Stock count -> left x3 (4->1)
                seq = [
                    (30, 0, 0, -80),    # down to Rule
                    (66, 0, 0, -80),    # down to Stock count
                    (102, 0, -80, 0),   # 4 -> 3
                    (138, 0, -80, 0),   # 3 -> 2
                    (174, 0, -80, 0),   # 2 -> 1
                ]
                if self.item_switch_mode != "none":
                    seq += [(210, 0, 0, -80)]  # down to VS Options
                    confirm_t = 248
                else:
                    seq += [(210, 0, 0, 80), (246, 0, 0, 80)]  # up x2 to VS Start
                    confirm_t = 284
                for sf, b, sx, sy in seq:
                    if sf <= t < sf + 4:
                        ws[0] = pack(b, sx, sy)
                        return ws
                if confirm_t <= t < confirm_t + 3 or (t > confirm_t + 36 and (t % 30) < 3):
                    ws[0] = pack(BTN["A"])
            else:
                # Vanilla JP/US defaults to Time (2 min): down -> right (Time->Stock, default 3 stocks)
                # -> down -> left x2 (3->1 stock)
                seq = [
                    (30, 0, 0, -80),    # down to Rule
                    (66, 0, 80, 0),     # right: Time -> Stock (default 3 stocks)
                    (102, 0, 0, -80),   # down to Stock count
                    (138, 0, -80, 0),   # 3 -> 2
                    (174, 0, -80, 0),   # 2 -> 1
                ]
                if self.item_switch_mode != "none":
                    seq += [(210, 0, 0, -80)]  # down to VS Options
                    confirm_t = 248
                else:
                    seq += [(210, 0, 0, 80), (246, 0, 0, 80)]  # up x2 to VS Start
                    confirm_t = 284
                for sf, b, sx, sy in seq:
                    if sf <= t < sf + 4:
                        ws[0] = pack(b, sx, sy)
                        return ws
                if confirm_t <= t < confirm_t + 3 or (t > confirm_t + 36 and (t % 30) < 3):
                    ws[0] = pack(BTN["A"])
            return ws

        if scr == 0x0A:  # SCR_VS_OPTIONS
            if self.did_item_switch:
                if 25 <= t < 28 or (t > 55 and (t % 25) < 3):
                    ws[0] = pack(BTN["B"])
                return ws
            # Row 0 Handicap -> 4x DOWN to Row 4 Item Switch -> A
            seq = [(25, 0, 0, -80), (50, 0, 0, -80), (75, 0, 0, -80), (100, 0, 0, -80)]
            for sf, b, sx, sy in seq:
                if sf <= t < sf + 4:
                    ws[0] = pack(b, sx, sy)
                    return ws
            if 130 <= t < 133 or (t > 165 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == 0x0B:  # SCR_VS_ITEM_SWITCH
            self.did_item_switch = True
            # Remix defaults Item Appearance to OFF (0), vanilla to Middle (3) -> 5 taps RIGHT reaches Very High (5) on all ROMs.
            freq_taps = 5 if self.region == "remix" else 2
            if self.item_switch_mode == "stopwatch-only":
                # Remix: L (all OFF) -> R (page 1 custom items) -> UP (wraps to row 13 = Stopwatch)
                # -> LEFT (Stopwatch ON) -> DOWN (row 0 Appearance) -> RIGHT x5 (Very High) -> B
                seq = [
                    (30, BTN["L"], 0, 0),
                    (65, BTN["R"], 0, 0),
                    (100, 0, 0, 80),
                    (130, 0, -80, 0),
                    (160, 0, 0, -80),
                ]
                cur = 190
                for _ in range(freq_taps):
                    seq.append((cur, 0, 80, 0))
                    cur += 28
                exit_t = cur + 20
            else:
                # Subset (JP, US, Remix): row 0 Appearance RIGHT x(2 or 5) (Very High), then turn OFF rows 1..12
                seq = []
                cur = 30
                for _ in range(freq_taps):
                    seq.append((cur, 0, 80, 0))
                    cur += 28
                cur += 10
                for _ in range(12):
                    seq.append((cur, 0, 0, -80))      # down to next item
                    seq.append((cur + 22, 0, 80, 0))  # right = OFF
                    cur += 44
                exit_t = cur + 20
            for sf, b, sx, sy in seq:
                if sf <= t < sf + 4:
                    ws[0] = pack(b, sx, sy)
                    return ws
            if exit_t <= t < exit_t + 3 or (t > exit_t + 35 and (t % 25) < 3):
                ws[0] = pack(BTN["B"])
            return ws

        if scr == inject.SCR_VS_CSS:
            # Both P1 and P2 press A to grab/activate their puck, move UP onto portraits
            # (with P1 shifted right toward Link on vanilla), press A to drop, then START.
            if 20 <= t < 23:
                ws[0] = pack(BTN["A"])
            if 30 <= t < 33:
                ws[1] = pack(BTN["A"])
            if 45 <= t < 79:
                # On vanilla 2x6 CSS, moving right with sx=80 for ~34f lands P1 on Link (char 5) for bomb items
                sx0 = 0 if self.region == "remix" else 80
                ws[0] = pack(0, sx0, 68)
                ws[1] = pack(0, 0, 70)
            if self.css_p1_taps:
                base = 78
                for sx, sy, dur in self.css_p1_taps:
                    if base <= t < base + dur:
                        ws[0] = pack(0, sx, sy)
                        return ws
                    base += dur + 8
            confirm_t = 120
            if confirm_t <= t < confirm_t + 3:
                ws[0] = pack(BTN["A"])
                ws[1] = pack(BTN["A"])
            if 155 <= t < 158 or (t > 185 and (t % 30) < 3):
                ws[0] = pack(BTN["START"])
            return ws

        if scr == inject.SCR_STAGE_SELECT:
            base = 60
            for idx, tap in enumerate(self.stage_taps):
                sf = base + idx * 18
                if sf <= t < sf + 4:
                    if len(tap) == 3:
                        ws[0] = pack(tap[0], tap[1], tap[2])
                    else:
                        ws[0] = pack(0, tap[0], tap[1])
                    return ws
            confirm = base + len(self.stage_taps) * 18 + 16
            if confirm <= t < confirm + 3 or (t > confirm + 30 and (t % 30) < 3):
                ws[0] = pack(BTN["A"])
            return ws

        if scr == inject.SCR_VS_BATTLE:
            mi = ssb.read_match_info(mem)
            if mi is None:
                return ws
            gst = mi["status"]
            if gst == 5 or (gst == 7 and mi["was_reset"]):
                self.match_done = True
                return ws
            if gst == 0:
                if self.end_mode == "countdown-abort":
                    # Abort during countdown: let countdown run ~100 frames, then pause-quit or reset
                    ws[0] = pack(BTN["A"], 60, 0)
                    return ws
                # Hold non-zero input during countdown to exercise fv4 countdown + frame-0 input
                ws[0] = pack(BTN["A"], 60, 0)
                ws[1] = pack(BTN["Z"], -40, 0)
                return ws
            if gst in (2, 3):
                self.pause_frames += 1
                pp = self.pause_port
                if self.end_mode == "pause-quit" and self.did_pause and self.battle_ongoing >= self.end_at:
                    if 15 <= self.pause_frames < 22:
                        ws[pp] = pack(BTN["A"] | BTN["B"] | BTN["R"] | BTN["Z"])
                    return ws
                # Tilt stick while paused, then press START to unpause
                if 10 <= self.pause_frames < 25:
                    ws[pp] = pack(0, 50, 40)
                elif 35 <= self.pause_frames < 38 or (self.pause_frames > 55 and (self.pause_frames % 15) < 3):
                    ws[pp] = pack(BTN["START"])
                return ws
            if gst == 1:
                self.pause_frames = 0
                f = self.battle_ongoing
                self.battle_ongoing += 1
                # Trigger mid-match pause once
                if self.pause_at > 0 and not self.did_pause and f >= self.pause_at:
                    ws[self.pause_port] = pack(BTN["START"])
                    if f >= self.pause_at + 2:
                        self.did_pause = True
                    return ws
                # Trigger match end
                if f >= self.end_at:
                    if self.end_mode == "pause-quit":
                        ws[self.pause_port] = pack(BTN["START"])
                        return ws
                    # Walk off the right blastzone (and jump if stuck on edge) to SD cleanly
                    phase = (f - self.end_at) % 90
                    b0 = BTN["CU"] if phase in (10, 11, 45, 46) else 0
                    ws[0] = pack(b0, 80, 0)
                    ws[1] = pack(0, -40, 0)
                    return ws
                # Active gameplay script
                if self.item_switch_mode == "stopwatch-only":
                    # Patrol center stage pressing A to pick up falling Stopwatches without SDing early
                    cyc = f % 100
                    sx0 = 40 if cyc < 50 else -40
                    sx1 = -40 if cyc < 50 else 40
                    b0 = BTN["A"] if (f % 15) < 3 else 0
                    b1 = BTN["A"] if ((f + 7) % 15) < 3 else 0
                    ws[0] = pack(b0, sx0, 0)
                    ws[1] = pack(b1, sx1, 0)
                    return ws
                cyc = f % 120
                if 10 <= cyc < 14:
                    ws[0] = pack(BTN["B"], 0, -80)   # Down-B (Link pulls bomb)
                elif 45 <= cyc < 49:
                    ws[0] = pack(BTN["A"], 75, 10)   # Throw bomb / forward attack
                elif 70 <= cyc < 74:
                    ws[0] = pack(BTN["B"], 75, 0)    # Neutral/side B (boomerang/fireball)
                elif 85 <= cyc < 105:
                    ws[0] = pack(BTN["CU"] if cyc < 88 else 0, -60 if (f // 120) % 2 else 60, 0)
                else:
                    ws[0] = pack(0, 35 if cyc < 60 else -35, 0)
                p2c = f % 90
                if 20 <= p2c < 24:
                    ws[1] = pack(BTN["A"], -70, 0)
                elif 50 <= p2c < 62:
                    ws[1] = pack(BTN["Z"], 0, 0)     # Shield
                else:
                    ws[1] = pack(BTN["CU"] if p2c in (70, 71) else 0, -45 if p2c < 45 else 45, 0)
                return ws

        return ws


def record_route_a_krec(args, region, rom_path, sram_path, krec_path, stage_taps,
                        pause_at=540, end_at=1050, end_mode="sd", max_vi=9000,
                        pause_port=0, item_switch_mode="none"):
    """Run libmupen64plus in direct mode using RouteABuilder and write a poll-aligned KRC1 .krec."""
    ssb.set_region(region)
    wdir = os.path.join(args.out, "work_rec_" + os.path.basename(krec_path))
    os.makedirs(wdir, exist_ok=True)
    emu_args = argparse.Namespace(
        core=args.core, rsp=args.rsp, gfx=args.gfx, input=args.input,
        rom=rom_path, region=region, workdir=wdir, data=args.data,
        cpu=args.cpu, count_per_op=1, sram=sram_path or "blank",
        verbose=args.verbose,
    )
    e = common.make_emu(emu_args, 2)
    rr = e.rr
    C.c_int.in_dll(rr, "rr_mode").value = 1
    direct = (C.c_uint32 * 4).in_dll(rr, "rr_direct")
    rr_cur = (C.c_uint32 * 4).in_dll(rr, "rr_cur")
    rr_polls = C.c_int.in_dll(rr, "rr_polls")

    builder = RouteABuilder(region=region, stage_taps=stage_taps,
                            pause_at=pause_at, end_at=end_at, end_mode=end_mode,
                            pause_port=pause_port, item_switch_mode=item_switch_mode)
    records = []
    st = {"n": 0, "mem": None, "prev_polls": 0, "done_at": None, "stage_seen": None,
          "chars_seen": None, "scene_frame_counter": None, "pscr": None, "screens": []}

    def cb(_):
        rr.rr_vi()
        st["n"] += 1
        if st["mem"] is None:
            st["mem"] = ssb.Mem(e.map_rdram())
        mem = st["mem"]
        # Capture every PIF poll that occurred since the previous VI callback
        cur_p = rr_polls.value
        while st["prev_polls"] < cur_p:
            records.append((int(rr_cur[0]), int(rr_cur[1])))
            st["prev_polls"] += 1

        scr = mem.r8(ssb.CURRENT_SCREEN)
        if scr != st["pscr"]:
            st["screens"].append((st["n"], scr))
        if scr == ssb.SCREEN_VS_MATCH and st["pscr"] != ssb.SCREEN_VS_MATCH:
            st["scene_frame_counter"] = ssb.read_frame_counter(mem)
        st["pscr"] = scr
        if scr == ssb.SCREEN_VS_MATCH and st["stage_seen"] is None:
            mi = ssb.read_match_info(mem)
            if mi is not None and mi["status"] in (0, 1):
                st["stage_seen"] = mi["stage"]
                st["game_type"] = mi["game_type"]
                st["stock_setting"] = mi["stock_setting"]
                st["item_freq"] = mi["item_frequency"]
                st["item_toggles"] = mem.r32(mi["ptr"] + ssb.MI_ITEM_TOGGLES)
                st["item_toggles_ext"] = mem.r32(ssb.ADDR_ITEM_TOGGLES_EXT) if region == "remix" else None
                st["chars_seen"] = [ssb.read_port_info(mem, mi["ptr"], p)["char"] for p in range(2)]

        ws = builder.step(mem)
        for p in range(4):
            direct[p] = ws[p]

        if builder.match_done:
            if st["done_at"] is None:
                st["done_at"] = st["n"]
            elif st["n"] >= st["done_at"] + 260:
                e.stop()
        elif end_mode == "countdown-abort" and scr == ssb.SCREEN_VS_MATCH and st["stage_seen"] is not None:
            # Stop emulation mid-countdown (after ~150 frames on battle screen) so RMG-K aborts before GO
            st.setdefault("cd_abort_start", st["n"])
            if st["n"] >= st["cd_abort_start"] + 150:
                e.stop()
        elif st["n"] >= max_vi:
            e.stop()

    e.set_frame_callback(cb)
    e.unlimited_speed()
    e.execute()

    save_blob = None
    if sram_path and sram_path != "blank":
        with open(sram_path, "rb") as f:
            save_blob = savedata.serialize_netplay_save_sram(f.read())
    krec.write(krec_path, ssb.GOOD_NAMES[region], records, nplayers=2,
               names=("SelfTestP1", "SelfTestP2", "", ""), save_data=save_blob)
    return {
        "krec_records": len(records), "vi": st["n"], "match_done": builder.match_done,
        "stage_seen": st["stage_seen"], "game_type": st.get("game_type"),
        "stock_setting": st.get("stock_setting"), "item_freq": st.get("item_freq"),
        "item_toggles": st.get("item_toggles"), "item_toggles_ext": st.get("item_toggles_ext"),
        "chars_seen": st["chars_seen"],
        "scene_frame_counter": st["scene_frame_counter"], "screens": st["screens"],
        "ongoing_frames": builder.battle_ongoing, "did_pause": builder.did_pause,
    }


def run_cpp_export(rmg_k, krec_path, rom_path, out_stem_path):
    """Invoke the real C++ RMG-K headless exporter and return the generated .rmgr path."""
    out_dir = os.path.dirname(out_stem_path)
    os.makedirs(out_dir, exist_ok=True)
    # Remove any prior exports with the same stem so -1.rmgr is unambiguously fresh
    stem = os.path.splitext(os.path.basename(out_stem_path))[0]
    for old in glob.glob(os.path.join(out_dir, stem + "-*.rmgr")):
        os.remove(old)
    cmd = [rmg_k, "--export-krec", krec_path, "--export-rom", rom_path,
           "--export-rmgr-output", out_stem_path]
    env = os.environ.copy()
    env.setdefault("QT_QPA_PLATFORM", "offscreen")
    t0 = time.time()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=180)
    except subprocess.TimeoutExpired:
        return {"rc": -1, "elapsed_s": round(time.time() - t0, 1), "rmgrs": [],
                "stderr_tail": "TIMEOUT (180s)", "stdout_tail": ""}
    elapsed = round(time.time() - t0, 1)
    files = sorted(glob.glob(os.path.join(out_dir, stem + "-*.rmgr")))
    return {
        "rc": p.returncode, "elapsed_s": elapsed, "rmgrs": files,
        "stderr_tail": p.stderr[-400:], "stdout_tail": p.stdout[-400:],
    }


def run_resim(args, region, rom_path, sram_path, rmgr_path, tag, route_delay=37,
              frame_counter=None, item_toggles=None, item_toggles_ext=None):
    """Invoke inject.py from Route B (different route, sceneSeed only) and parse RESULT JSON."""
    rm = R.load(rmgr_path)
    wdir = os.path.join(args.out, "work_inj_" + tag)
    os.makedirs(wdir, exist_ok=True)
    cmd = [
        sys.executable, "-I", os.path.join(HERE, "inject.py"),
        "--core", args.core, "--rsp", args.rsp, "--gfx", args.gfx, "--input", args.input,
        "--rom", rom_path, "--region", region, "--workdir", wdir, "--data", args.data,
        "--cpu", str(args.cpu), "--sram", "blank" if rm.save_data else (sram_path or "blank"),
        "--route-script", "--route-delay", str(route_delay), "--route-css-dx", "12",
        "--rmgr", rmgr_path, "--out", os.path.join(args.out, "inj"), "--tag", tag,
        "--use-rmgr-scene-seed",
    ]
    if frame_counter is not None:
        cmd += ["--frame-counter", str(frame_counter)]
    if item_toggles is not None:
        cmd += ["--item-toggles", hex(item_toggles)]
    if item_toggles_ext is not None:
        cmd += ["--item-toggles-ext", hex(item_toggles_ext)]
    if rm.family_version >= 4:
        cmd.append("--v4-feed")
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    except subprocess.TimeoutExpired:
        return {"tag": tag, "summary": "inject TIMEOUT (180s)"}
    for line in p.stdout.splitlines():
        if line.startswith("RESULT "):
            return json.loads(line[7:])
    return {"tag": tag, "summary": "inject failed (rc=%d)" % p.returncode,
            "stderr": p.stderr[-400:], "stdout": p.stdout[-400:]}


def ensure_sram(args, region, rom_path):
    if region == "remix":
        return "blank"
    sram_path = os.path.join(args.out, "unlock_all_%s.sram" % region)
    if os.path.exists(sram_path):
        return sram_path
    cmd = [
        sys.executable, "-I", os.path.join(HERE, "savedata.py"),
        "--core", args.core, "--rsp", args.rsp, "--gfx", args.gfx, "--input", args.input,
        "--rom", rom_path, "--region", region, "--workdir", os.path.join(args.out, "work_sram_" + region),
        "--data", args.data, "--cpu", str(args.cpu), "--out", sram_path,
    ]
    subprocess.run(cmd, check=True, timeout=60)
    return sram_path


def main():
    ap = argparse.ArgumentParser(description="Automated per-ROM, per-stage RMGR self-test (Checklist 2.5).")
    ap.add_argument("--rmg-k", required=True, help="path to built headless RMG-K executable")
    ap.add_argument("--core", required=True, help="path to libmupen64plus.so")
    ap.add_argument("--rsp", required=True, help="path to mupen64plus-rsp-hle.so")
    ap.add_argument("--gfx", required=True, help="path to nullgfx.so")
    ap.add_argument("--input", required=True, help="path to rr_input.so")
    ap.add_argument("--data", default=os.path.join(common.REPO, "Source/3rdParty/mupen64plus-core/data"))
    ap.add_argument("--rom-dir", required=True, help="directory containing J, US, and Remix 2.0.1 ROMs")
    ap.add_argument("--out", required=True, help="output directory for krecs, rmgrs, pickles, and results.json")
    ap.add_argument("--roms", default="jp,us,remix", help="comma-separated subset of jp,us,remix")
    ap.add_argument("--stages", default="0,1,2,3,4,5,6,7,8",
                    help="comma-separated vanilla stage IDs (0..8) to test on JP/US; Remix defaults to Dream Land + Saffron")
    ap.add_argument("--cpu", type=int, default=1, choices=(0, 1, 2))
    ap.add_argument("--route-delay", type=int, default=37, help="Route B Title idle delay (default 37, not %%64==0)")
    ap.add_argument("--pause-at", type=int, default=180, help="ongoing frame to trigger mid-match pause (0 disables)")
    ap.add_argument("--end-at", type=int, default=750, help="ongoing frame to begin SD / match end")
    ap.add_argument("--end-mode", choices=("sd", "pause-quit", "countdown-abort"), default="sd")
    ap.add_argument("--pause-port", type=int, default=0, choices=(0, 1))
    ap.add_argument("--item-switch-mode", choices=("none", "subset", "stopwatch-only"), default="none")
    ap.add_argument("--item-toggles-match", action="store_true",
                    help="Pass Route A's recorded item_toggles (+ Remix extended bitmask) to inject.py")
    ap.add_argument("--remix-cases", default="", help="comma-separated subset of REMIX_STAGES names")
    ap.add_argument("--frame-counter-match", action="store_true",
                    help="Remix diagnostic: also pass Route A's scene_frame_counter to inject.py --frame-counter")
    ap.add_argument("--reuse-rmgrs", action="store_true",
                    help="Skip Route A recording + C++ export when a non-empty -1.rmgr already exists")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    roms = [r.strip() for r in args.roms.split(",") if r.strip()]
    stages = [int(x) for x in args.stages.split(",") if x.strip()]
    remix_filter = {x.strip() for x in args.remix_cases.split(",") if x.strip()}
    results = []

    print("%-6s %-16s %-5s %-7s %-6s %-6s %s" % ("ROM", "Stage", "StgID", "Frames", "Items", "Pause", "Result"), flush=True)
    print("-" * 80, flush=True)

    for region in roms:
        rom_path = os.path.join(args.rom_dir, DEFAULT_ROMS[region])
        if not os.path.exists(rom_path):
            print("SKIP %s: missing ROM %s" % (region, rom_path), flush=True)
            continue
        sram_path = ensure_sram(args, region, rom_path)
        if region == "remix":
            cases = [(nm, None, taps) for nm, taps in REMIX_STAGES if not remix_filter or nm in remix_filter]
        else:
            cases = [(VANILLA_STAGES[sid][0], sid, VANILLA_STAGES[sid][1]) for sid in stages]

        for cname, expected_sid, taps in cases:
            tag = "%s_%s" % (region, cname)
            krec_path = os.path.join(args.out, "krecs", tag + ".krec")
            os.makedirs(os.path.dirname(krec_path), exist_ok=True)

            # Step 1 & 2: record scripted Route A krec + C++ RMG-K headless export
            rmgr_stem = os.path.join(args.out, "rmgrs", tag + ".rmgr")
            existing_rmgr = os.path.join(args.out, "rmgrs", tag + "-1.rmgr")
            if args.reuse_rmgrs and os.path.exists(existing_rmgr) and os.path.getsize(existing_rmgr) >= 136:
                rec_info = {"reused": True}
                exp_info = {"rc": 0, "elapsed_s": 0.0, "rmgrs": [existing_rmgr]}
            else:
                rec_info = record_route_a_krec_subprocess(args, region, rom_path, sram_path, krec_path, taps)
                exp_info = run_cpp_export(args.rmg_k, krec_path, rom_path, rmgr_stem)
            if not exp_info["rmgrs"]:
                row = {"rom": region, "case": cname, "record": rec_info, "export": exp_info,
                       "resim": {"summary": "NO RMGR PRODUCED"}}
                results.append(row)
                with open(os.path.join(args.out, "results.json"), "w") as f:
                    json.dump(results, f, indent=2)
                print("%-6s %-16s %-5s %-7s %-6s %-6s %s (screens=%s)" % (
                    region, cname, str(rec_info.get("stage_seen")), "-", "-", "-",
                    "NO RMGR PRODUCED", rec_info.get("screens")), flush=True)
                continue

            rmgr_path = exp_info["rmgrs"][0]
            if os.path.getsize(rmgr_path) < 136:
                row = {"rom": region, "case": cname, "record": rec_info, "export": exp_info,
                       "resim": {"summary": "EMPTY RMGR (0 bytes)"}}
                results.append(row)
                with open(os.path.join(args.out, "results.json"), "w") as f:
                    json.dump(results, f, indent=2)
                print("%-6s %-16s %-5s %-7s %-6s %-6s %s" % (
                    region, cname, str(rec_info.get("stage_seen")), "-", "-", "-", "EMPTY RMGR"), flush=True)
                continue
            rm = R.load(rmgr_path)
            seated = rm.seated()
            nf = len(rm.inputs[seated[0]]) if seated and seated[0] in rm.inputs else 0
            n_item_frames = len(rm.items)
            n_pause_frames = sum(len(v) for v in rm.pauses.values())
            pausing_ports = sorted({
                pport for pf in rm.pauses.values() for row in pf.values() for (_, _, _, pport) in row.values()
            })

            # Step 3: re-simulate from Route B using sceneSeed ONLY
            fc = rec_info.get("scene_frame_counter") if args.frame_counter_match else None
            itog = rec_info.get("item_toggles") if args.item_toggles_match else None
            itog_ext = rec_info.get("item_toggles_ext") if args.item_toggles_match else None
            resim = run_resim(args, region, rom_path, sram_path, rmgr_path, tag,
                              route_delay=args.route_delay, frame_counter=fc,
                              item_toggles=itog, item_toggles_ext=itog_ext)
            row = {
                "rom": region, "case": cname, "expected_stage": expected_sid,
                "actual_stage": rm.settings.get("stage"), "family_version": rm.family_version,
                "scene_seed_valid": rm.settings.get("scene_seed_valid"),
                "item_frames": n_item_frames, "pause_frames": n_pause_frames,
                "pausing_ports": pausing_ports, "record": rec_info,
                "export": {"rc": exp_info["rc"], "elapsed_s": exp_info["elapsed_s"], "rmgr": rmgr_path},
                "resim": resim,
            }
            results.append(row)
            summary = resim.get("summary", "unknown")
            if expected_sid is not None and rm.settings.get("stage") != expected_sid:
                summary = "WRONG STAGE (got %s, exp %s); %s" % (rm.settings.get("stage"), expected_sid, summary)
            print("%-6s %-16s %-5s %-7d %-6d %-6d %s" % (
                region, cname, str(rm.settings.get("stage")), nf, n_item_frames, n_pause_frames, summary), flush=True)
            with open(os.path.join(args.out, "results.json"), "w") as f:
                json.dump(results, f, indent=2)


def record_route_a_krec_subprocess(args, region, rom_path, sram_path, krec_path, taps):
    """Run record_route_a_krec in an isolated child process (libmupen64plus is a singleton)."""
    cmd = [
        sys.executable, "-I", os.path.abspath(__file__),
        "--_worker-record",
        "--core", args.core, "--rsp", args.rsp, "--gfx", args.gfx, "--input", args.input,
        "--data", args.data, "--rom", rom_path, "--region", region,
        "--sram", sram_path or "blank", "--out", args.out,
        "--krec-out", krec_path, "--taps", json.dumps(taps),
        "--cpu", str(args.cpu), "--pause-at", str(args.pause_at),
        "--end-at", str(args.end_at), "--end-mode", args.end_mode,
        "--pause-port", str(args.pause_port),
        "--item-switch-mode", args.item_switch_mode,
    ]
    if args.verbose:
        cmd.append("--verbose")
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    except subprocess.TimeoutExpired:
        return {"error": "worker TIMEOUT (180s)"}
    for line in p.stdout.splitlines():
        if line.startswith("REC_INFO "):
            return json.loads(line[9:])
    return {"error": "worker failed rc=%d" % p.returncode, "stderr": p.stderr[-400:]}


def _worker_entry():
    ap = argparse.ArgumentParser()
    ap.add_argument("--_worker-record", action="store_true")
    ap.add_argument("--core", required=True)
    ap.add_argument("--rsp", required=True)
    ap.add_argument("--gfx", required=True)
    ap.add_argument("--input", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--rom", required=True)
    ap.add_argument("--region", required=True)
    ap.add_argument("--sram", default="blank")
    ap.add_argument("--out", required=True)
    ap.add_argument("--krec-out", required=True)
    ap.add_argument("--taps", default="[]")
    ap.add_argument("--cpu", type=int, default=1)
    ap.add_argument("--pause-at", type=int, default=540)
    ap.add_argument("--end-at", type=int, default=1050)
    ap.add_argument("--end-mode", default="sd")
    ap.add_argument("--pause-port", type=int, default=0)
    ap.add_argument("--item-switch-mode", default="none")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    info = record_route_a_krec(
        a, a.region, a.rom, a.sram, a.krec_out, json.loads(a.taps),
        pause_at=a.pause_at, end_at=a.end_at, end_mode=a.end_mode,
        pause_port=a.pause_port, item_switch_mode=a.item_switch_mode,
    )
    print("REC_INFO " + json.dumps(info), flush=True)


if __name__ == "__main__":
    if "--_worker-record" in sys.argv:
        _worker_entry()
    else:
        main()
