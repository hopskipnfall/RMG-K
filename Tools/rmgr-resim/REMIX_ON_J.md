# Smash Remix (Japanese preset) matches re-simulated on the vanilla J ROM

Experiment: take Smash Remix 2.0.1 `.rmgr` files recorded with Remix's Japanese gameplay preset
(other gameplay toggles at default, Remix's Japanese-version fighters only, a vanilla stage, items off,
two humans), re-simulate them on the vanilla Japanese ROM with the `rmgr-resim` harness and compare
every StateFrame field per frame. Remix source consulted: JSsixtyfour/smashremix @ 5e04fe7 (March 2026).

## Method (`inject.py --remix --scene-k K --align-start`)

* Route into a J battle through the krec route (as in the seed test), then, on the callback where the
  screen id becomes `0x16`, write the match setup (stage, characters mapped 0x2A->0x00 ... see `remix.py`,
  costumes, teams, stocks, time, game type, damage ratio, items, slot types) and the scene seed. The
  game does load the written stage and characters (Hyrule and Congo ran with their own geometry).
* Scene seed = file `rngSeed` stepped back `K` LCG draws (`remix.step_back`). `remix_sweep.py` tries K = 0..12
  with a 500-frame cap and ranks by first divergent frame.
* Inputs: the file's InputFrames. Matches that use ports 1 and 2 (Hyrule) run with four controllers present.
* Core: the headless-export core, dynarec (`--cpu 2`). Sanity check: match 2 of the vanilla J session with
  `--scene-seed` gives 11681/11681 identical frames on the dynarec **and** the interpreter, and the two
  pickles (all frames and the seed log) are equal. The interpreter took 95 s, the dynarec 13 s.
* Expected differences, reported apart: `combo_hits`, `combo_damage`. (The match timer is not a StateFrame field.)

### Two start-state differences that need `--align-start`

Without it every match diverges on frame 0 (checked on match 1), for reasons unrelated to physics:

1. Spawn data. Remix puts P1/P2 at (-1400, 904)/(1400, 907) facing each other. The J ROM's Dream Land
   puts port 0 at (0,0) and port 1 at (-1397, 904). Remix's frame-0 `facing`, `x`, `y` therefore differ and
   the first jump goes forward in Remix and backward in J.
2. Per-port stocks. Remix files carry different starting stocks per port (e.g. 1 vs 4). The J ROM has one
   global stock count.

`--align-start` writes the file's frame-0 x, y, facing and stock count (FTStruct `stock_count` and the
port's stock byte) into the fighters on the callback that records frame 0. Everything after is the J game's own logic.

## Results (10 matches)

K: all of K = 0..12 gave the same first divergent frame in every match, because every divergence happens
before any gameplay-visible RNG draw. K is therefore **not determined** by this experiment; K = 0 is
reported (ties go to the smallest K). A longer-lived re-simulation would be needed to pin it.
"Identical frames" = frames before the first real divergence. Port numbers in parentheses.

| # | file | stage | fighters (J) | K | recorded frames | identical frames | first real divergence |
| - | --- | --- | --- | - | --: | --: | --- |
| 1 | 20261001-184251-nue-shido | Dream Land | Mario (0), Fox (1) | 0* | 1648 | 110 | f110 port1 `action_frame` 0 vs 1 (Turn); f114 `facing` -1 vs 1; f117 action 23 vs 22 |
| 2 | 20261203-203439-nue-bandicool-zabbb | Hyrule Castle | Falcon (1), Link (2) | 0* | 8472 | 117 | f117 port1 `x` 2541.44 vs 2541.20, `y` 1758.0 vs 1707.8, `vx` -27.16 vs -27.28; f134 action 27 vs 32 |
| 3 | 20261203-204031-nue-bandicool-zabbb | Congo Jungle | Fox (0), DK (1) | 0* | 11087 | 1 | f1 port1 `x` 1682.50 vs 1679.0, `vx` -56.50 vs -60.0 |
| 4 | 20261001-192925-nue-shido | Dream Land | Link (0), Falcon (1) | 0* | 3662 | 15 | f15 port1 `y` 654.0 vs 584.6 (entry fall); f21 action 33 vs 32 |
| 5 | 20261206-164644-bandicool-nue | Dream Land | Link (0), Jigglypuff (1) | 0* | 1797 | 99 | f99 port1 action 48 vs 213, `vy` 0 vs -60.5 |
| 6 | 260916174623-nue-shido-10-2 | Dream Land | Fox (0), Pikachu (1) | 0* | 1454 | 87 | f87 port0 `x` -1722.47 vs -1720.47, `vx` -10.5 vs -8.5 |
| 7 | 260916174623-nue-shido-14-2 | Dream Land | DK (0), Samus (1) | 0* | 1743 | 220 | f220 port0 `x` 1283.65 vs 1285.65, `vx` -18.70 vs -16.70 |
| 8 | 20261208-222427-kusora-chiikawa | Dream Land | Kirby (0), Samus (1) | 0* | 2992 | 458 | f458 port1 `x` 1530.08 vs 1528.08, `vx` 49.0 vs 47.0 |
| 9 | 20261208-180302-kusora_YotubeLive-nue | Dream Land | Yoshi (0), Luigi (1) | 0* | 905 | 110 | f110 port0 `x` 484.96 vs 484.88, `vx` 28.76 vs 28.72 |
| 10 | 20261001-192217-nue-shido | Dream Land | Jigglypuff (0), Ness (1) | 0* | 3405 | 12 | f12 port1 `y` 721.55 vs 654.90 (entry fall); f20 action 33 vs 32 |

