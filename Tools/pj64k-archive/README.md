# Project64k archive tools

Old Smash 64 (Japan) matches were played on Project64k 0.13 over Kaillera and
saved as `.krec` files. `convert.py` turns those into RMG-K `.krec` files, so
RMG-K can play them back and export `.rmgr` replays from them. Every
conversion writes a manifest next to its output, so it can be redone exactly.
Python 3, standard library only.

## Usage

```
python3 convert.py SRC.krec --cf N --out DIR [--names "a,b,c,d"] [--cheats file|none|settei]
python3 convert.py DIR_OR_FILES... --cf N --out DIR
python3 convert.py DIR/*.krec.json --from-manifest --source-dir SRC_DIR --out DIR2
```

- `--cf N` (1-6) is required: the counter factor the match ran on. It is not
  in the file (see "What can't be recovered").
- `--cheats` says which cheats the output carries: `file` (default) the file's
  own transmissions, `none` no cheats at all, `settei` the "0_設定" cheat
  (`SETTEI_CHEAT` in convert.py: the five codes that set the match rules, as
  sent in `68dd11e90102.krec`) on from the first frame, ignoring what the file
  sent. Output names get `-none`/`-settei` after the counter factor, and the
  manifest records `cheats_mode`. `archive.py` tries these as candidates.
- `--names` gives the names for ports 1-4, comma separated. An empty entry
  keeps what the file had (names from drop records, else blank). Names are
  cut to 31 UTF-8 bytes (the header field is 32).
- Output: `DIR/YYMMDDHHMMSS-pj64k-cf<N>-<source name>.krec` (time from the
  header, in local time) and `DIR/<same>.krec.json`.
- It prints one summary line per file and the decoded cheat timeline.
- `--from-manifest` redoes the conversion a manifest describes from the
  source in `--source-dir` (checking its SHA-256) and exits 1 if the output
  differs from the manifest's output hash.
- The output only depends on the source bytes, `--cf`, `--names` and the
  converter version, so converting twice gives the same bytes.

Tests: `python3 -I test_convert.py` in this directory. The tests on real
files run when the four sample krecs are in
`~/rmgr-replays/replays/nue replays/krecs/japanese project 64/` (or
`PJ64K_SAMPLES=<dir>`), and skip otherwise.

## Who played: players.py

