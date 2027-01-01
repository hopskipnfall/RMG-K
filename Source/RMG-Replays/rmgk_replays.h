/*
 * C interface of Source/RMG-Replays (Rust), for the .rmgr match replays the
 * Replays window shows under their recordings.
 *
 * Returned strings are JSON, UTF-8, owned by the caller and freed with
 * rmgk_replays_string_free(). NULL means the input couldn't be read (a damaged
 * or unsupported file); no function lets a panic through.
 */
#ifndef RMGK_REPLAYS_H
#define RMGK_REPLAYS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* a .krec's inputs, prepared for finding matches in them */
typedef struct RmgkReplaysKrec RmgkReplaysKrec;

/* A .rmgr file's header, which its first 152 bytes hold:
 * {"fileId", "client", "goodName", "recordedAt"}
 * A file that can't be read gives {"error": "truncated" | "newer" | "older" |
 * "damaged"}, here and from rmgk_replays_summary. */
char* rmgk_replays_header(const uint8_t* data, size_t len);

/* A whole .rmgr file's summary:
 * {"fileId", "client", "goodName", "recordedAt", "stage", "gameType",
 *  "teams", "aborted", "frames", "inputs", "pressed", "replayability", "reasons": [..],
 *  "desync": "notChecked"|"noSigns"|"possible", "desyncFrame": null|frame,
 *  "ports": [4 x {"slot": "human"|"cpu"|"empty", "name", "character",
 *                 "team", "stocks", "damage"}]}
 * "frames" counts the countdown and pause frames too. "stocks" is the number
 * left (0 when out), null when the file doesn't say. */
char* rmgk_replays_summary(const uint8_t* data, size_t len);

/* What it takes to play the match from this file alone:
 * {"replayability", "reasons": [..], "goodName", "recordedAt", "aborted",
 *  "settings": {"stage", "gameType", "timeLimit", "stockSetting",
 *               "handicapMode", "teamAttack", "teams", "damageRatio",
 *               "itemFrequency", "itemToggles": 16 hex digits, "sceneSeed",
 *               "sceneFrameCounter"},
 *  "ports": [4 x {"slot": 0 human, 1 CPU, 2 empty, "name", "character",
 *                 "costume", "team", "teamColor", "handicap", "cpuLevel"}],
 *  "remix": null | {"toggles": [..], "cssMenu": [..], "modeGlobals": [..]},
 *  "session": {"countPerOp", "countPerOpDenomPot", "siDmaDuration",
 *              "expansionPak", "saveType", "saveSource", "randomizeInterrupt"},
 *  "cheats": [{"index", "address", "value"}],
 *  "saveData": [{"kind", "data": hex, in the cartridge's byte order}],
 *  "romPatches": [{"kind", "fixNumber", "hash": hex, "id", "param"}],
 *  "countdown": records before frame 0,
 *  "anchor": the first countdown record with a fighter in the stage,
 *  "records", "tape": per record, 4 ports of 8 hex digits
 *                     (buttons << 16 | stickX << 8 | stickY)}
 * The tape holds the countdown, then each frame followed by its pause frames.
 * {"error": why} for a file that can't be played. */
char* rmgk_replays_playback(const uint8_t* data, size_t len);

/* 1 when every human player's inputs in the .rmgr file `shorter` are those
 * `longer` starts with, over its whole length, and hold enough presses to mean
 * something: then they are of one match. */
int32_t rmgk_replays_begins_with(const uint8_t* longer, size_t longer_len,
                                 const uint8_t* shorter, size_t shorter_len);

/* The input records of a .krec: `records` holds `count` records of `width`
 * bytes (4 per player), one after the other. NULL when the arguments make no
 * sense. */
RmgkReplaysKrec* rmgk_replays_krec_new(const uint8_t* records, size_t count, size_t width);
void rmgk_replays_krec_free(RmgkReplaysKrec* krec);

/* Finds a .rmgr file's match in a recording by the inputs alone; a match in
 * which hardly anything was pressed isn't found.
 * {"summary": {..as above..},
 *  "link": null | {"start", "length"}} */
char* rmgk_replays_locate(const RmgkReplaysKrec* krec, const uint8_t* data, size_t len);

void rmgk_replays_string_free(char* string);

#ifdef __cplusplus
}
#endif

#endif /* RMGK_REPLAYS_H */