`*` K tied across 0..12. Combo fields (`combo_hits`, `combo_damage`) first differ at frames 135, 492, 325, 67, 99, none,
1349, 1030, 252, 307 (match 6 never differs before its first real divergence); they are excluded from "real".
Match 6 is the only one where the J run lasted longer than the file (1575 vs 1454 frames); in the others the J run
ends earlier (a different knockout) after it has diverged. Nothing in these runs is an identical match.

## Explanations

* Frame-0 spawn and stock differences: ROM data and Remix per-port stocks, handled by `--align-start`.
  Remix stage spawn points are Remix's own (`Stages.asm`/stage patches), not part of the Japanese preset.
* Matches 1, 4, 10 (and probably 5): the very first divergence is a one-frame timing offset in
  status entry. In Remix, Turn (action 18) often starts with `action_frame` 1..7; in the vanilla J recordings
  (both J matches in the original session) every Turn starts at 0. In the Remix files the starting value is 0 in
  about 70% of Turns and 1-7 otherwise, so something in Remix delays or pre-advances status counters in some
  circumstances. The entry fall in matches 4 and 10 shows the same one-tick offset (the y differs by one frame of
  fall speed). A turn that ends one tick early in J also does not complete its `lr` flip before Dash starts, which is
  why `facing` then differs and the jump becomes JumpB vs JumpF. I did not find the Remix code responsible
  (nothing in `Tripping.asm`, which only hooks 0x8013E918 and is a no-op with Tripping off); not proven.
* Matches 6, 7, 8, 9: a velocity difference of exactly 2.0 (match 9: 0.04) at the first moment the fighter
  gets a momentum or ground-speed update. Candidate cause: the Japanese-preset toggles `Momentum Slide`,
  `Japanese Stun/Sleep`, `Hitlag`, `DI`, `Shield Stun` (Toggles.asm lines ~2419-2425), which re-implement J behaviour on the
  US-based Remix engine and need not equal the J ROM's own code to the last unit. Not verified per move.
* Match 3 (Congo) differs on frame 1 in velocity and x: the Congo spawn (barrel/entry) sets velocity, which
  `--align-start` does not copy (only x, y, facing, stocks). That is a limit of my alignment, not evidence about Remix.
* Match 2: tiny x/vx difference (0.24) then y: a physics divergence in the air, cause not investigated.
* Match 5: Jigglypuff/Link at f99, action 48 (J) vs 213 (Remix); a hit/knockback reaction differing, not investigated.

## Not done / caveats

* K could not be determined (see above): the first divergences all precede RNG-visible events.
* Divergence causes beyond what is written above were not traced to Remix instructions; there was no
  instruction-level diff against the J ROM.
* Only costumes 0-3 were used (Remix's 4-9 have no J equivalent). Not run: items on, other toggles, other stages.
* The match timer was not compared (not recorded).
* Re-simulations after the first divergence are not meaningful: later differences cascade.

## Files

`remix.py` (id map, LCG step back), `remix_sweep.py` (K sweep + full run), `inject.py` options `--remix`,
`--scene-k`, `--align-start`, `--pre-trace`; `compare.py` takes an `expected` field set; `common.py` adds `--cpu 2`.