`python3 -I players.py [--json] FILE_OR_DIR...` reads a Project64k krec and
reports the clues about who was in it: header local player and count (the file
name's last four hex digits are the same two numbers), nicks from drop records
(the only place names appear: the recorder's own nick sits in the local port's
slot, other players' only if they dropped), chat nicks, counter factors named
in nicks or chat ("鵺[CF2]", "ｃｆ１"), the port the cheat-sync blocks sit in,
the cheat lists, and per-port input activity. `user_port` is the header's
local player. Findings on the 1,034-file set are in the sample-run report;
the short version: the header's local player is the recorder's port (the
recorder's nick is in that slot in all but 2 of 839 files with drop records),
and cheat blocks are **not** a sender-port clue, they always sit in port 1
(the room's first player), whoever recorded.

## Project64k krec format (0.13)

- Header, 0x200 bytes: `"KRC1"`, `u32` time at 0x04, `u16` local player at
  0x08, `u16` player count at 0x0A, game name at 0x0C (128 bytes), app name at
  0x8C (128 bytes), leftover memory after that. No player names.
- Body: `u32` inflated size at 0x200, then a zlib stream at 0x204 holding
  records, each `u8 type, u16 length, payload`:
  - `0x01` inputs: 24 bytes per player per frame. The controller state is
    bytes 12-15, in plugin byte order. Length 0 is a delay frame (a frame
    with no input).
  - `0x03` chat: `nick\0 msg\0`.
  - `0x04` drop: `nick\0 u16 player`. The only place player names appear.
  - `0x05` end.
- Nicks and chat are in the Japanese Windows code page (cp932).
- **Cheats travel in the input stream.** A player block whose byte 1 has bit
  `0x04` set is a cheat-sync block, not controller input. At +4 it holds
  `u32 cheat, u32 code index, u32 address, u32 value`. A block with an address
  is one code of that cheat; no address and value 0 ends a cheat; no address
  and value `0x00FF0000` ends the list. A list with no cheats does not turn the cheats off: Project64k sends one after the real list, and `68dd11e90102.krec` only replays in sync with the cheats left on, so the converter writes no record for it.
  The game sees no buttons on those frames. One block per frame, from the
  sender only (in the samples, always port 1).
- A transmission can be interrupted and restarted: the cheat number and code
  index then start over from 0 (`68dd2ae40303.krec`, frames 473-504, restarted
  at 505).

## RMG-K krec written

400-byte header (`KRC1`; app name at 4 with " (converted)" added and never
reaching byte 131; game name at 132, mapped to its GoodName; `u32` time,
`i32` local player, `i32` players at 260; four 32-byte UTF-8 names at 272),
then records:

| Record | Layout |
| --- | --- |
| `0x18` ROM settings | `u8 0x18, u32 length (=20), "RMGKROM1", u16 SaveType (2 = SRAM), u8 DisableExtraMem (0), u8 TransferPak (0), u32 CountPerOp (= --cf), u32 SiDMADuration (0x900)`. Header byte 131 (`KREC_HEADER_FLAGS_OFFSET`) is set to `KREC_HEADER_FLAG_ROM_SETTINGS` (1). Always the first record. The values besides the counter factor are the ROM database's for `Nintendo All-Star! Dairantou Smash Brothers (J) [!]` (`SaveType=SRAM`; the core's defaults for the rest). |
| `0x12` input | `u16 length, 4 bytes per player` (the Project64k bytes reversed; zero for cheat-sync blocks); length 0 for a delay frame |
| `0x08` chat | `nick\0 msg\0` (UTF-8) |
| `0x14` drop | `nick\0 i32 player` |
| `0x40` cheats | `u8 0x40, u32 length, payload` (type `0x19` in older files, which RMG-K still reads). The payload is what `CoreSerializeNetplayCheats()` writes: `"RMGKCHT1"`, `u32` cheat count, then per cheat `str name, str author (empty), str note (empty), u8 hasOptions (0), u32 option count (0), u32 code count`, then per code `u32 address, i32 value, u8 useOptions (0), i32 optionIndex (0), i32 optionSize (0)` (`str` is `u32 length` + bytes). It sits right after the input record of the transmission's last frame: from the next input record on, exactly that list of cheats is on, replacing the previous list. |

Cheats are named `cheat 0`, `cheat 1`, ... (Project64k sends no names).
Addresses and values are kept as sent: `80xxxxxx` codes write 8 bits and
`81xxxxxx` 16 bits (the core casts the value, see `execute_cheat()` in
mupen64plus-core's `cheat.c`). An empty list is written only if cheats are
on at that point (the first transmission of most files is an empty list
before anything is on).

How the cheat decoder reads a transmission: blocks come in order; a block
whose (cheat, index) does not go forward restarts the transmission and what
came before is dropped as "interrupted". A transmission that ends without the
end-of-list block is "incomplete" and dropped. A transmission whose cheat
numbers or code indexes skip (as in `68dd2ae40303.krec`, frames 11-38, where
codes are missing) is still applied from the codes that did arrive, grouped
by cheat number, and its manifest entry lists the `anomalies`. Those are the
ones to look at if a match from that file desyncs.

## Manifest

`<output>.krec.json`: source name, size and SHA-256; output name, size and
SHA-256; converter version; `cf`; the `--names` given (`name_overrides`), the
final `names` and where each came from (`name_sources`); players, local
player, frame count, time; the ROM settings written; and the cheat timeline
(port the cheats were read from, per transmission its status, first and last
frame, whether it was written and at which input record, the cheats and their
codes, anomalies).

## What can't be recovered

- **The counter factor.** Project64k doesn't record it. With the wrong one,
  menu timing is off by about 5 frames and the match desyncs. Convert at each
  candidate (1 and 2) and check the result by playing or exporting it.
- **Most player names.** Names appear only in drop records, so a player who
  never dropped has none. Use `--names` for those.
- **The save data.** A krec has no save record, so playback uses the
  viewer's save file; with the cheats on, unlocks are forced anyway.
- **Cheat names and notes.** Only addresses and values are sent.
