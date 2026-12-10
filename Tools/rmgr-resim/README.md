# rmgr-resim: can an .rmgr re-simulate its match?

Tests whether `MatchSettings` (incl. `rngSeed`) plus the per-frame `InputFrame`s
are enough to deterministically re-run a vanilla Japanese SSB64 match, by
driving `libmupen64plus` headlessly and reading RDRAM the way
`Source/RMG-Core/Replay.cpp` / `ReplayMemory.cpp` do (JP addresses).

## Pieces

| file | role |
| --- | --- |
| `rr_input.c` | input plugin + PIF sync callback: feeds a krec tape (tape mode) or per-frame words (direct mode) |
| `nullgfx.c` | video plugin that does nothing but raise the DP interrupt (the game stalls without it) |
| `emu.py`, `common.py` | ctypes driver; core config mirrors `apply_kaillera_deterministic_settings` |
| `ssb.py` | JP addresses, `Recorder` (a port of `Replay::OnFrame`), LCG helpers |
| `krec.py`, `rmgr_read.py`, `compare.py` | readers and the per-frame, all-field comparison |
| `savedata.py` | builds the starting SRAM (see "Save data") |
| `control.py` | replay a krec from power-on, one pickle per match |
| `inject.py` | different route + settings + seed + recorded inputs, then compare |
| `run_matrix.py` | control comparison plus the injection variants for every .rmgr |
| `align.py` | finds each rmgr's frame 0 inside the krec |

Build: `cc -shared -fPIC -O2 rr_input.c -o rr_input.so`, same for `nullgfx.c`
(include path: the core's `src/api`). Use `libmupen64plus.so` and
`mupen64plus-rsp-hle.so` from a normal build. Interpreter only (`--cpu 1`).

    python3 -I control.py --core ... --rsp ... --gfx nullgfx.so --input rr_input.so \
        --rom ROM --workdir W --krec K.krec --out OUT
    python3 -I inject.py  <same> --krec K.krec --rmgr M.rmgr --out OUT --tag T \
        [--route-open N] [--no-seed] [--seed-phase after-first-draw] [--timers WAIT,BLINK]

## Save data

The krecs carry no save (0x16) record, so the original players' own SRAM was
used. A blank save does not reproduce their menu inputs (the VS options cursor
wraps to a different row without Item Switch unlocked; later matches need the
newcomers unlocked). `savedata.py` writes a game-formatted save with every
unlock bit set and the checksum recomputed. It is not committed; generate it:

    python3 -I savedata.py --core ... --rsp ... --gfx ... --input ... --rom ROM \
        --workdir W --out unlock_all.sram

Then pass `--sram unlock_all.sram` (the default is `unlock_all.sram` next to the
scripts). `--sram blank` gives the plain blank.

## Findings (Dream Land session, 31 matches, vanilla J ROM)

- Control (krec from power-on): matches 1 and 2 reproduce every StateFrame field
  on every frame, except one or two single frames where the recorded stick differs.
- Injection (different route, recorded settings, seed and inputs): identical until
  Whispy's wind starts at the wrong time. `rngSeed` is captured after Dream Land's
  stage init has drawn `whispy_wind_wait` / `whispy_blink_wait`
  (GRCommonGroundVarsPupupu at 0x8012EFA0), so the seed cannot reproduce them.
  Copying those two timers at the frame-0 callback fixes match 2 up to frame 8750.
- A further periodic, gameplay-invisible RNG consumer fires at different frames in
  the two routes (match 2: 4 steps at frame 6576 instead of 2 steps at 6615),
  shifting the seed stream; gameplay diverges at frame 8751.
