# Desync checker and batch workflow

Tools for archiving Project64k matches as `.rmgr` replays and telling whether
the replay stayed in sync with what was played. Python 3 standard library
only.

| File | What it is |
| --- | --- |
| `rmgr.py` | Small `.rmgr` reader (format versions 5 and 6; header, core events, smash64 events; unknown events and trailing fields are skipped using the file's own `EventPayloads`). |
| `check.py` | Scores one or more `.rmgr` files as a session: `ok`, `suspect` or `desync` per match and per session, with reasons and frames. |
| `archive.py` | Batch workflow: convert each krec at counter factor 1 and 2, export, score, pick the counter factor, write reports. Resumable. |
| `rewind.py` | End-to-end Project64k converter with automatic `0x18` confetti-frame rewind search, krec match-length consistency check, M1 CF/cheat fallback search, opening-SD consensus, and `manifest.json` generation. |
| `players.py` | Who played in a Project64k krec (see the README). |
| `test_check.py`, `test_rewind.py`, `test_archive.py`, `test_players.py`, `testutil.py` | Tests (`python3 -I test_check.py`, `python3 -I test_rewind.py`, `python3 -I test_archive.py`, `python3 -I test_players.py`). |

## Why

Replaying inputs on another emulator setup can desync: the wrong counter
factor shifts menu timing by about 5 frames, and missing cheats leave the
game on its default rules. A desynced replay still writes valid-looking
`.rmgr` files, so the content has to be checked.

## check.py

```
python3 check.py [--expect stock:4,items:off,mode:stock,time:3,teams:off,stage:6]
                 [--session-frames N] [--humans N] [--by-stem] [--json out.json] [-v] FILE_OR_DIR...
```

The files are one session (a krec's `<name>-1.rmgr`, `-2`, ...); with
`--by-stem` a directory of several sessions is split by name. Exit status is
0 when every session is `ok`. `--expect` states the rules you know were
played; a mismatch is a `desync` reason on its own. Empty or corrupt files
are listed as unreadable and do not count as matches.

A match is `desync` if it has an impossible/expected-rule violation, or two
unrelated weak signs; `suspect` if it has one weak sign; otherwise `ok`. The
session verdict is the worst match. Each reason carries the frame to go and
watch. Weak signs that share a cause (the players idle or away) count once.

### Signs that are kept

Thresholds come from the samples below. "Good" is live-recorded matches
(in sync by definition); "bad" is exported replays that desynced.

| Sign | Level | Threshold | Good | Bad |
| --- | --- | --- | --- | --- |
| Character/stage ID not selectable (vanilla roster, or 0x1B/0x1C/above 0x60), or state character differs from the settings | desync | any | none | none (not triggered; kept for other desyncs) |
| `--expect` rules differ | desync | any | none | the missing-cheat session differs on mode |
| Time match runs to its limit (`timer_end`) | weak | within 15 frames of limit x 3600 | none | 2 of 2 (10800, 10802 frames) |
| Few damage events (`low_engagement`), hit clusters per minute | weak (inactivity) | below 8, matches over 1 min | 13.7 to 31.2 (vanilla), 33.9 to 46.0 (2v2) | 3.0, 5.3, 8.9, 16.3 |
| Longest stretch with nobody damaged (`damage_free_gap`) | weak (inactivity) | above 2000 frames | at most 1582 | 4302, 2360, 2449, 2250 |
| A fighter not moving (`frozen_fighter`) | weak (inactivity) | above 600 frames | at most 443 | 731 (others lower) |
| All players neutral (`all_neutral_run`), one port neutral on over 90% of frames | weak (inactivity) | above 600 frames / 90% | at most 273 frames / 47% | 455 frames / 39% (not flagged) |
| Short/aborted match with zero inputs (`tiny_no_inputs`) | weak | `30 <= frames < 300` (or aborted `< 1800`) with 0 non-neutral inputs on all human ports, or `frames >= 120` with 0 non-neutral inputs on any human port | 0/31 live vanilla J, 0/10 teams, 0/1,668 live Remix (0.00% FP); real wrong-stage quits (`66eab4bd0202` M1, `66e44efc0203` M1) remain `ok` | catches zero-input desynced tiny matches (`66f28cb20303` M3 `0/83`, `689ae8500102` M7 P2 `0/219`) |
| Huge match | weak | above 30000 frames | at most 19003 | 52335, 94074 |
| Odd stock count | weak | 21 or more stocks | 4 | 99 (menus drifted), 2 of 2 |
| CPU player seated (not with `--humans 1`: a one-player krec is played against CPUs) | weak | any | none | 2 of 2 |
| Aborted match | note | informational only; players often quit out for wrong stage or rematch — judge played frames with the other checks | 0% FP (downgraded from `suspect` after 6/7 user-labelled aborts were good and 3.00% Remix FP) | genuine desyncs in aborted matches are still caught by `length_mismatch` and gameplay heuristics |
| Stock match ended with several sides alive (vanilla ROM only) | weak | any | none | none |
| Setting outlier against the session's majority | weak | sessions of 4+ matches, majority 60%+ | none | n/a |
| Unprovoked / ordinary-state stock losses (`unprovoked_deaths`) | weak | 2+ consecutive losses with no hit in the 185 frames before the last alive frame; or 40%+ of 3+ losses (min 2); or any single loss with no hit for 350+ frames; or 50%+ of 3+ losses from ordinary jump/fall states with no hit in the previous 50 frames | 0 flagged in all 31 vanilla + 10 teams live matches (max hit-free death gap 264) | 3 of 3 labelled desyncs (`6848437a0204-2`, `-3`, `68f9ec9e0103-2`) |
| Distance shift (`distance_shift`) | weak | matches >= 3000 frames; after/before median nearest-fighter distance >= 2.0x (900+ frames each side) and post-split median >= 2600 | 0/31 live vanilla J (0.0%), 0/10 teams (0.0%), 30/1,668 live Remix (1.80%); fixes `66e17b850202` M4 (`good`, 1.85x) | catches severe post-desync drift (`6848437a` M3 2.57x, `68f9ec9e` M2 2.77x, `66e17b85` M1 2.46x, `66e02a4a` M3 2.57x, `66e18f4b` M5 2.82x) |
| Krec match-length mismatch (`length_mismatch`) | desync | `abs(frames - expected_frames) > 360` (±6.0 s), excluding quick aborts (`end_reason == 0` and `< 300` frames); see "Krec match-length consistency check" below | 0 of 11 confident matches (min `-77f`, max `+165f` / 2.75 s, median `41f` / 0.68 s) | Catches all known false negatives & desyncs (`689ae850` M5 `-4336f`, `6848437a` M2 `-5039f`, `67b894f00101` M1 `-8015f` / M2 `-1448f`, `66e17b850202` M1 `-6396f`, `69665e440202` M1 `-813f`) |
| CPU match unverified (`cpu_unverified`) | weak | any seated CPU (`slot_type == 1`) without krec length verification | 0 (human live sets) | Prevents CPU matches (e.g. `67b894f00101` M1/M2) from ever being marked `ok` on human-calibrated heuristics alone; in `rewind.py`, CPU matches are marked `skipped: "cpu"` and routed to review |
| Matches cover under 25% of the krec (`--session-frames`), or more than 100% | weak / desync | 0.25 | 31% to 53% in the sample run's plausible sessions | 5% to 11% (the wrong counter factor ended the run of matches early) |

### Krec match-length consistency check (`estimate_match_length`)

Different `0x18` RNG seeds can occasionally look plausible under combat/SD heuristics while ending thousands of frames early (for example `689ae8500102` M5 at rewind `-2`: 4,818 frames vs real ~9,150 frames). To catch these independent of the match simulation:

1. **Start anchor (`go_rr_idx`):** The krec poll index when `game_status` transitions from `0` (countdown) to `1` (frame `0` of `.rmgr`). This happens before any in-match RNG affects gameplay and is identical across all rewind candidates.
2. **End detection from krec stick motion alone:** During live play, at least one player moves the analog stick (`|Δsx| >= 6` or `|Δsy| >= 6`) continuously. On `GAME SET` followed by VS Results (`0x18`: ~99 `GAME SET` VIs + 84 `mnVSResultsFuncStart` load VIs + >= 370 `AllowExitWait` tics = >= 553 VIs / 9.2 s), analog stick motion drops to near-zero even while players mash `START`/`A`/`B`.
3. **Estimator:** Scan for a Smash 64 pause-quit (`START` edge on port `p` followed without an unpause `START` within 600 polls by `A+B+Z+R` `0xE010` or `L+R+A+Start` `0x9030` -> returns `(start_off, "abort")`, fixing aborted matches that skip `0x18` straight to CSS such as `678ce2440203` M1 with 0-frame error). Otherwise wait for the first 60-poll window with at least 6 stick-motion polls (so an opening AFK/idle wait at GO is never mistaken for match end), scan forward for the first 420-poll (7.0 s) window containing at most 9 stick-motion polls accompanied by a `START` press within 1,200 polls, EOF, or a >= 600-poll quiet window (avoiding false positives on mid-match standoffs like `66e02a4a0102` M1), and backtrack to the last stick-motion poll `end_rr`. `expected_frames = end_rr - go_rr_idx` (or `len(records) - go_rr_idx` if the krec ends mid-match).
4. **Error bar & calibration:** Across all 18 confident clean matches in `round4-out` (including Match 1s, Round 2 fixed matches, and the newly rescued `poll_shift=+1` matches), signed error (`actual - expected`) ranges from **`-76` frames (`-1.27 s`) to `+209` frames (`+3.48 s`)** (17/18 within `±78f` / `±1.30 s`; the `+209f` outlier is `68f9ec9e0103` M1's final-stock Star KO where players put down the stick early), with median absolute error **`36.5` frames (`0.61 s`)**. The error bar is set to **`±360` frames (`±6.0 s`)**. Any candidate outside `±360` frames raises `length_mismatch` (`desync`). When multiple clean candidates pass, `rewind.py` picks the one closest to `expected_frames`, and sets `needs_review: true` if a diverged runner-up (> 30 f frame difference) is within 120 frames (2.0 s) of the winner's `|length_diff|`.

### Per-match `0x16` entry poll-shift search (M1 and M2+)

`scVSBattleStartBattle()` on `0x16` has the same ±1 VI PI-DMA / `ViRefresh` load-time difference as `mnVSResultsFuncStart()` on `0x18`, which can shift the krec controller poll index at any match's `0x16` entry by ±1 VI:
- **Match 1:** When Match 1 fails at `poll_shift = 0` (and is not a CPU match), `rewind_export.py` tries bounded `0x16` entry poll shifts `(0, +1, -1, +2, -2)` and carries the winning poll shift forward. If Match 1 passes at `0`, no extra candidates run (preserving Match 1 byte-identity). If poll shifts do not fix Match 1, `rewind.py` falls back to bounded CF (`1, 3`) x cheat-subset search (`--m1-poll-shifts 0`, capped subsets, early-stopping).
- **Match 2+:** Stage 1 tests the requested `0x18` rewinds (`0, -1, -2, -3, +1`) at `poll_shift = 0`. If Stage 1 finds a clean match (or the match has a CPU), Stage 2 is skipped. Otherwise Stage 2 tests non-zero `0x16` entry poll shifts (`+1`, then `-1`) combined with the `0x18` rewinds, stopping on the first poll shift that yields a clean match, and carries **both** the winning `0x18` seed and winning `0x16` poll shift forward in the parent.

### Deliberate opening SDs (12-character battle handicap)

In a 12-character battle, only ONE player SDs `N` consecutive times at match start to set the stock handicap while the other player waits untouched at 0% damage and does not attack until the SDs finish. `detect_opening_sds` (single-match: human-only, first SD `<= 750f`, subsequent steps `<= 550f`) and `consensus_opening_sds` (multi-candidate: human-only, identical `(frame, port)` stock loss across all rewind candidates strictly before `first_divergence_frame`) require real combat to follow (`first_damage_frame is not None`) and every non-SDing seated port to stay at 0% damage, lose 0 stocks, and perform 0 attacks (`action >= AS_ATTACK_FIRST`) through the last opening SD. Matches where both players lose stocks early, where the waiting player takes damage or attacks, or where a CPU is seated are rejected (0% FP on all 1,668 live Remix replays and 31 live vanilla J replays). Excused opening SDs are omitted from `unprovoked_deaths`, `ordinary_state_deaths`, `max_death_hit_gap`, and `max_damage_free_gap`, and recorded under `opening_sds` and `twelve_char_series` in `manifest.json`.

### Results on the calibration sets

| Set | Files | Verdict |
| --- | --- | --- |
| Good: vanilla J, live (`generated with 18c95402`) | 31 | 31 `ok`, session `ok` |
| Good: Smash Remix 2v2 (`new teams`) | 10 readable + 1 empty | 10 `ok`; the empty file is reported unreadable; session `ok` |
| Bad: replays-window export (`generated with 93e7bbdc`) | 2 | both `desync` (4 or more unrelated weak signs each: CPU, 99 stocks, huge, inactivity, abort) |
| Bad: missing cheats (`251001203505-pj64k-68dd11e90102-1/-2`) | 2 | both `desync` (time match to the limit plus low engagement) |

A wider check on 1,817 other live-recorded Remix and test files
(unlabelled, so only a rough false-positive guide): 1,706 `ok`, 94
`suspect`, 8 `desync` (these include the two missing-cheat files). Almost
all of the others are players aborting matches, idling for a minute or
playing with CPUs, which is also a reason to look at a session.

### Tried and dropped

- Stocks increasing: happens in good 2v2 data. Dropped.
- Damage jumps (largest single increase 16 to 36 in good, 30 to 34 in bad) and
  position jumps between frames (up to 1180 in good, 873 in bad): no
  separation. Dropped.
- Fraction of neutral inputs: 0.16 to 0.47 in good, 0.25 to 0.39 in bad.
  Only kept for the extreme (over 90%).
- Self-destructs (naive 120-frame window): originally had a bug where the death
  frame's own 45 frames of hitstun counted as "was hit". Replaced by
  `unprovoked_deaths` (anchored at the last alive frame, 185-frame window,
  consecutive runs, 350-frame single-SD gap, and ordinary-state KOs).
- "Stock match ended with several sides alive" on Smash Remix: 29 false
  positives in live data (pause-menu and Salty Runback endings). Vanilla ROM
  only.

The damage and position signals can only catch a desync that changes how the
players play. A desync that lands on the same rules and plausible play would
pass, which is why an archive run should still spot-check the listed frames.

### Sample run on old Project64k krecs

The first run on real Project64k krecs (10 vanilla J files, six candidates
each: counter factor 2 and 1, each with the file's cheats, with the "0_設定"
cheat forced and with no cheats) changed three things:

- A krec that covers a lot of lobby and menu time has a low share of match
  time even when it is in sync (plausible sessions: 31%, 34%, 46%, 51%, 53%), so
  the coverage threshold went from 0.4 to 0.25. The candidates that clearly
  went wrong stopped producing matches early: 5% to 11%.
- `cpu_slot` is skipped with `--humans 1` (`archive.py` passes the krec's
  player count): one-player krecs are played against CPUs.
- `archive.py` also ranks candidates by the frames in matches whose own
  verdict is ok (`ok_frames`): a replay that drifts early gets few. In the
  sample, the wrong candidate nearly always had 0 or 1 ok matches where the
  right one had 2 to 4.

With no cheats at all the run almost never gets through the menus to a match
with the played rules (timed matches with items appear, or no match at all),
and with the wrong counter factor it ends up with a few matches and "suspect"
signs (frozen fighter, long damage-free gaps). Nothing separated counter
factors 1 and 2 when both ran the same menus cleanly (two of ten files); those
stay ambiguous and are listed for a human.

## archive.py

```
python3 archive.py SRC_KREC_OR_DIR... --out OUT --rom ROM.z64 --rmg /path/to/RMG
                   [--cfs 1,2 | --candidates 2,1,2:settei,2:none,1:settei,1:none] [--first-ok]
                   [--good-dir DIR] [--accept SESSION=CANDIDATE] [--expect stock:4,items:off]
                   [--convert convert.py] [--convert-cmd TEMPLATE] [--export-cmd TEMPLATE]
                   [--timeout SECONDS] [--force]
```

Per source krec it runs, for each candidate (a counter factor and a cheats
mode: `2` is counter factor 2 with the file's cheats, `2:settei` forces the
"0_設定" cheat, `2:none` has no cheats; they are tried in the order given, and
`--first-ok` stops at the first whose check is ok):

1. `python3 convert.py SRC --cf N --cheats MODE --out OUT/sessions/<name>/<label>/convert`
   (label `cf2`, `cf2-settei`, `cf1-none`, ...), which must write
   `<name>.krec` (and `<name>.krec.json`) there.
2. `RMG --export-krec KREC --export-rom ROM --export-rmgr-output
   OUT/sessions/<name>/<label>/rmgr/<name>.rmgr`, which must write `<name>-1.rmgr`,
   `-2`, ... next to that path. All paths are made absolute first: the exporter
   resolves a relative output path against its own install directory. An
   export that finishes cleanly and writes nothing means the recorder saw no
   VS match (status `no_matches`).
3. `check.py` on the exported files (`<label>/check.json`), with the krec's
   length and human count from the converter's manifest.

Both commands are templates (`--convert-cmd`: `{python} {convert} {src} {cf}
{cheats} {out_dir}`; `--export-cmd`: `{rmg} {krec} {rom} {out_rmgr}`), so they can be
changed when the real converter or exporter differs. Logs go in `cfN/logs/`.

The session result, in `sessions/<name>/report.json` and `report.md`, and
summarized in `index.json` and `REPORT.md`:

| Status | Meaning |
| --- | --- |
| `in_sync` | Exactly one candidate looks in sync, or several at the same counter factor (the cheats do not matter; the first in preference order is chosen). |
| `both_ok` | Different counter factors both look in sync (the check cannot tell them apart); the report asks for the first match at each to be compared. |
| `neither_ok` | None does; the candidate with the most frames in ok matches is named as a guess and the flagged matches and frames are listed. |
| `no_matches` | The exports ran but the recorder saw no VS match (training or another mode, or only menus, or nobody pressing anything). |
| `single_ok_partial` | One looks in sync but the other failed to run. |
| `failed` | Nothing could be scored (convert or export failed). |

Anything but a clean `in_sync` (and an `in_sync` choice with flagged matches)
is listed under "To spot-check" with the counter factor, match and frame.

`--good-dir DIR` copies the `.rmgr` files of every session that is `in_sync`
with nothing flagged, plus `<session>.json` (source hash, counter factor,
cheats mode and timeline, players, converter version, checker verdict, score
and reasons). `--accept SESSION=CANDIDATE` writes a session a person has
reviewed (`accepted_by_review` in its manifest).

Resuming: a finished convert or export step (marked by `.ok`) is skipped on
the next run; failed steps are retried; scoring is always redone. `--force`
redoes everything. Everything is written under `--out`.

## Not tested

`test_archive.py` uses stub converter and exporter scripts that follow the
interfaces above. `archive.py` has run against the real `convert.py` and the
Linux headless exporter on 10 Project64k krecs (see the README), which is
too few to calibrate the checker beyond the numbers above. The checker cannot
tell counter factor 1 from 2 when both replays run the same clean menus.
