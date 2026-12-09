# Desync checker and batch workflow

Tools for archiving Project64k matches as `.rmgr` replays and telling whether
the replay stayed in sync with what was played. Python 3 standard library
only.

| File | What it is |
| --- | --- |
| `rmgr.py` | Small `.rmgr` reader (format versions 5 and 6; header, core events, smash64 events; unknown events and trailing fields are skipped using the file's own `EventPayloads`). |
| `check.py` | Scores one or more `.rmgr` files as a session: `ok`, `suspect` or `desync` per match and per session, with reasons and frames. |
| `archive.py` | Batch workflow: convert each krec at counter factor 1 and 2, export, score, pick the counter factor, write reports. Resumable. |
| `players.py` | Who played in a Project64k krec (see the README). |
| `test_check.py`, `test_archive.py`, `test_players.py`, `testutil.py` | Tests (`python3 -I test_check.py`, `python3 -I test_archive.py`, `python3 -I test_players.py`). |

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
| Huge match | weak | above 30000 frames | at most 19003 | 52335, 94074 |
| Odd stock count | weak | 21 or more stocks | 4 | 99 (menus drifted), 2 of 2 |
| CPU player seated (not with `--humans 1`: a one-player krec is played against CPUs) | weak | any | none | 2 of 2 |
| Aborted match | weak | not the last match, not reset within 30 s | none | 1 of 2 |
| Stock match ended with several sides alive (vanilla ROM only) | weak | any | none | none |
| Setting outlier against the session's majority | weak | sessions of 4+ matches, majority 60%+ | none | n/a |
| Unprovoked / ordinary-state stock losses (`unprovoked_deaths`) | weak | 2+ consecutive losses with no hit in the 185 frames before the last alive frame; or 40%+ of 3+ losses (min 2); or any single loss with no hit for 350+ frames; or 50%+ of 3+ losses from ordinary jump/fall states with no hit in the previous 50 frames | 0 flagged in all 31 vanilla + 10 teams live matches (max hit-free death gap 264) | 3 of 3 labelled desyncs (`6848437a0204-2`, `-3`, `68f9ec9e0103-2`) |
| Distance shift (`distance_shift`) | weak | matches >= 3000 frames; after/before median nearest-fighter distance >= 1.7x (900+ frames each side) and post-split median >= 2400 | 0 flagged in live matches (labelled good: 1.09x; live post-split medians <= 2393) | 3 of 3 labelled desyncs (1.85x/2465, 2.57x/2752, 2.77x/3520) |
| Matches cover under 25% of the krec (`--session-frames`), or more than 100% | weak / desync | 0.25 | 31% to 53% in the sample run's plausible sessions | 5% to 11% (the wrong counter factor ended the run of matches early) |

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
