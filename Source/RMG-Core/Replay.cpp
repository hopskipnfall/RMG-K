/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Replay.hpp"
#include "ReplayMemory.hpp"
#include "rmgk_gekko.hpp"
#include "Settings.hpp"
#include "Callback.hpp"
#include "File.hpp"
#include "Library.hpp"
#include "RomSettings.hpp"
#include "Cheats.hpp"
#include "NetplaySave.hpp"
#include "Version.hpp"
#include "m64p/Api.hpp"
#ifdef RMGK_HAVE_P2P_TRANSPORT
#include "kailleraclient.h"
#endif

#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
#pragma pack(push, 1)

// Container version 6, the first stable version - see docs/RMGR_SPEC.md
// section 3.1 for the field-by-field layout. Versions before 6 were
// prototypes only and are not readable as this layout.
struct FileHeader
{
    char     magic[4];        // 0x00 "RMGR"
    uint8_t  version;         // 0x04 container version, 6
    // 0x05 version of gameFamily's extension spec (kSmash64FamilyVersion
    // below); 0 when gameFamily is empty. See docs/RMGR_SPEC.md section 3.2.
    uint16_t familyVersion;
    uint8_t  reserved;        // 0x07 zero
    // 0x08 which game-family extension event set (below) applies - a
    // coarser identity than goodName. Empty (all zero) if the loaded ROM
    // isn't recognized: the file is then a core-only recording. See
    // docs/RMGR_SPEC.md sections 2.1/3.2.
    char     gameFamily[16];
    // 0x18 exact ROM build identity (mupen64plus-core's ROM database string).
    // Several goodNames can share one gameFamily and its familyVersion.
    char     goodName[64];
    // 0x58 name and version of the program that wrote the file, e.g.
    // "RMG-K v0.9.16" - NUL-padded, not necessarily NUL-terminated.
    char     clientName[32];
    uint64_t recordedAtEpochMillis; // 0x78 milliseconds since the Unix epoch (UTC)
    // 0x80 byte length of the event stream after decompression - lets a
    // reader preallocate its output buffer instead of growing it dynamically.
    uint32_t uncompressedLength;
    // 0x84 byte length of the deflate-compressed block immediately following
    // this header, i.e. starting at file offset 136. Always correct on disk:
    // the whole match is buffered in memory and compressed once, at match
    // end (see s_EventBuffer below), so there is no "0 until finalized,
    // patched via seek" convention to speak of - and, as an accepted
    // trade-off, a crash or force-quit mid-match produces no file at all
    // rather than a truncated one.
    uint32_t compressedLength;
};
static_assert(sizeof(FileHeader) == 136, "FileHeader must be 136 bytes");
static_assert(offsetof(FileHeader, familyVersion) == 0x05, "FileHeader::familyVersion must be at 0x05");
static_assert(offsetof(FileHeader, gameFamily) == 0x08, "FileHeader::gameFamily must be at 0x08");
static_assert(offsetof(FileHeader, goodName) == 0x18, "FileHeader::goodName must be at 0x18");
static_assert(offsetof(FileHeader, clientName) == 0x58, "FileHeader::clientName must be at 0x58");
static_assert(offsetof(FileHeader, recordedAtEpochMillis) == 0x78, "FileHeader::recordedAtEpochMillis must be at 0x78");
static_assert(offsetof(FileHeader, uncompressedLength) == 0x80, "FileHeader::uncompressedLength must be at 0x80");
static_assert(offsetof(FileHeader, compressedLength) == 0x84, "FileHeader::compressedLength must be at 0x84");

enum class EventCode : uint8_t
{
    EventPayloads = 0x01,
    // Core (always present, any recognized-or-not N64 ROM):
    MatchStart = 0x02,
    InputFrame = 0x03,
    MatchEnd        = 0x05,
    SessionSettings = 0x0A,
    CheatCode       = 0x0B,
    SaveData        = 0x0E,
    // smash64 game-family extension (present only when gameFamily ==
    // "smash64" - see IsSmash64() below):
    StateFrame        = 0x04,
    ItemUpdate        = 0x06,
    StageHazardUpdate = 0x07,
    MatchSettings     = 0x08,
    MatchResult       = 0x09,
    RngSeed           = 0x0C,
    PauseFrame        = 0x0D,
    RemixSettings     = 0x0F,
};

// Core event, code 0x02. Written exactly once, immediately after
// EventPayloads. Player display names are sourced from netplay room
// metadata (RMG-K's own slot-indexed name table), never from any in-game
// name tag - for an offline match, or a port with no assigned name, the
// corresponding playerNames entry is all zero bytes. Game-family-specific
// match settings (stage, character, stock count, damage ratio, items,
// teams, handicap, CPU difficulty, ...) are NOT part of this event - see
// MatchSettingsEvent below.
struct MatchStartEvent
{
    char    playerNames[4][32]; // NUL-padded; not necessarily NUL-terminated if it fills the field. UTF-8.
    uint8_t slotType[4];        // 0 human, 1 CPU, 2 empty - per port 0-3
};
static_assert(sizeof(MatchStartEvent) == 132, "MatchStartEvent must be 132 bytes");

// Core event, code 0x03. Input-side data, captured before the game
// processes that frame's inputs. One event per seated port per frame. Uses
// the game's already-processed button/stick values, the one input
// representation available uniformly for both human and CPU-controlled
// ports.
struct InputFrameEvent
{
    int32_t  frame;
    uint8_t  port;
    uint16_t buttons;
    int8_t   stickX;
    int8_t   stickY;
};
static_assert(sizeof(InputFrameEvent) == 9, "InputFrameEvent must be 9 bytes");

// Core event, code 0x05. Written exactly once, as the last event in the
// stream. Final per-port results (e.g. smash64's stocks-remaining
// placements) aren't a universal concept across N64 titles and are NOT part
// of this event - see MatchResultEvent below.
struct MatchEndEvent
{
    int32_t finalFrame; // last frame value seen in any InputFrame event this match
    uint8_t endReason;  // 0 aborted (match-was-reset or process/emulation stopped mid-match), 1 normal end
};
static_assert(sizeof(MatchEndEvent) == 5, "MatchEndEvent must be 5 bytes");

// Core event, code 0x0A. Written exactly once, immediately after MatchStart:
// the emulator settings in effect for the session that recorded the match,
// which change the emulated timing/hardware and so are needed to reproduce
// it. Every value is the one the running core resolved (not RMG-K's own
// settings), see ReadSessionSettings(). docs/RMGR_SPEC.md section 4.4.
struct SessionSettingsEvent
{
    uint32_t countPerOp;          // effective CountPerOp (cycles per instruction)
    uint32_t countPerOpDenomPot;  // effective CountPerOpDenomPot (0-31)
    int32_t  siDmaDuration;       // effective SI DMA duration
    uint8_t  expansionPak;        // 1 = 4MB expansion pak installed, 0 = disabled
    uint8_t  saveType;            // m64p_rom_save_type: 0 EEPROM 4K, 1 EEPROM 16K, 2 SRAM, 3 FlashRAM, 4 Controller Pak, 5 none
    uint8_t  randomizeInterrupt;  // 1 = the core randomized interrupt timing
    uint8_t  saveSource;          // 0 = own save files, 1 = blank, 2 = session-supplied save, 3 = emulator state
};
static_assert(sizeof(SessionSettingsEvent) == 16, "SessionSettingsEvent must be 16 bytes");
static_assert(offsetof(SessionSettingsEvent, countPerOp) == 0x00, "SessionSettingsEvent::countPerOp must be at 0x00");
static_assert(offsetof(SessionSettingsEvent, countPerOpDenomPot) == 0x04, "SessionSettingsEvent::countPerOpDenomPot must be at 0x04");
static_assert(offsetof(SessionSettingsEvent, siDmaDuration) == 0x08, "SessionSettingsEvent::siDmaDuration must be at 0x08");
static_assert(offsetof(SessionSettingsEvent, expansionPak) == 0x0C, "SessionSettingsEvent::expansionPak must be at 0x0C");
static_assert(offsetof(SessionSettingsEvent, saveType) == 0x0D, "SessionSettingsEvent::saveType must be at 0x0D");
static_assert(offsetof(SessionSettingsEvent, randomizeInterrupt) == 0x0E, "SessionSettingsEvent::randomizeInterrupt must be at 0x0E");
static_assert(offsetof(SessionSettingsEvent, saveSource) == 0x0F, "SessionSettingsEvent::saveSource must be at 0x0F");

// Core event, code 0x0B. One GameShark code of the cheats in effect, from
// `frame` on. docs/RMGR_SPEC.md section 4.5.
struct CheatCodeEvent
{
    int32_t  frame;      // first frame the code is in effect from; 0 = already applied when the match started
    uint16_t cheatIndex; // groups the codes of one cheat; kCheatIndexNone = "no cheats from this frame on"
    uint32_t address;    // as handed to the core (the code type is in the top byte)
    uint32_t value;      // cheat options already combined in
};
static_assert(sizeof(CheatCodeEvent) == 14, "CheatCodeEvent must be 14 bytes");
static_assert(offsetof(CheatCodeEvent, frame) == 0x00, "CheatCodeEvent::frame must be at 0x00");
static_assert(offsetof(CheatCodeEvent, cheatIndex) == 0x04, "CheatCodeEvent::cheatIndex must be at 0x04");
static_assert(offsetof(CheatCodeEvent, address) == 0x06, "CheatCodeEvent::address must be at 0x06");
static_assert(offsetof(CheatCodeEvent, value) == 0x0A, "CheatCodeEvent::value must be at 0x0A");

constexpr uint16_t kCheatIndexNone = 0xFFFF;

constexpr size_t kSaveDataChunkSize = 256;

// Core event, code 0x0E. One 256-byte chunk of one save memory kind in effect
// from `frame` on. docs/RMGR_SPEC.md section 4.6.
struct SaveDataEvent
{
    int32_t  frame;                  // 0x00 first frame these contents apply from; 0 at match start
    uint8_t  kind;                   // 0x04 0 EEPROM, 1 SRAM, 2 FlashRAM, 3-6 Controller Pak 1-4
    uint8_t  reserved[3];            // 0x05 always zero
    uint32_t totalSize;              // 0x08 total byte size of this kind's contents
    uint32_t offset;                 // 0x0C chunk offset in bytes, multiple of 256
    uint8_t  data[kSaveDataChunkSize]; // 0x10 chunk bytes; bytes past totalSize are zero
};
static_assert(sizeof(SaveDataEvent) == 272, "SaveDataEvent must be 272 bytes");
static_assert(offsetof(SaveDataEvent, frame) == 0x00, "SaveDataEvent::frame must be at 0x00");
static_assert(offsetof(SaveDataEvent, kind) == 0x04, "SaveDataEvent::kind must be at 0x04");
static_assert(offsetof(SaveDataEvent, reserved) == 0x05, "SaveDataEvent::reserved must be at 0x05");
static_assert(offsetof(SaveDataEvent, totalSize) == 0x08, "SaveDataEvent::totalSize must be at 0x08");
static_assert(offsetof(SaveDataEvent, offset) == 0x0C, "SaveDataEvent::offset must be at 0x0C");
static_assert(offsetof(SaveDataEvent, data) == 0x10, "SaveDataEvent::data must be at 0x10");

// smash64 extension event, code 0x08. Written exactly once, after
// MatchStart (and the SessionSettings/CheatCode events that follow it) - the game-family-specific counterpart split out of what
// used to be one combined GameStart event. Everything here is
// Smash-specific and static for the whole match.
struct MatchSettingsEvent
{
    uint8_t stageId;
    uint8_t gameType;          // 1 time, 2 stock, 3 both (Remix always forces stock)
    uint8_t stockCountSetting; // 0-based (i.e. 2 means "3 stocks")
    uint8_t timeLimitMinutes;  // 100 = infinite
    uint8_t damageRatio;       // 50 = 50%, 200 = 200%
    uint8_t itemFrequency;     // 0 none, 1 very low, 2 low, 3 medium, 4 high, 5 very high
    uint8_t teamsEnabled;      // 0 off, 1 on
    uint8_t handicapMode;      // 0 off, 1 on, 2 auto
    uint8_t characterId[4];    // per port 0-3
    uint8_t costumeId[4];
    uint8_t teamColor[4];      // 0 red, 1 blue, 2 yellow, 3 green, 4 CPU grey
    uint8_t portTeam[4];       // team ID in a team battle, port index in free-for-all
    uint8_t portHandicap[4];   // meaningful only when handicapMode != 0
    uint8_t portCpuLevel[4];   // meaningless for a human port
    // See docs/RMGR_SPEC.md section 5.1 for what every value below means
    // (enum lookup tables); this struct only documents shape, not
    // semantics, to avoid keeping two copies of the same table.
    int32_t rngSeed; // sSYUtilsRandomSeed at match start - see ReplayMemory::MatchInfo::rngSeed
    // Gameplay Settings (31, Remix Toggles.asm)
    uint8_t hitstun;
    uint8_t hitlag;
    uint8_t di;
    uint8_t japaneseSounds;
    uint8_t japaneseStunSleep;
    uint8_t momentumSlide;
    uint8_t shieldStun;
    uint8_t zCancel;
    uint8_t punishFailedZCancel;
    uint8_t improvedAI;
    uint8_t tripping;
    uint8_t rage;
    uint8_t footstoolJumping;
    uint8_t airDodging;
    uint8_t jabLocking;
    uint8_t edgeCJumping;
    uint8_t perfectShielding;
    uint8_t parrying;
    uint8_t spotDodging;
    uint8_t fastFallAerials;
    uint8_t ledgeTrumping;
    uint8_t wallTeching;
    uint8_t chargeSmashes;
    uint8_t itemContainers;
    uint8_t gameSpeed;
    uint8_t specialZoom;
    uint8_t blastzoneWarp;
    uint8_t singleButtonMode;
    uint8_t allItemsRDropAerial;
    uint8_t moveStaling;
    uint8_t stopwatchItem;
    // Stage Settings (8, Remix Toggles.asm)
    uint8_t stageSelectLayout;
    uint8_t hazardMode;
    uint8_t whispyMode;
    uint8_t saffronPokemonRate;
    uint8_t pokemonAnnouncer;
    uint8_t dragonKingHUD;
    uint8_t cameraMode;
    uint8_t yoshiIslandCloudAnims;
    // Added in smash64 familyVersion 2.
    uint8_t teamAttack;        // 0 off, 1 on; only applies when teamsEnabled
    // Added in smash64 familyVersion 3. sSYUtilsRandomSeed on the frame the
    // current screen switched to the VS battle scene, before stage setup
    // draws from it. This (not rngSeed) is what a replayer must load.
    // Stored whenever a screen switch was observed; sceneSeedValid is 1 when
    // the self-check verified rngSeed is reachable from it. See docs/RMGR_SPEC.md 5.1.
    int32_t sceneSeed;
    uint8_t sceneSeedValid;    // 1 captured at the screen switch and verified, 0 unverified or no switch seen
    // Number of RNG draws between sceneSeed and rngSeed (rngSeed ==
    // sceneSeed stepped this many times through the LCG): the stage-setup and
    // fighter-spawn draws, plus any since. Exact count up to kSceneSeedMaxDraws
    // (65535); 0 when sceneSeedValid is 0.
    uint16_t sceneSeedDraws;
    // sSYUtilsRandomSeed on the last frame callback BEFORE the switch (the
    // last callback on the previous screen). Equal to sceneSeed whenever no
    // draw fell between the two callbacks; kept as a cross-check.
    int32_t sceneSeedPrev;
    // Added in smash64 familyVersion 5. Smash Remix Global.frame_counter
    // (0x8003CB30) read at the exact 0x16 screen-switch callback together with
    // sceneSeed. Zero when no switch was observed or on non-Remix builds.
    uint32_t sceneFrameCounter;
    // Added in smash64 familyVersion 5. Per-item enabled bitmask: low 32 bits
    // are *MATCH_INFO_PTR + 0x0C (SCBattleState.item_toggles) on all smash64
    // builds; high 32 bits are Smash Remix Item.EXTENDED_ENABLED_BITMASK
    // (0x8044571C), 0 on non-Remix builds.
    uint64_t itemToggles;
};
static_assert(sizeof(MatchSettingsEvent) == 99, "MatchSettingsEvent must be 99 bytes");
static_assert(offsetof(MatchSettingsEvent, rngSeed) == 0x20, "MatchSettingsEvent::rngSeed must be at 0x20");
static_assert(offsetof(MatchSettingsEvent, teamAttack) == 0x4B, "MatchSettingsEvent::teamAttack must be at 0x4B");
static_assert(offsetof(MatchSettingsEvent, sceneSeed) == 0x4C, "MatchSettingsEvent::sceneSeed must be at 0x4C");
static_assert(offsetof(MatchSettingsEvent, sceneSeedValid) == 0x50, "MatchSettingsEvent::sceneSeedValid must be at 0x50");
static_assert(offsetof(MatchSettingsEvent, sceneSeedDraws) == 0x51, "MatchSettingsEvent::sceneSeedDraws must be at 0x51");
static_assert(offsetof(MatchSettingsEvent, sceneSeedPrev) == 0x53, "MatchSettingsEvent::sceneSeedPrev must be at 0x53");
static_assert(offsetof(MatchSettingsEvent, sceneFrameCounter) == 0x57, "MatchSettingsEvent::sceneFrameCounter must be at 0x57");
static_assert(offsetof(MatchSettingsEvent, itemToggles) == 0x5B, "MatchSettingsEvent::itemToggles must be at 0x5B");

constexpr size_t kRemixSettingsChunkElements = 64;

// smash64 extension event, code 0x0F (added in familyVersion 5). Chunked
// Smash Remix live Toggles.asm values (kind 0), CSS Panel Menu per-port
// overrides (kind 1), and scalar mode/match globals (kind 2), written once
// immediately after MatchSettings on Remix builds. Always declared in
// EventPayloads for smash64 files; non-Remix builds write zero events.
// docs/RMGR_SPEC.md section 5.8.
struct RemixSettingsEvent
{
    uint8_t  kind;                               // 0x00: 0 = Toggles.asm, 1 = VS CSS debug menu, 2 = scalar mode globals
    uint8_t  captureSource;                      // 0x01: 0 = 0x16 screen switch, 1 = file-open fallback (no switch seen)
    uint8_t  reserved[2];                        // 0x02: always zero
    uint32_t totalCount;                         // 0x04: total u32 elements in this kind
    uint32_t offset;                             // 0x08: first element index in this chunk (multiple of 64)
    uint32_t data[kRemixSettingsChunkElements];  // 0x0C: chunk values; elements past totalCount are zero
};
static_assert(sizeof(RemixSettingsEvent) == 268, "RemixSettingsEvent must be 268 bytes");
static_assert(offsetof(RemixSettingsEvent, kind) == 0x00, "RemixSettingsEvent::kind must be at 0x00");
static_assert(offsetof(RemixSettingsEvent, captureSource) == 0x01, "RemixSettingsEvent::captureSource must be at 0x01");
static_assert(offsetof(RemixSettingsEvent, reserved) == 0x02, "RemixSettingsEvent::reserved must be at 0x02");
static_assert(offsetof(RemixSettingsEvent, totalCount) == 0x04, "RemixSettingsEvent::totalCount must be at 0x04");
static_assert(offsetof(RemixSettingsEvent, offset) == 0x08, "RemixSettingsEvent::offset must be at 0x08");
static_assert(offsetof(RemixSettingsEvent, data) == 0x0C, "RemixSettingsEvent::data must be at 0x0C");

// smash64 extension event, code 0x04. State-side data, captured after that
// frame's physics/collision resolution - the resulting state. One event per
// seated port per frame, always immediately following that port's
// InputFrame in the stream.
struct StateFrameEvent
{
    int32_t  frame; // same frame counter as the paired InputFrame
    uint8_t  port;
    uint8_t  characterId;
    uint16_t actionStateId;
    float    positionX;
    float    positionY;
    int32_t  facingDirection; // 1 right, -1 left
    float    velocityX;
    float    velocityY;
    uint32_t damagePercent;
    int8_t   stocksRemaining; // 0-based; negative once eliminated
    // jumpsMax (per-character, from FTAttributes) minus jumps_used
    // (playerStruct+0x148, a u8 that resets to 0 on landing). 0 through
    // most of a grounded match is normal; Remix can also force this to 0
    // without that many real jump inputs (e.g. certain up-specials).
    uint8_t  jumpsRemaining;
    uint8_t  groundedState; // 0 grounded, 1 airborne
    uint8_t  hurtboxState;  // motion-script GMHitStatus: 0 off, 1 normal, 2 invincible, 3 intangible
    uint16_t hitstunCounter;
    uint32_t actionFrameCounter;
    // Native engine combo tracking, not mod-added. Belongs to the victim
    // (this port), not the attacker: hits taken in the current unbroken
    // chain. 0 = no active chain, 1 = a single hit, 2+ = an actual combo.
    // Both zero the instant the chain breaks.
    uint32_t comboHitCount;
    uint32_t comboDamage;
    // scaleX/scaleY: the fighter's render scale (root joint DObj scale);
    // characterSpecific: Samus/DK charge level or Kirby's copied fighter
    // (see ReplayMemory.cpp's PS_PASSIVE_VAR). docs/RMGR_SPEC.md section 5.2.
    float    scaleX;
    float    scaleY;
    int32_t  characterSpecific;
    // Shield health, the timed hit status (GMHitStatus -
    // respawn invincibility etc., separate from hurtboxState's motion-script
    // one), and temporary knockback armor (Yoshi's double jump).
    int32_t  shieldHealth;
    uint8_t  specialHitStatus;
    float    knockbackResist;
};
static_assert(sizeof(StateFrameEvent) == 71, "StateFrameEvent must be 71 bytes");

// smash64 extension event, code 0x06. Zero or more per frame - one per live
// Item or Weapon GObj (ReplayMemory::ItemObject) currently not held by a
// fighter, following that frame's InputFrame/StateFrame pairs. "Weapon" is
// a free-flying character special-move projectile (boomerang, fireball,
// ...); "Item" covers thrown/spawned items and hazard objects, including
// some fighter-held things like Link's pulled bomb.
struct ItemUpdateEvent
{
    int32_t  frame;         // same numbering as InputFrame/StateFrame
    uint32_t objectAddress; // the object's own RDRAM address - not a semantic spawn ID, see ReplayMemory::ItemObject
    uint8_t  linkId;        // 4 = Item, 5 = Weapon - which enum `kind` below means (docs/RMGR_SPEC.md section 8.6)
    int32_t  kind;          // ITKind (linkId == 4) or WPKind (linkId == 5)
    float    positionX;
    float    positionY;
    float    positionZ;
    // The object's render scale (DObj scale x/y) - docs/RMGR_SPEC.md
    // section 5.3.
    float    scaleX;
    float    scaleY;
};
static_assert(sizeof(ItemUpdateEvent) == 33, "ItemUpdateEvent must be 33 bytes");

// smash64 extension event, code 0x07. Zero or one per frame, following that
// frame's ItemUpdate events - written only when at least one tracked hazard
// is currently active, same sparse convention as ItemUpdate. Currently
// tracks exactly one hazard: Whispy Woods' wind on Dream Land.
struct StageHazardUpdateEvent
{
    int32_t frame;
    uint8_t hazardFlags; // bit 0 = Whispy Woods currently blowing (Dream Land only);
                          // bit 1 = blowing direction (0 = left, 1 = right) -
                          // only meaningful when bit 0 is set, and only ever
                          // written alongside it (see below)
};
static_assert(sizeof(StageHazardUpdateEvent) == 5, "StageHazardUpdateEvent must be 5 bytes");

// smash64 extension event, code 0x0C (added in familyVersion 3). The
// game's RNG seed (sSYUtilsRandomSeed) as of that frame's state read, written
// only on frames where it differs from the previous frame's value, plus
// always on the match's first recorded frame (first countdown frame in
// familyVersion 4, or frame 0 if recording began after the countdown).
// Paused frames neither emit RngSeed nor reset the comparison baseline.
// docs/RMGR_SPEC.md section 5.6.
struct RngSeedEvent
{
    int32_t frame;
    int32_t seed;
};
static_assert(sizeof(RngSeedEvent) == 8, "RngSeedEvent must be 8 bytes");

// smash64 extension event, code 0x0D (added in familyVersion 4). Raw device
// controller inputs (gSYControllerDevices[port]) during paused frames
// (game_status 2 and 3), keeping InputFrame.frame strictly on match time.
// Written for all 4 ports (0-3) per paused frame, plus pausingPort
// (sIFCommonBattlePausePlayer). docs/RMGR_SPEC.md section 5.7.
struct PauseFrameEvent
{
    int32_t  frame;       // last ongoing frame (>= 0) before the pause began
    uint32_t pauseIndex;  // 0-based frame counter within this pause
    uint8_t  port;        // 0-3 (written for all 4 ports)
    uint16_t buttons;     // raw device button_hold (gSYControllerDevices[port])
    int8_t   stickX;      // raw device stick_range.x
    int8_t   stickY;      // raw device stick_range.y
    uint8_t  pausingPort; // port 0-3 that initiated this pause (sIFCommonBattlePausePlayer)
};
static_assert(sizeof(PauseFrameEvent) == 14, "PauseFrameEvent must be 14 bytes");
static_assert(offsetof(PauseFrameEvent, frame) == 0x00, "PauseFrameEvent::frame must be at 0x00");
static_assert(offsetof(PauseFrameEvent, pauseIndex) == 0x04, "PauseFrameEvent::pauseIndex must be at 0x04");
static_assert(offsetof(PauseFrameEvent, port) == 0x08, "PauseFrameEvent::port must be at 0x08");
static_assert(offsetof(PauseFrameEvent, buttons) == 0x09, "PauseFrameEvent::buttons must be at 0x09");
static_assert(offsetof(PauseFrameEvent, stickX) == 0x0B, "PauseFrameEvent::stickX must be at 0x0B");
static_assert(offsetof(PauseFrameEvent, stickY) == 0x0C, "PauseFrameEvent::stickY must be at 0x0C");
static_assert(offsetof(PauseFrameEvent, pausingPort) == 0x0D, "PauseFrameEvent::pausingPort must be at 0x0D");

constexpr uint8_t kHazardFlagWhispyBlowing      = 0x01;
constexpr uint8_t kHazardFlagWhispyBlowingRight = 0x02;

// smash64 extension event, code 0x09. Written exactly once, immediately
// after the core MatchEnd event - the game-family-specific counterpart
// split out of what used to be one combined GameEnd event, since "stocks
// remaining" is a Smash concept, not a universal one.
struct MatchResultEvent
{
    int8_t placements[4]; // final stocks remaining per port (0-based; -1 if eliminated or never seated)
};
static_assert(sizeof(MatchResultEvent) == 4, "MatchResultEvent must be 4 bytes");

#pragma pack(pop)

enum class State
{
    Idle,               // feature disabled for this emulation session
    WaitingForMatch,    // enabled, no match currently being recorded, watching for one to start
    Recording,          // buffering Input/StateFrame events every frame for the in-progress match
    WaitingForNextMatch // current match was discarded (e.g. rollback checkpoint miss); wait until it ends
};

State                s_State = State::Idle;
int32_t              s_FrameNumber = 0;      // count of ongoing (game_status == 1) frames recorded so far
int32_t              s_CountdownCount = 0;   // count of countdown (game_status == 0) frames recorded before GO
bool                 s_CountdownEnded = false;
// Byte offsets inside s_EventBuffer of the leading `int32_t frame` field of
// every buffered countdown event. Written with placeholder 0..N-1 during
// game_status == 0 while s_EventBuffer remains strictly append-only; patched
// to -N..-1 only when the match is dispatched to CompressAndWriteFile() so
// rollback across GO never double-renumbers or mutates live buffer bytes.
std::vector<size_t>  s_CountdownFrameOffsets;
bool                 s_HasRecordedAnyFrame = false; // true after first countdown or ongoing frame
int32_t              s_LastRngSeed = 0;      // last RngSeed event's value; valid once s_HasRecordedAnyFrame
uint32_t             s_PauseIndex = 0;       // 0-based frame counter within the active pause (game_status 2 -> 3)
// Previous frame's ReplayMemory::IsSaltyRunbackActive() reading, while
// s_State == Recording - see StepFrame()'s own doc comment on why this is
// edge-detected (0->1 transition) rather than a level check, and why it's
// re-baselined to the current value every time a new recording starts
// rather than reset to false.
bool                 s_PrevSaltyRunbackActive = false;
// Set once a non-countdown frame (game_status != 0) has been observed while in
// State::WaitingForNextMatch, so a subsequent transition back to status 0
// (e.g. a Salty Runback that skipped status 5) is recognized as a new match
// without prematurely reopening mid-countdown if a checkpoint miss happened
// during status 0.
bool                 s_InvalidatedSawNonCountdown = false;
// Everything for the in-progress match accumulates here instead of being
// streamed to disk incrementally - see docs/RMGR_SPEC.md section 2 for the
// buffered/compressed-once rationale and its accepted crash-safety
// trade-off. Cleared in OpenNewFile(); written out (compressed, once) in
// FinalizeFile() / DispatchPendingFinalized().
std::vector<uint8_t> s_EventBuffer;
bool                 s_HasPendingRecording = false; // true between a successful OpenNewFile() and the matching FinalizeFile()
std::filesystem::path s_PendingOutputPath;
// Whether the loaded ROM's game family is recognized for THIS pending
// recording - gates every smash64 extension event (StateFrame/ItemUpdate/
// StageHazardUpdate/MatchSettings/MatchResult/RngSeed/PauseFrame); the core
// events (MatchStart/InputFrame/MatchEnd) are written unconditionally. Cached
// at OpenNewFile() time rather than re-checked every frame, since the loaded
// ROM can't change mid-session.
bool                 s_FamilyRecognized = false;
FileHeader           s_PendingHeader{};

// Snapshot of Smash Remix RemixSettings (0x0F) kinds 0/1/2 captured at the
// 0x16 VS battle screen switch alongside sceneSeed and sceneFrameCounter,
// before VS battle init hooks (such as StockMode.set_initial_stock_count_)
// can mutate fields like previous_stock_count_table. Held via shared_ptr so
// ReplayCheckpoint copies are O(1) with no per-frame vector copies.
struct PendingRemixSettings
{
    std::vector<uint32_t>                                          toggles;
    std::array<uint32_t, ReplayMemory::kRemixCssPanelElementCount> cssPanel{};
    std::array<uint32_t, ReplayMemory::kRemixModeGlobalCount>      modeGlobals{};
};

// Rollback checkpointing (driven by rmgk_gekko during GekkoNet rollback netplay).
// Both s_EventBuffer and s_CountdownFrameOffsets are strictly append-only during
// a match (countdown frame numbers are patched only when a finalized match is
// dispatched for compression), so rolling back to any saved GekkoNet frame only
// requires restoring scalar state and truncating both vectors back to the
// checkpoint's sizes. Matches finalized speculatively are held in
// s_PendingFinalized until GekkoNet confirms their frame, so a rollback across
// match end can seamlessly restore the open match buffer.
struct ReplayCheckpoint
{
    int      gekkoFrame = -1;
    State    state = State::Idle;
    int32_t  frameNumber = 0;
    int32_t  countdownCount = 0;
    bool     countdownEnded = false;
    size_t   countdownFrameOffsetsSize = 0;
    bool     hasRecordedAnyFrame = false;
    int32_t  lastRngSeed = 0;
    uint32_t pauseIndex = 0;
    bool     prevSaltyRunbackActive = false;
    bool     invalidatedSawNonCountdown = false;
    size_t   eventBufferSize = 0;
    bool     hasPendingRecording = false;
    int      openedGekkoFrame = -1;
    bool     familyRecognized = false;
    int      overrideMatchNumber = 0;
    int      prevScreen = -1;
    bool     hasPendingSceneSeed = false;
    int32_t  pendingSceneSeed = 0;
    int32_t  pendingSceneSeedPrev = 0;
    uint32_t pendingSceneFrameCounter = 0;
    std::shared_ptr<const PendingRemixSettings> pendingRemixSettings;
    int32_t  prevCallbackSeed = 0;
};

struct PendingFinalizedMatch
{
    int                   gekkoFrame = -1;
    int                   openedGekkoFrame = -1;
    std::vector<uint8_t>  eventBuffer;
    std::vector<size_t>   countdownFrameOffsets;
    int32_t               countdownCount = 0;
    FileHeader            header{};
    std::filesystem::path outputPath;
    bool                  familyRecognized = false;
};

int                                s_OpenedGekkoFrame = -1;
std::vector<ReplayCheckpoint>      s_Checkpoints;
std::vector<PendingFinalizedMatch> s_PendingFinalized;

// Guards all of the above (and, transitively, everything the helpers below
// touch). OnFrame() / OnRollback*() run on the emulation thread while
// OnEmulationStop() is called from the UI thread (via CoreStopEmulation() and,
// for paths that don't reach that, MainWindow::on_Emulation_Finished), so
// without this a quit-mid-match can have both threads touching shared state at
// once. Locked at the top of every public entry point (OnEmulationStart,
// OnEmulationStop, OnFrame, OnRollbackFrame, OnRollbackLoad,
// OnRollbackConfirmed, OnRollbackSessionReset, and the Set*Override setters);
// every static helper here is only ever reached through one of those.
std::mutex s_Mutex;

// Per-launch override for OnEmulationStart(), set via Replay::SetEnabledOverride().
// Consumed (cleared) the next time OnEmulationStart() runs - see that
// function and SetEnabledOverride's own doc comment in Replay.hpp.
bool s_HasOverride = false;
bool s_OverrideValue = false;

// Per-session output path override, set via Replay::SetOutputPathOverride().
// Applies to every OpenNewFile() call for the rest of this session; cleared
// at OnEmulationStop() - see that function and SetOutputPathOverride's own
// doc comment in Replay.hpp.
bool        s_HasOutputPathOverride = false;
std::string s_OutputPathOverride;
// Which numbered match this session is on for the override path (see
// OpenNewFile()) - reset to 0 whenever a new override is set.
int s_OverrideMatchNumber = 0;

// Per-session playerNames override, set via Replay::SetPlayerNamesOverride().
// Applies to every OpenNewFile() call for the rest of this session; cleared
// at OnEmulationStop() - see that function and SetPlayerNamesOverride's own
// doc comment in Replay.hpp.
bool                       s_HasPlayerNamesOverride = false;
std::array<std::string, 4> s_PlayerNamesOverride;

// The cheats in effect, set via Replay::SetAppliedCheatsOverride() by a
// headless export, whose cheats go straight to its own core and never reach
// RMG-Core's cheat list. Cleared at OnEmulationStop().
bool                              s_HasAppliedCheatsOverride = false;
std::vector<CoreAppliedCheatCode> s_AppliedCheatsOverride;

// Per-session recordedAtEpochMillis override, set via
// Replay::SetRecordedAtBaseOverride(). Applies to every OpenNewFile() call
// for the rest of this session; cleared at OnEmulationStop() - see that
// function and SetRecordedAtBaseOverride's own doc comment in Replay.hpp.
// Still stored as whole seconds - that's all the .krec format this is
// derived from actually has (see OpenNewFile(), which converts to
// milliseconds when combining it with the frame-derived offset).
bool                          s_HasRecordedAtBaseOverride = false;
uint64_t                      s_RecordedAtBaseEpochSeconds = 0;
Replay::FrameIndexProvider    s_RecordedAtFrameIndexProvider = nullptr;

// Set by MarkLoadedFromState() when this emulation session loaded an external
// emulator state that replaced cartridge save memory (rollback late join or
// spectate keyframe; regular mupen64plus disk savestates do not carry
// EEPROM/SRAM/FlashRAM contents). Cleared on OnEmulationStart() and
// OnEmulationStop().
bool                          s_LoadedFromEmulatorState = false;

// Supported smash64 builds, keyed by mupen64plus-core's ROM database GoodName
// (Source/3rdParty/mupen64plus-core/data/mupen64plus.ini, resolved by MD5
// first and CRC fallback in rom.c). Never invent custom goodName strings:
// FileHeader::goodName always stores CoreRomSettings::GoodName verbatim (see
// docs/RMGR_SPEC.md section 3.1).
//
// Recording extension events against an unrecognized ROM would pointer-chase
// addresses that mean nothing there, so this list is intentionally restricted
// to the exact builds whose memory layouts are mapped in ReplayMemory.cpp.
constexpr const char* kSmashRemixGoodName = "SmashRemix2.0.1";
constexpr const char* kVanillaUSGoodName  = "Super Smash Bros. (U) [!]";
constexpr const char* kVanillaJPGoodName  = "Nintendo All-Star! Dairantou Smash Brothers (J) [!]";
constexpr const char* kTE16USGoodName     = "19XX TE 1.6";
constexpr const char* kTE16JPGoodName     = "19XXTEJ 1.1";
constexpr const char* kSmash64Family      = "smash64";

// FileHeader::familyVersion for smash64 files: the version of the smash64
// extension event definitions (docs/RMGR_SPEC.md section 5). Bump on any
// change to those definitions, including a new trailing field - see
// docs/RMGR_SPEC.md sections 3.2 and 6. A writer bugfix that changes no
// event definition doesn't bump it; clientName identifies those files.
constexpr uint16_t kSmash64FamilyVersion = 5;

// FileHeader::clientName prefix; CoreGetVersion() is appended.
constexpr const char* kClientNamePrefix = "RMG-K ";

// The ROM variant for the current session, resolved once in OnEmulationStart().
ReplayMemory::RomVariant s_RomVariant = ReplayMemory::RomVariant::Unknown;

// Scene seed tracking (MatchSettingsEvent::sceneSeed). s_PrevScreen is the
// current-screen byte seen on the previous frame callback, or -1 before the
// first one. When it changes from anything else to the VS battle screen,
// sSYUtilsRandomSeed is read and held as the pending scene seed for the
// match that is about to start. Stage setup hasn't run at that point, so the
// value is independent of how the player got there. It is consumed (cleared)
// when a file opens and whenever the match ends or the screen leaves VS, so a
// match that begins without a fresh switch gets "unknown": recording enabled
// mid-session, or Smash Remix's Salty Runback, which rewrites the screen
// byte from 0x16 to 0x16 and so never shows a change.
int      s_PrevScreen = -1;
bool     s_HasPendingSceneSeed = false;
int32_t  s_PendingSceneSeed = 0;
int32_t  s_PendingSceneSeedPrev = 0;    // seed at the last callback before the switch
uint32_t s_PendingSceneFrameCounter = 0; // Remix Global.frame_counter at the 0x16 switch (0 on non-Remix)
std::shared_ptr<const PendingRemixSettings> s_PendingRemixSettings; // RemixSettings snapshot at the 0x16 switch
int32_t  s_PrevCallbackSeed = 0;        // seed read on the previous callback

// SSB64's RNG step (sySetRandomSeed/syUtilsRandom: seed = seed * 214013 + 2531011, mod 2^32).
// Smash Remix draws ~970 times per fighter during battle load (~3900 for 4 players),
// so accept up to 65535 draws (exact u16 range, no saturation needed).
constexpr uint32_t kSceneSeedMaxDraws = 65535;
int StepsToReachSeed(int32_t from, int32_t to)
{
    // O(32) PCG LCG distance: since a = 214013 == 1 (mod 4) and c = 2531011 is
    // odd, the LCG has full period 2^32 and reaches `to` in a unique step count.
    uint32_t cur = static_cast<uint32_t>(from);
    const uint32_t target = static_cast<uint32_t>(to);
    uint32_t a = 214013u;
    uint32_t c = 2531011u;
    uint32_t mask = 1u;
    uint32_t dist = 0u;
    while (cur != target)
    {
        if ((cur ^ target) & mask)
        {
            cur = cur * a + c;
            dist |= mask;
        }
        c = (a + 1u) * c;
        a *= a;
        mask <<= 1;
    }
    return (dist <= kSceneSeedMaxDraws) ? static_cast<int>(dist) : -1;
}

// Whether `goodName` is one of the recognized smash64-family builds, and
// which. Returns Unknown for any unrecognized ROM (core-only recording).
//
// NOTE: this only decides whether the smash64 EXTENSION layer gets written.
// The recording *trigger* itself (OnFrame()'s state machine below) still
// depends entirely on ReplayMemory::IsInVsMatchScreen()/ReadMatchInfo(),
// which are themselves Smash-specific memory reads - there is currently no
// game-agnostic "a match is happening, here are this port's inputs" source
// wired into this recorder (RMG-K's PIF-level controller sync, used
// elsewhere for Kaillera netplay, would be the natural one). In practice
// this means core-only recording for an unrecognized game isn't reachable
// yet even though the wire format (docs/RMGR_SPEC.md section 2.1) already
// supports it - a real gap to close in a follow-up, not something this pass
// claims to have finished.
ReplayMemory::RomVariant DetermineRomVariant(const std::string& goodName)
{
    if (goodName == kSmashRemixGoodName)
    {
        return ReplayMemory::RomVariant::Remix;
    }
    if (goodName == kVanillaUSGoodName)
    {
        return ReplayMemory::RomVariant::VanillaUS;
    }
    if (goodName == kVanillaJPGoodName)
    {
        return ReplayMemory::RomVariant::VanillaJP;
    }
    if (goodName == kTE16USGoodName)
    {
        return ReplayMemory::RomVariant::TE16;
    }
    if (goodName == kTE16JPGoodName)
    {
        return ReplayMemory::RomVariant::TE16JP;
    }
    return ReplayMemory::RomVariant::Unknown;
}

// Length of the valid UTF-8 character starting at s[i], or 0 if the bytes
// there aren't well-formed UTF-8 (overlong, surrogate and out-of-range
// encodings count as malformed).
size_t ValidUtf8CharLength(const std::string& s, size_t i)
{
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    size_t length = 0;
    if (lead < 0x80)
    {
        return 1;
    }
    else if (lead >= 0xC2 && lead <= 0xDF)
    {
        length = 2;
    }
    else if (lead >= 0xE0 && lead <= 0xEF)
    {
        length = 3;
    }
    else if (lead >= 0xF0 && lead <= 0xF4)
    {
        length = 4;
    }
    else
    {
        return 0;
    }

    if (i + length > s.size())
    {
        return 0;
    }
    for (size_t j = 1; j < length; j++)
    {
        if ((static_cast<unsigned char>(s[i + j]) & 0xC0) != 0x80)
        {
            return 0;
        }
    }
    if (length >= 3)
    {
        const unsigned char second = static_cast<unsigned char>(s[i + 1]);
        if ((lead == 0xE0 && second < 0xA0) || (lead == 0xED && second > 0x9F) ||
            (lead == 0xF0 && second < 0x90) || (lead == 0xF4 && second > 0x8F))
        {
            return 0;
        }
    }
    return length;
}

// Copies `s` into `dest` (size `destSize`) as UTF-8, NUL-padding as needed -
// `dest` is assumed zero-initialized already. Every byte that isn't part of
// a well-formed UTF-8 character is written as '_', and a value that doesn't
// fit is cut at a character boundary, never in the middle of a character, so
// the field always holds valid UTF-8 (docs/RMGR_SPEC.md section 7).
void WriteFixedString(char* dest, size_t destSize, const std::string& s)
{
    size_t written = 0;
    for (size_t i = 0; i < s.size();)
    {
        const size_t length = ValidUtf8CharLength(s, i);
        const size_t outLength = length == 0 ? 1 : length;
        if (written + outLength > destSize)
        {
            break;
        }
        if (length == 0)
        {
            dest[written] = '_';
            i++;
        }
        else
        {
            std::memcpy(dest + written, s.data() + i, length);
            i += length;
        }
        written += outLength;
    }
}

// Appends raw bytes to the in-memory buffer for the match currently being
// recorded - nothing touches disk until FinalizeFile() compresses and
// writes the whole thing out at once. The one primitive WriteEvent() and
// WriteEventPayloadsEvent() below both build on.
void AppendBytes(const void* data, size_t size)
{
    const size_t offset = s_EventBuffer.size();
    s_EventBuffer.resize(offset + size);
    std::memcpy(s_EventBuffer.data() + offset, data, size);
}

template <typename T>
void AppendValue(const T& value)
{
    AppendBytes(&value, sizeof(value));
}

// Appends one event (code byte + payload) to the buffer. Returns the byte
// offset of the event's payload inside s_EventBuffer (used to patch
// placeholder countdown frame numbers in place once N is known at GO).
template <typename T>
size_t WriteEvent(EventCode code, const T& payload)
{
    AppendValue(static_cast<uint8_t>(code));
    const size_t payloadOffset = s_EventBuffer.size();
    AppendValue(payload);
    return payloadOffset;
}

// The Event Payloads event (0x01) is always first: it declares the exact
// payload size of every other event code THIS file uses, so a parser
// reading an unfamiliar/old-version file can skip unknown or resized events
// instead of breaking. Declares only the 6 core codes for a core-only
// (unrecognized game) recording; declares all 13 for a smash64 recording
// (including PauseFrame even when no pauses occur) - see docs/RMGR_SPEC.md
// section 5.0.
void WriteEventPayloadsEvent(bool familyRecognized)
{
    struct EventSize
    {
        EventCode code;
        uint16_t  size;
    };
    static constexpr EventSize kCoreSizes[] = {
        {EventCode::MatchStart, static_cast<uint16_t>(sizeof(MatchStartEvent))},
        {EventCode::InputFrame, static_cast<uint16_t>(sizeof(InputFrameEvent))},
        {EventCode::MatchEnd,   static_cast<uint16_t>(sizeof(MatchEndEvent))},
        // Always declared, even when no cheats or save data are written: a
        // file that declares CheatCode/SaveData tells a reader the writer
        // supports those events, while absence means the file predates them.
        {EventCode::SessionSettings, static_cast<uint16_t>(sizeof(SessionSettingsEvent))},
        {EventCode::CheatCode,       static_cast<uint16_t>(sizeof(CheatCodeEvent))},
        {EventCode::SaveData,        static_cast<uint16_t>(sizeof(SaveDataEvent))},
    };
    static constexpr EventSize kSmash64Sizes[] = {
        {EventCode::StateFrame,        static_cast<uint16_t>(sizeof(StateFrameEvent))},
        {EventCode::ItemUpdate,        static_cast<uint16_t>(sizeof(ItemUpdateEvent))},
        {EventCode::StageHazardUpdate, static_cast<uint16_t>(sizeof(StageHazardUpdateEvent))},
        {EventCode::MatchSettings,     static_cast<uint16_t>(sizeof(MatchSettingsEvent))},
        {EventCode::MatchResult,       static_cast<uint16_t>(sizeof(MatchResultEvent))},
        {EventCode::RngSeed,           static_cast<uint16_t>(sizeof(RngSeedEvent))},
        // Always declared in every familyVersion 4+ smash64 file even when
        // zero pauses occurred, so a reader can distinguish "no pauses"
        // from "unknown (v3 or earlier)".
        {EventCode::PauseFrame,        static_cast<uint16_t>(sizeof(PauseFrameEvent))},
        // Always declared in every familyVersion 5+ smash64 file; Remix builds
        // write kinds 0/1/2 immediately after MatchSettings, non-Remix builds
        // write zero RemixSettings events.
        {EventCode::RemixSettings,     static_cast<uint16_t>(sizeof(RemixSettingsEvent))},
    };
    constexpr size_t kCoreCount    = sizeof(kCoreSizes) / sizeof(kCoreSizes[0]);
    constexpr size_t kSmash64Count = sizeof(kSmash64Sizes) / sizeof(kSmash64Sizes[0]);

    const uint8_t count = static_cast<uint8_t>(kCoreCount + (familyRecognized ? kSmash64Count : 0));
    AppendValue(static_cast<uint8_t>(EventCode::EventPayloads));
    AppendValue(count);

    auto appendEntries = [](const EventSize* entries, size_t entryCount)
    {
        for (size_t i = 0; i < entryCount; i++)
        {
            AppendValue(static_cast<uint8_t>(entries[i].code));
            AppendValue(entries[i].size);
        }
    };

    appendEntries(kCoreSizes, kCoreCount);
    if (familyRecognized)
    {
        appendEntries(kSmash64Sizes, kSmash64Count);
    }
}

// zlib deflate, max compression level - see docs/RMGR_SPEC.md section 3.4.
// Compression only ever runs once per match, at FinalizeFile() time, not
// per-frame, so the cost of the highest level is a non-issue. Returns an
// empty vector on failure (extremely unlikely - compressBound() already
// sizes the destination generously); the caller must check for that and
// skip writing a file rather than write a bogus one.
std::vector<uint8_t> DeflateCompress(const std::vector<uint8_t>& input)
{
    uLongf boundLen = compressBound(static_cast<uLong>(input.size()));
    std::vector<uint8_t> output(boundLen);
    uLongf actualLen = boundLen;

    const Bytef* sourcePtr = input.empty() ? nullptr : reinterpret_cast<const Bytef*>(input.data());
    int result = compress2(output.data(), &actualLen, sourcePtr,
        static_cast<uLong>(input.size()), Z_BEST_COMPRESSION);
    if (result != Z_OK)
    {
        return {};
    }

    output.resize(actualLen);
    return output;
}

// Reads the settings the running core resolved for this session, the same
// way mupen64plus-core's main.c does when it starts emulating (count_per_op,
// disable_extra_mem, si_dma_duration there): the core config value, falling
// back to the ROM's own settings. Read from the core (M64CMD_ROM_GET_SETTINGS
// via `romSettings`, and its config section), not from RMG-K's own settings,
// so synced netplay sessions - where apply_kaillera_deterministic_settings()
// has already forced the config values - and per-game settings are all
// accounted for. See docs/RMGR_SPEC.md section 4.4.
SessionSettingsEvent ReadSessionSettings(const CoreRomSettings& romSettings)
{
    SessionSettingsEvent settings{};

    // Core config values are unsigned in the core: only 0 falls back to the ROM.
    uint32_t countPerOp = static_cast<uint32_t>(CoreSettingsGetIntValue(SettingsID::Core_CountPerOp));
    if (countPerOp == 0)
    {
        countPerOp = static_cast<uint32_t>(romSettings.CountPerOp);
    }
    settings.countPerOp = countPerOp;

    settings.countPerOpDenomPot = std::min<uint32_t>(
        static_cast<uint32_t>(CoreSettingsGetIntValue(SettingsID::Core_CountPerOpDenomPot)), 31);

    int32_t siDmaDuration = static_cast<int32_t>(CoreSettingsGetIntValue(SettingsID::Core_SiDmaDuration));
    if (siDmaDuration < 0)
    {
        siDmaDuration = romSettings.SiDMADuration;
    }
    settings.siDmaDuration = siDmaDuration;

    // The ROM's own "disable" wins over the config, never the other way round.
    const bool disableExtraMem = romSettings.DisableExtraMem || CoreSettingsGetBoolValue(SettingsID::Core_DisableExtraMem);
    settings.expansionPak = disableExtraMem ? 0 : 1;

    settings.saveType = static_cast<uint8_t>(romSettings.SaveType);
    settings.randomizeInterrupt = CoreSettingsGetBoolValue(SettingsID::Core_RandomizeInterrupt) ? 1 : 0;
    if (settings.saveType == 5)
    {
        // docs/RMGR_SPEC.md section 4.4: write 1 when the ROM has no save.
        settings.saveSource = 1;
    }
    else if (s_LoadedFromEmulatorState)
    {
        settings.saveSource = 3;
    }
    else
    {
        const int coreSaveSource = CoreGetRunningSaveSource();
        if (coreSaveSource >= 0)
        {
            settings.saveSource = static_cast<uint8_t>(coreSaveSource);
        }
        else
        {
            settings.saveSource = CoreSettingsGetBoolValue(SettingsID::Core_DisableSaveFileLoading) ? 1 : 0;
        }
    }
    return settings;
}

std::string SanitizeForFilename(const std::string& input)
{
    std::string result = input.substr(0, 24);
    for (char& c : result)
    {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
        {
            c = '_';
        }
    }
    return result;
}

// Resolves the effective player names for this match: the per-session
// override (see SetPlayerNamesOverride) if one was set, otherwise the
// netplay room's own recording_player_names global. Used for BOTH the
// filename suffix (BuildFileName below) and MatchStart.playerNames, so the
// two can never disagree about whose names these are - previously
// BuildFileName read recording_player_names directly and ignored the
// override entirely, so headless .krec export produced files with correct
// in-header names but no player-name suffix on disk.
std::array<std::string, 4> ResolvePlayerNames(void)
{
    if (s_HasPlayerNamesOverride)
    {
        return s_PlayerNamesOverride;
    }

    std::array<std::string, 4> names{};
#ifdef RMGK_HAVE_P2P_TRANSPORT
    for (int i = 0; i < 4; i++)
    {
        names[i] = recording_player_names[i];
    }
#endif
    return names;
}

// Loosely mirrors n02_client.cpp's "<date>-Player1-Player2.krec" convention
// - player-name suffix and 24-char cap the same, but YYYYMMDD-HHMMSS
// (4-digit year, dashed) rather than krec's compact YYMMDDHHMMSS, for a
// name that reads as a timestamp at a glance. `now` is passed in (rather
// than this function calling time(nullptr) itself) so the caller can derive
// it from the exact same instant it writes into the file's own
// recordedAtEpochMillis header field - the filename and the header should
// never disagree about when the recording started, even though the
// filename itself is only second-resolution.
std::string BuildFileName(time_t now, const std::array<std::string, 4>& playerNames)
{
    tm localNow{};
#ifdef _WIN32
    localtime_s(&localNow, &now);
#else
    localtime_r(&now, &localNow);
#endif
    char datePart[16];
    strftime(datePart, sizeof(datePart), "%Y%m%d-%H%M%S", &localNow);

    std::string filename = datePart;

    for (const std::string& name : playerNames)
    {
        if (!name.empty())
        {
            filename += "-";
            filename += SanitizeForFilename(name);
        }
    }

    filename += ".rmgr";
    return filename;
}

// Writes one chunked RemixSettings (0x0F) group for `kind`, 64 u32 elements
// per chunk in ascending offset order (or one all-zero chunk if count == 0).
void WriteRemixSettingsKind(uint8_t kind, uint8_t captureSource, const uint32_t* values, size_t count)
{
    if (count == 0)
    {
        RemixSettingsEvent emptyEvent{};
        emptyEvent.kind          = kind;
        emptyEvent.captureSource = captureSource;
        emptyEvent.totalCount    = 0;
        emptyEvent.offset        = 0;
        WriteEvent(EventCode::RemixSettings, emptyEvent);
        return;
    }

    const uint32_t totalCount = static_cast<uint32_t>(count);
    for (size_t offset = 0; offset < count; offset += kRemixSettingsChunkElements)
    {
        RemixSettingsEvent chunkEvent{};
        chunkEvent.kind          = kind;
        chunkEvent.captureSource = captureSource;
        chunkEvent.totalCount    = totalCount;
        chunkEvent.offset        = static_cast<uint32_t>(offset);
        const size_t chunkLen = std::min<size_t>(kRemixSettingsChunkElements, count - offset);
        std::memcpy(chunkEvent.data, values + offset, chunkLen * sizeof(uint32_t));
        WriteEvent(EventCode::RemixSettings, chunkEvent);
    }
}

// Resets per-match state and buffers the header/MatchStart(/MatchSettings)
// events in memory - nothing touches disk here. Returns true if recording
// should proceed (the caller transitions to State::Recording); false if the
// caller should stay in WaitingForMatch and retry next frame (e.g. the
// output directory couldn't be created).
bool OpenNewFile(const ReplayMemory::MatchInfo& matchInfo, int rollbackGekkoFrame = -1)
{
    s_FrameNumber = 0;
    s_CountdownCount = 0;
    s_CountdownEnded = false;
    s_CountdownFrameOffsets.clear();
    s_HasRecordedAnyFrame = false;
    s_LastRngSeed = 0;
    s_PauseIndex = 0;
    s_InvalidatedSawNonCountdown = false;
    s_EventBuffer.clear();
    // A rough head start on capacity so the first ~1000 frames' worth of
    // events (well past a typical short stock) don't force repeated
    // reallocate+copy growth; the buffer still grows geometrically beyond
    // this for a longer match, same as any std::vector.
    s_EventBuffer.reserve(256 * 1024);
    s_HasPendingRecording = false;

    // Default: live recording, stamped with wall-clock "now" - read from
    // system_clock (not time(nullptr)) for millisecond precision. Headless
    // .krec export overrides this (see SetRecordedAtBaseOverride's doc
    // comment) so the file reflects the match's *original* recording time
    // rather than when the headless replay (which can run at up to 2000%
    // speed) happened to reach it.
    std::chrono::system_clock::time_point nowTimePoint;
    if (s_HasRecordedAtBaseOverride)
    {
        const int elapsedFrames = s_RecordedAtFrameIndexProvider != nullptr ? s_RecordedAtFrameIndexProvider() : 0;
        // Milliseconds, not truncated whole seconds, so multiple matches
        // recorded from the same .krec land at distinguishable,
        // frame-accurate (~16.67ms) offsets from krecBaseEpochSeconds
        // instead of all bucketing into whichever whole second they
        // happened to start in.
        const int64_t elapsedMillis = static_cast<int64_t>(std::llround(elapsedFrames * 1000.0 / 60.0));
        const int64_t baseMillis = static_cast<int64_t>(s_RecordedAtBaseEpochSeconds) * 1000;
        nowTimePoint = std::chrono::system_clock::time_point(
            std::chrono::milliseconds(baseMillis) + std::chrono::milliseconds(elapsedMillis));
    }
    else
    {
        nowTimePoint = std::chrono::system_clock::now();
    }
    const uint64_t nowEpochMillis = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(nowTimePoint.time_since_epoch()).count());
    // BuildFileName()'s date part is still just local wall-clock seconds -
    // see docs/RMGR_SPEC.md section 3.3.
    const time_t now = static_cast<time_t>(nowEpochMillis / 1000);

    const std::array<std::string, 4> playerNames = ResolvePlayerNames();

    std::filesystem::path path;
    if (s_HasOutputPathOverride)
    {
        // Not consumed here - see SetOutputPathOverride's doc comment. Every
        // match this session gets its own explicitly-numbered file -
        // "<override>-1.ext", "<override>-2.ext", ... - not just
        // "<override>.ext" for the first, so a multi-game .krec's export
        // still reads as "<krec name>-<game number>.rmgr" and plainly
        // corresponds back to its source .krec by name.
        // CoreFindCollisionFreePath() is still a safety net in case this
        // same krec was already exported before (so "-1" is already taken).
        s_OverrideMatchNumber++;
        const std::filesystem::path base(s_OutputPathOverride);
        const std::filesystem::path numberedPath = base.parent_path() /
            (base.stem().string() + "-" + std::to_string(s_OverrideMatchNumber) + base.extension().string());
        path = CoreFindCollisionFreePath(numberedPath);
    }
    else
    {
        // Bare relative path, resolved by CWD - deliberately mirrors krec's
        // own "records" directory convention (Source/n02/n02_client.cpp)
        // exactly, so .rmgr files land next to .krec files at the top level
        // instead of being nested under the per-platform user-data directory.
        path = CoreFindCollisionFreePath(std::filesystem::path("replays") / BuildFileName(now, playerNames));
    }

    std::error_code createDirErrorCode;
    std::filesystem::create_directories(path.parent_path(), createDirErrorCode);
    if (createDirErrorCode)
    {
        if (s_HasOutputPathOverride)
        {
            s_OverrideMatchNumber--; // undo - see the increment above, this attempt never happened
        }
        CoreAddCallbackMessage(CoreDebugMessageType::Warning,
            "Replay: failed to create directory for " + path.string() + " - not recording");
        return false;
    }

    // Test-open (and immediately close) the actual destination now, before
    // buffering a single event - a match's worth of data can be several MB,
    // and the buffered/compressed-once design (see FinalizeFile()) only
    // writes it out once the match ends, so a write failure discovered only
    // then would silently lose the whole recording instead of never having
    // started it. This intentionally leaves a truncated (0-byte) file at
    // `path` if the match never finishes - a much smaller regression than
    // losing a full match, and FinalizeFile() overwrites it with the real
    // content (also truncating) on success.
    {
        std::ofstream testOpen(path, std::ios::binary | std::ios::trunc);
        if (!testOpen.is_open())
        {
            if (s_HasOutputPathOverride)
            {
                s_OverrideMatchNumber--; // undo - see the increment above, this attempt never happened
            }
            CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                "Replay: failed to open " + path.string() + " for recording");
            return false;
        }
    }
    s_PendingOutputPath = path;

    // Reaching here already implies replay recording is enabled (see
    // OnEmulationStart(), which resolved s_RomVariant once for the session -
    // the loaded ROM can't change mid-session).
    CoreRomSettings romSettings;
    CoreGetCurrentRomSettings(romSettings);
    s_FamilyRecognized = s_RomVariant != ReplayMemory::RomVariant::Unknown;
    const std::string gameFamily = s_FamilyRecognized ? kSmash64Family : "";

    s_PendingHeader = FileHeader{};
    std::memcpy(s_PendingHeader.magic, "RMGR", 4);
    s_PendingHeader.version = 6;
    s_PendingHeader.familyVersion = s_FamilyRecognized ? kSmash64FamilyVersion : 0;
    WriteFixedString(s_PendingHeader.gameFamily, sizeof(s_PendingHeader.gameFamily), gameFamily);
    WriteFixedString(s_PendingHeader.goodName, sizeof(s_PendingHeader.goodName), romSettings.GoodName);
    WriteFixedString(s_PendingHeader.clientName, sizeof(s_PendingHeader.clientName),
        std::string(kClientNamePrefix) + CoreGetVersion());
    s_PendingHeader.recordedAtEpochMillis = nowEpochMillis;
    // uncompressedLength/compressedLength are filled in by FinalizeFile()
    // once the whole match's events are known.

    WriteEventPayloadsEvent(s_FamilyRecognized);

    MatchStartEvent startEvent{};
    for (int port = 0; port < 4; port++)
    {
        ReplayMemory::PortMatchInfo portInfo = ReplayMemory::ReadPortMatchInfo(matchInfo.matchInfoPtr, port);
        startEvent.slotType[port] = portInfo.slotType;
    }

    for (int port = 0; port < 4; port++)
    {
        WriteFixedString(startEvent.playerNames[port], sizeof(startEvent.playerNames[port]), playerNames[port]);
    }

    WriteEvent(EventCode::MatchStart, startEvent);

    // Everything needed to reproduce the match beyond its inputs, written
    // once, right after MatchStart and before any per-frame event - the
    // emulator settings, then the cheats in effect (only the list at the
    // time the match starts is recorded; see docs/RMGR_SPEC.md section 4.5).
    WriteEvent(EventCode::SessionSettings, ReadSessionSettings(romSettings));

    std::vector<CoreAppliedCheatCode> cheatCodes;
    if (s_HasAppliedCheatsOverride)
    {
        cheatCodes = s_AppliedCheatsOverride;
    }
    else
    {
        CoreGetAppliedCheatCodes(cheatCodes);
    }
    for (const CoreAppliedCheatCode& cheatCode : cheatCodes)
    {
        CheatCodeEvent cheatEvent{};
        cheatEvent.frame      = 0;
        cheatEvent.cheatIndex = static_cast<uint16_t>(std::min<uint32_t>(cheatCode.CheatIndex, kCheatIndexNone - 1));
        cheatEvent.address    = cheatCode.Address;
        cheatEvent.value      = cheatCode.Value;
        WriteEvent(EventCode::CheatCode, cheatEvent);
    }

    // Snapshot the cartridge save memories (EEPROM, SRAM, FlashRAM) as the
    // running core holds them when the match opens, split into 256-byte chunks
    // in cartridge byte order (docs/RMGR_SPEC.md section 4.6). Always emit
    // blank/0xFF saves too; if a kind has totalSize == 0, emit exactly one
    // event with offset 0 and all-zero data.
    //
    // mupen64plus-core stores SRAM and FlashRAM in host 32-bit word order
    // (accessed via `^ S8`, i.e. `^ 3` on little-endian hosts; see sram.c and
    // flashram.c), while EEPROM is already in cartridge byte order (eeprom.c).
    CoreNetplaySaveData runningSaveData;
    uint32_t runningSaveGeneration = 0;
    if (CoreGetRunningSaveData(runningSaveData, runningSaveGeneration))
    {
        for (int kind = 0; kind < CoreSaveDataKindCount; kind++)
        {
            const std::vector<uint8_t>& bytes = runningSaveData.Kinds[kind];
            if (bytes.empty())
            {
                SaveDataEvent emptyEvent{};
                emptyEvent.frame     = 0;
                emptyEvent.kind      = static_cast<uint8_t>(kind);
                emptyEvent.totalSize = 0;
                emptyEvent.offset    = 0;
                WriteEvent(EventCode::SaveData, emptyEvent);
                continue;
            }
            const bool unswizzle32 = (kind == static_cast<int>(CoreSaveDataKind::Sram) ||
                                      kind == static_cast<int>(CoreSaveDataKind::FlashRam));
            const uint32_t totalSize = static_cast<uint32_t>(bytes.size());
            for (size_t offset = 0; offset < bytes.size(); offset += kSaveDataChunkSize)
            {
                SaveDataEvent saveEvent{};
                saveEvent.frame     = 0;
                saveEvent.kind      = static_cast<uint8_t>(kind);
                saveEvent.totalSize = totalSize;
                saveEvent.offset    = static_cast<uint32_t>(offset);
                const size_t chunkLen = std::min<size_t>(kSaveDataChunkSize, bytes.size() - offset);
                if (unswizzle32)
                {
                    static_assert(std::endian::native == std::endian::little,
                        "SaveData ^3 unswizzle assumes a little-endian host");
                    for (size_t i = 0; i < chunkLen; i++)
                    {
                        const size_t srcIdx = (offset + i) ^ 3u;
                        saveEvent.data[i] = (srcIdx < bytes.size()) ? bytes[srcIdx] : 0;
                    }
                }
                else
                {
                    std::memcpy(saveEvent.data, bytes.data() + offset, chunkLen);
                }
                WriteEvent(EventCode::SaveData, saveEvent);
            }
        }
    }

    if (s_FamilyRecognized)
    {
        MatchSettingsEvent settingsEvent{};
        settingsEvent.stageId           = matchInfo.stageId;
        settingsEvent.gameType          = matchInfo.gameType;
        settingsEvent.stockCountSetting = matchInfo.stockCountSetting;
        settingsEvent.timeLimitMinutes  = matchInfo.timeLimitMinutes;
        settingsEvent.damageRatio       = matchInfo.damageRatio;
        settingsEvent.itemFrequency     = matchInfo.itemFrequency;
        settingsEvent.itemToggles       =
            static_cast<uint64_t>(matchInfo.itemToggles) |
            (static_cast<uint64_t>(ReplayMemory::ReadExtendedItemToggles()) << 32);
        settingsEvent.teamsEnabled      = matchInfo.teamsEnabled ? 1 : 0;
        settingsEvent.handicapMode      = matchInfo.handicapMode;
        settingsEvent.teamAttack        = matchInfo.teamAttack ? 1 : 0;
        settingsEvent.rngSeed           = matchInfo.rngSeed;
        if (s_HasPendingSceneSeed)
        {
            // Always record the captured screen-switch seed (and Remix
            // Global.frame_counter) so an unverified seed is not discarded;
            // sceneSeedValid indicates whether the self-check confirmed
            // rngSeed is reachable from sceneSeed.
            settingsEvent.sceneSeed         = s_PendingSceneSeed;
            settingsEvent.sceneSeedPrev     = s_PendingSceneSeedPrev;
            settingsEvent.sceneFrameCounter = s_PendingSceneFrameCounter;
            const int draws = StepsToReachSeed(s_PendingSceneSeed, matchInfo.rngSeed);
            if (draws >= 0)
            {
                settingsEvent.sceneSeedValid = 1;
                settingsEvent.sceneSeedDraws = static_cast<uint16_t>(draws);
                if (s_PendingSceneSeedPrev != s_PendingSceneSeed)
                {
                    CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                        "Replay: scene seed differs from the previous callback's seed (a draw fell between them)");
                }
            }
            else
            {
                CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                    "Replay: scene seed does not lead to the match's seed within " +
                    std::to_string(kSceneSeedMaxDraws) + " draws, marking sceneSeedValid=0");
            }
        }
        s_HasPendingSceneSeed = false; // one match per screen switch
        s_PendingSceneFrameCounter = 0;
        std::shared_ptr<const PendingRemixSettings> pendingRemix = std::move(s_PendingRemixSettings);

        ReplayMemory::RemixSettings remixSettings = ReplayMemory::ReadRemixSettings();
        settingsEvent.hitstun               = remixSettings.hitstun;
        settingsEvent.hitlag                = remixSettings.hitlag;
        settingsEvent.di                    = remixSettings.di;
        settingsEvent.japaneseSounds        = remixSettings.japaneseSounds;
        settingsEvent.japaneseStunSleep     = remixSettings.japaneseStunSleep;
        settingsEvent.momentumSlide         = remixSettings.momentumSlide;
        settingsEvent.shieldStun            = remixSettings.shieldStun;
        settingsEvent.zCancel               = remixSettings.zCancel;
        settingsEvent.punishFailedZCancel   = remixSettings.punishFailedZCancel;
        settingsEvent.improvedAI            = remixSettings.improvedAI;
        settingsEvent.tripping              = remixSettings.tripping;
        settingsEvent.rage                  = remixSettings.rage;
        settingsEvent.footstoolJumping      = remixSettings.footstoolJumping;
        settingsEvent.airDodging            = remixSettings.airDodging;
        settingsEvent.jabLocking            = remixSettings.jabLocking;
        settingsEvent.edgeCJumping          = remixSettings.edgeCJumping;
        settingsEvent.perfectShielding      = remixSettings.perfectShielding;
        settingsEvent.parrying              = remixSettings.parrying;
        settingsEvent.spotDodging           = remixSettings.spotDodging;
        settingsEvent.fastFallAerials       = remixSettings.fastFallAerials;
        settingsEvent.ledgeTrumping         = remixSettings.ledgeTrumping;
        settingsEvent.wallTeching           = remixSettings.wallTeching;
        settingsEvent.chargeSmashes         = remixSettings.chargeSmashes;
        settingsEvent.itemContainers        = remixSettings.itemContainers;
        settingsEvent.gameSpeed             = remixSettings.gameSpeed;
        settingsEvent.specialZoom           = remixSettings.specialZoom;
        settingsEvent.blastzoneWarp         = remixSettings.blastzoneWarp;
        settingsEvent.singleButtonMode      = remixSettings.singleButtonMode;
        settingsEvent.allItemsRDropAerial   = remixSettings.allItemsRDropAerial;
        settingsEvent.moveStaling           = remixSettings.moveStaling;
        settingsEvent.stopwatchItem         = remixSettings.stopwatchItem;
        settingsEvent.stageSelectLayout     = remixSettings.stageSelectLayout;
        settingsEvent.hazardMode            = remixSettings.hazardMode;
        settingsEvent.whispyMode            = remixSettings.whispyMode;
        settingsEvent.saffronPokemonRate    = remixSettings.saffronPokemonRate;
        settingsEvent.pokemonAnnouncer      = remixSettings.pokemonAnnouncer;
        settingsEvent.dragonKingHUD         = remixSettings.dragonKingHUD;
        settingsEvent.cameraMode            = remixSettings.cameraMode;
        settingsEvent.yoshiIslandCloudAnims = remixSettings.yoshiIslandCloudAnims;

        for (int port = 0; port < 4; port++)
        {
            ReplayMemory::PortMatchInfo portInfo = ReplayMemory::ReadPortMatchInfo(matchInfo.matchInfoPtr, port);
            settingsEvent.characterId[port] = portInfo.characterId;
            settingsEvent.costumeId[port]   = portInfo.costumeId;
            settingsEvent.teamColor[port]   = portInfo.teamColor;
            settingsEvent.portTeam[port]    = portInfo.team;

            // Read handicap and cpuLevel from SCPlayerData (+0x01/+0x00),
            // which CSS populates before the battle scene loads, so they are
            // valid even when the file opens at game_status == 0 before
            // fighters spawn. Leave unseated ports at 0.
            if (portInfo.seated)
            {
                settingsEvent.portHandicap[port] = portInfo.handicap;
                settingsEvent.portCpuLevel[port] = portInfo.cpuLevel;
            }
        }

        WriteEvent(EventCode::MatchSettings, settingsEvent);

        if (s_RomVariant == ReplayMemory::RomVariant::Remix)
        {
            if (pendingRemix)
            {
                WriteRemixSettingsKind(0, /*captureSource=*/0, pendingRemix->toggles.data(), pendingRemix->toggles.size());
                WriteRemixSettingsKind(1, /*captureSource=*/0, pendingRemix->cssPanel.data(), pendingRemix->cssPanel.size());
                WriteRemixSettingsKind(2, /*captureSource=*/0, pendingRemix->modeGlobals.data(), pendingRemix->modeGlobals.size());
            }
            else
            {
                // No 0x16 screen switch observed (e.g. Salty Runback or mid-match state load):
                // fall back to reading live memory at file open (captureSource = 1).
                const std::vector<uint32_t> toggles = ReplayMemory::ReadRemixTogglesList();
                WriteRemixSettingsKind(0, /*captureSource=*/1, toggles.data(), toggles.size());

                const std::array<uint32_t, ReplayMemory::kRemixCssPanelElementCount> cssPanel =
                    ReplayMemory::ReadRemixCssPanelSettings();
                WriteRemixSettingsKind(1, /*captureSource=*/1, cssPanel.data(), cssPanel.size());

                const std::array<uint32_t, ReplayMemory::kRemixModeGlobalCount> modeGlobals =
                    ReplayMemory::ReadRemixModeGlobals();
                WriteRemixSettingsKind(2, /*captureSource=*/1, modeGlobals.data(), modeGlobals.size());
            }
        }
    }

    s_HasPendingRecording = true;
    s_OpenedGekkoFrame = rollbackGekkoFrame;
    CoreAddCallbackMessage(CoreDebugMessageType::Info,
        "Replay: recording match, will write to " + s_PendingOutputPath.string() + " once it ends");
    return true;
}

// Tracks in-flight CompressAndWriteFile() worker threads so headless export
// and process shutdown can wait for every file to finish flushing via
// Replay::FlushPendingWrites(). Separate from s_Mutex so FlushPendingWrites()
// never contends with frame recording or callbacks.
std::mutex              s_WriteTrackMutex;
std::condition_variable s_WriteTrackCv;
int                     s_ActiveWriteCount = 0;

struct ActiveWriteGuard
{
    ~ActiveWriteGuard(void)
    {
        std::lock_guard<std::mutex> lock(s_WriteTrackMutex);
        s_ActiveWriteCount--;
        if (s_ActiveWriteCount == 0)
        {
            s_WriteTrackCv.notify_all();
        }
    }
};

// Compresses `eventBuffer` and writes `header` + the compressed blob to
// `outputPath` - the actual disk I/O for a finished match. Deliberately a
// free function taking everything by value/move rather than touching any
// recorder state: it runs on a detached worker thread (see
// SpawnCompressAndWriteWorker()) so compressing a multi-MB buffer and writing
// it out never blocks the caller of OnEmulationStop()/OnFrame() - frequently
// the UI thread via CoreStopEmulation(). Only synchronizes via
// ActiveWriteGuard on exit.
void CompressAndWriteFile(std::vector<uint8_t> eventBuffer, FileHeader header, std::filesystem::path outputPath)
{
    ActiveWriteGuard writeGuard;

    const std::vector<uint8_t> compressed = DeflateCompress(eventBuffer);
    if (compressed.empty() && !eventBuffer.empty())
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning,
            "Replay: failed to compress recorded match data - not writing " + outputPath.string());
        return;
    }

    header.uncompressedLength = static_cast<uint32_t>(eventBuffer.size());
    header.compressedLength   = static_cast<uint32_t>(compressed.size());

    std::ofstream file(outputPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open())
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning,
            "Replay: failed to open " + outputPath.string() + " for writing");
        return;
    }

    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!compressed.empty())
    {
        file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    }
    file.close();

    CoreAddCallbackMessage(CoreDebugMessageType::Info,
        "Replay: wrote " + outputPath.string() + " (" +
        std::to_string(compressed.size()) + " bytes compressed, " +
        std::to_string(eventBuffer.size()) + " bytes uncompressed)");
}

// Increments s_ActiveWriteCount before spawning the detached writer thread so
// a concurrent FlushPendingWrites() can never miss the write, rolling back
// the counter if thread creation throws.
void SpawnCompressAndWriteWorker(std::vector<uint8_t> eventBuffer, FileHeader header, std::filesystem::path outputPath)
{
    {
        std::lock_guard<std::mutex> writeLock(s_WriteTrackMutex);
        s_ActiveWriteCount++;
    }
    try
    {
        std::thread(CompressAndWriteFile, std::move(eventBuffer), header, std::move(outputPath)).detach();
    }
    catch (...)
    {
        {
            std::lock_guard<std::mutex> writeLock(s_WriteTrackMutex);
            s_ActiveWriteCount--;
            if (s_ActiveWriteCount == 0)
            {
                s_WriteTrackCv.notify_all();
            }
        }
        throw;
    }
}

// Patches all buffered countdown per-frame events from placeholder indices
// 0..N-1 to -N..-1 on an owned finalized buffer right before handing it to
// CompressAndWriteFile(). Never called on the live s_EventBuffer during
// recording so rolling back across GO never double-renumbers or mutates live
// buffer bytes. Every per-frame event has `int32_t frame` at payload offset 0.
void ApplyCountdownRenumbering(std::vector<uint8_t>& eventBuffer,
                               const std::vector<size_t>& countdownFrameOffsets,
                               int32_t countdownCount)
{
    if (countdownCount <= 0)
    {
        return;
    }
    for (size_t offset : countdownFrameOffsets)
    {
        if (offset + sizeof(int32_t) > eventBuffer.size())
        {
            continue;
        }
        int32_t placeholder = 0;
        std::memcpy(&placeholder, eventBuffer.data() + offset, sizeof(placeholder));
        const int32_t renumbered = placeholder - countdownCount;
        std::memcpy(eventBuffer.data() + offset, &renumbered, sizeof(renumbered));
    }
}

void DiscardSpeculativeOpen(void)
{
    if (!s_PendingOutputPath.empty())
    {
        std::error_code removeError;
        std::filesystem::remove(s_PendingOutputPath, removeError);
        s_PendingOutputPath.clear();
    }
    s_EventBuffer.clear();
    s_CountdownFrameOffsets.clear();
    s_CountdownCount = 0;
    s_CountdownEnded = false;
    s_HasRecordedAnyFrame = false;
    s_LastRngSeed = 0;
    s_PauseIndex = 0;
    s_HasPendingRecording = false;
    s_OpenedGekkoFrame = -1;
}

void DispatchPendingFinalized(int upToGekkoFrame)
{
    size_t keep = 0;
    for (size_t i = 0; i < s_PendingFinalized.size(); i++)
    {
        PendingFinalizedMatch& pm = s_PendingFinalized[i];
        if (upToGekkoFrame < 0 || pm.gekkoFrame <= upToGekkoFrame)
        {
            ApplyCountdownRenumbering(pm.eventBuffer, pm.countdownFrameOffsets, pm.countdownCount);
            SpawnCompressAndWriteWorker(std::move(pm.eventBuffer), pm.header, std::move(pm.outputPath));
        }
        else
        {
            if (keep != i)
            {
                s_PendingFinalized[keep] = std::move(pm);
            }
            keep++;
        }
    }
    s_PendingFinalized.resize(keep);
}

constexpr size_t kMaxRollbackCheckpoints = 64;
static_assert(kMaxRollbackCheckpoints >= static_cast<size_t>(kGekkoMaxPredictionWindow) + 16,
    "kMaxRollbackCheckpoints must comfortably exceed GekkoNet's maximum prediction window");

void SaveRollbackCheckpoint(int gekkoFrame)
{
    while (!s_Checkpoints.empty() && s_Checkpoints.back().gekkoFrame >= gekkoFrame)
    {
        s_Checkpoints.pop_back();
    }
    ReplayCheckpoint cp{};
    cp.gekkoFrame                = gekkoFrame;
    cp.state                     = s_State;
    cp.frameNumber               = s_FrameNumber;
    cp.countdownCount            = s_CountdownCount;
    cp.countdownEnded            = s_CountdownEnded;
    cp.countdownFrameOffsetsSize = s_CountdownFrameOffsets.size();
    cp.hasRecordedAnyFrame       = s_HasRecordedAnyFrame;
    cp.lastRngSeed               = s_LastRngSeed;
    cp.pauseIndex                   = s_PauseIndex;
    cp.prevSaltyRunbackActive       = s_PrevSaltyRunbackActive;
    cp.invalidatedSawNonCountdown   = s_InvalidatedSawNonCountdown;
    cp.eventBufferSize              = s_EventBuffer.size();
    cp.hasPendingRecording       = s_HasPendingRecording;
    cp.openedGekkoFrame          = s_OpenedGekkoFrame;
    cp.familyRecognized          = s_FamilyRecognized;
    cp.overrideMatchNumber       = s_OverrideMatchNumber;
    cp.prevScreen                = s_PrevScreen;
    cp.hasPendingSceneSeed       = s_HasPendingSceneSeed;
    cp.pendingSceneSeed          = s_PendingSceneSeed;
    cp.pendingSceneSeedPrev      = s_PendingSceneSeedPrev;
    cp.pendingSceneFrameCounter  = s_PendingSceneFrameCounter;
    cp.pendingRemixSettings      = s_PendingRemixSettings;
    cp.prevCallbackSeed          = s_PrevCallbackSeed;
    s_Checkpoints.push_back(cp);
    if (s_Checkpoints.size() > kMaxRollbackCheckpoints)
    {
        s_Checkpoints.erase(s_Checkpoints.begin(),
            s_Checkpoints.begin() + static_cast<std::ptrdiff_t>(s_Checkpoints.size() - kMaxRollbackCheckpoints));
    }
}

// Returns true once at least one seated port exists and every seated port's
// fighter struct is live. On the first match after boot, game_status starts at
// 0 in BSS while scVSBattleStartBattle() is still DMA-loading fighter files
// one port at a time; waiting until all seated fighters exist skips those
// mid-init callbacks so countdown recording starts cleanly with all ports.
bool HasAllValidSeatedFighters(const ReplayMemory::MatchInfo& matchInfo)
{
    bool anySeated = false;
    for (int port = 0; port < 4; port++)
    {
        ReplayMemory::PortMatchInfo portInfo = ReplayMemory::ReadPortMatchInfo(matchInfo.matchInfoPtr, port);
        if (!portInfo.seated)
        {
            continue;
        }
        anySeated = true;
        ReplayMemory::PortPlayerState state = ReplayMemory::ReadPortPlayerState(matchInfo.matchInfoPtr, port);
        if (!state.valid)
        {
            return false;
        }
    }
    return anySeated;
}

void FinalizeFile(uint8_t endReason, const ReplayMemory::MatchInfo& matchInfo, int rollbackGekkoFrame = -1)
{
    // Whatever comes next (a Salty Runback, say) did not pass through a screen switch.
    s_HasPendingSceneSeed = false;
    s_PendingSceneFrameCounter = 0;
    s_PendingRemixSettings.reset();
    if (!s_HasPendingRecording)
    {
        return;
    }

    MatchEndEvent endEvent{};
    // Last ongoing frame (>= 0), or -1 if the match ended/aborted before GO.
    endEvent.finalFrame = s_FrameNumber > 0 ? (s_FrameNumber - 1) : -1;
    endEvent.endReason  = endReason;
    WriteEvent(EventCode::MatchEnd, endEvent);

    if (s_FamilyRecognized)
    {
        MatchResultEvent resultEvent{};
        for (int port = 0; port < 4; port++)
        {
            ReplayMemory::PortMatchInfo portInfo = ReplayMemory::ReadPortMatchInfo(matchInfo.matchInfoPtr, port);
            resultEvent.placements[port] = portInfo.seated ? portInfo.stocksRemaining : -1;
        }
        WriteEvent(EventCode::MatchResult, resultEvent);
    }

    if (rollbackGekkoFrame >= 0)
    {
        // Hold the finished match (with unmutated countdown placeholders and
        // offset table) in memory until GekkoNet confirms this frame, so a
        // rollback across match end can restore the active buffer cleanly.
        PendingFinalizedMatch pm{};
        pm.gekkoFrame            = rollbackGekkoFrame;
        pm.openedGekkoFrame      = s_OpenedGekkoFrame;
        pm.eventBuffer           = std::move(s_EventBuffer);
        pm.countdownFrameOffsets = std::move(s_CountdownFrameOffsets);
        pm.countdownCount        = s_CountdownCount;
        pm.header                = s_PendingHeader;
        pm.outputPath            = std::move(s_PendingOutputPath);
        pm.familyRecognized      = s_FamilyRecognized;
        s_PendingFinalized.push_back(std::move(pm));
    }
    else
    {
        ApplyCountdownRenumbering(s_EventBuffer, s_CountdownFrameOffsets, s_CountdownCount);
        std::vector<uint8_t> eventBuffer = std::move(s_EventBuffer);
        const FileHeader header = s_PendingHeader;
        std::filesystem::path outputPath = std::move(s_PendingOutputPath);

        s_HasPendingRecording = false;
        s_OpenedGekkoFrame = -1;
        s_PendingOutputPath.clear();
        s_EventBuffer.clear();
        s_CountdownFrameOffsets.clear();
        s_CountdownCount = 0;
        s_CountdownEnded = false;
        s_HasRecordedAnyFrame = false;
        s_LastRngSeed = 0;
        s_PauseIndex = 0;

        SpawnCompressAndWriteWorker(std::move(eventBuffer), header, std::move(outputPath));
        return;
    }

    s_HasPendingRecording = false;
    s_OpenedGekkoFrame = -1;
    s_PendingOutputPath.clear();
    s_EventBuffer.clear();
    s_CountdownFrameOffsets.clear();
    s_CountdownCount = 0;
    s_CountdownEnded = false;
    s_HasRecordedAnyFrame = false;
    s_LastRngSeed = 0;
    s_PauseIndex = 0;
}

void RecordFrame(const ReplayMemory::MatchInfo& matchInfo, bool isCountdown)
{
    if (!isCountdown)
    {
        // Mark countdown ended without mutating s_EventBuffer or clearing
        // s_CountdownFrameOffsets, so rollback across GO restores cleanly.
        s_CountdownEnded = true;
        s_PauseIndex = 0;
    }

    const int32_t frameNumber = isCountdown ? s_CountdownCount : s_FrameNumber;
    // Countdown frames (frame < 0) and GO frame 0 have FTStruct->input.pl
    // control-locked to zero (ftMainProcUpdateInterrupt on link 3 runs before
    // ifCommonCountdownThread on link 11 unlocks control at GO), so record raw
    // device state from gSYControllerDevices[port] for frame <= 0.
    // docs/RMGR_SPEC.md section 4.2.
    const bool useRawDeviceInput = s_FamilyRecognized && (isCountdown || s_FrameNumber == 0);

    auto writeFrameEvent = [isCountdown](EventCode code, const auto& payload)
    {
        const size_t offset = WriteEvent(code, payload);
        if (isCountdown)
        {
            s_CountdownFrameOffsets.push_back(offset);
        }
    };

    // Read at the same point as the StateFrame data below.
    const int32_t rngSeedNow = ReplayMemory::ReadRngSeed();
    for (int port = 0; port < 4; port++)
    {
        ReplayMemory::PortMatchInfo portInfo = ReplayMemory::ReadPortMatchInfo(matchInfo.matchInfoPtr, port);
        if (!portInfo.seated)
        {
            continue;
        }

        ReplayMemory::PortPlayerState state = ReplayMemory::ReadPortPlayerState(matchInfo.matchInfoPtr, port);
        if (!state.valid)
        {
            continue;
        }

        InputFrameEvent input{};
        input.frame = frameNumber;
        input.port  = static_cast<uint8_t>(port);
        if (useRawDeviceInput)
        {
            const ReplayMemory::ControllerInput raw = ReplayMemory::ReadControllerDevice(port);
            input.buttons = raw.buttons;
            input.stickX  = raw.stickX;
            input.stickY  = raw.stickY;
        }
        else
        {
            input.buttons = state.processedButtons;
            input.stickX  = state.stickX;
            input.stickY  = state.stickY;
        }
        writeFrameEvent(EventCode::InputFrame, input);

        if (s_FamilyRecognized)
        {
            StateFrameEvent stateFrame{};
            stateFrame.frame             = frameNumber;
            stateFrame.port              = static_cast<uint8_t>(port);
            stateFrame.characterId       = portInfo.characterId;
            stateFrame.actionStateId     = state.actionStateId;
            stateFrame.positionX         = state.positionX;
            stateFrame.positionY         = state.positionY;
            stateFrame.facingDirection   = state.facingDirection;
            stateFrame.velocityX         = state.velocityX;
            stateFrame.velocityY         = state.velocityY;
            stateFrame.damagePercent     = state.damagePercent;
            stateFrame.stocksRemaining   = portInfo.stocksRemaining;
            // Clamped rather than a raw cast: state.jumpsRemaining is signed
            // and defaults to 0 if the FTAttributes pointer chase ever
            // fails, but could in principle read momentarily negative
            // mid-transition - wrapping that to a large uint8_t via a raw
            // cast would be actively misleading, not just imprecise.
            stateFrame.jumpsRemaining    = static_cast<uint8_t>(std::max(0, state.jumpsRemaining));
            stateFrame.groundedState     = state.groundedState;
            stateFrame.hurtboxState      = state.hurtboxState;
            stateFrame.hitstunCounter    = state.hitstunCounter;
            stateFrame.actionFrameCounter = state.actionFrameCounter;
            stateFrame.comboHitCount     = portInfo.comboHitCount;
            stateFrame.comboDamage       = portInfo.comboDamage;
            stateFrame.scaleX            = state.scaleX;
            stateFrame.scaleY            = state.scaleY;
            stateFrame.characterSpecific = state.characterSpecific;
            stateFrame.shieldHealth      = state.shieldHealth;
            stateFrame.specialHitStatus  = state.specialHitStatus;
            stateFrame.knockbackResist   = state.knockbackResist;
            writeFrameEvent(EventCode::StateFrame, stateFrame);
        }
    }

    if (s_FamilyRecognized)
    {
        if (!s_HasRecordedAnyFrame || rngSeedNow != s_LastRngSeed)
        {
            RngSeedEvent seedEvent{};
            seedEvent.frame = frameNumber;
            seedEvent.seed  = rngSeedNow;
            writeFrameEvent(EventCode::RngSeed, seedEvent);
            s_LastRngSeed = rngSeedNow;
        }

        // One ItemUpdate per currently-live Item/Weapon GObj - after every
        // seated port's InputFrame/StateFrame pair, same as the per-port
        // events above. Zero events written when the list is empty this
        // frame - never a zeroed/placeholder event, same convention as an
        // unseated port.
        for (const ReplayMemory::ItemObject& item : ReplayMemory::ReadItemObjects())
        {
            ItemUpdateEvent itemEvent{};
            itemEvent.frame         = frameNumber;
            itemEvent.objectAddress = item.objectAddress;
            itemEvent.linkId        = item.linkId;
            itemEvent.kind          = item.kind;
            itemEvent.positionX     = item.positionX;
            itemEvent.positionY     = item.positionY;
            itemEvent.positionZ     = item.positionZ;
            itemEvent.scaleX        = item.scaleX;
            itemEvent.scaleY        = item.scaleY;
            writeFrameEvent(EventCode::ItemUpdate, itemEvent);
        }

        // StageHazardUpdate - only written when at least one tracked hazard
        // is active, same sparse convention as ItemUpdate above.
        const ReplayMemory::StageHazards hazards = ReplayMemory::ReadStageHazards(matchInfo.stageId);
        uint8_t hazardFlags = 0;
        if (hazards.whispyBlowing)
        {
            hazardFlags |= kHazardFlagWhispyBlowing;
            if (hazards.whispyBlowingRight)
            {
                hazardFlags |= kHazardFlagWhispyBlowingRight;
            }
        }
        if (hazardFlags != 0)
        {
            StageHazardUpdateEvent hazardEvent{};
            hazardEvent.frame       = frameNumber;
            hazardEvent.hazardFlags = hazardFlags;
            writeFrameEvent(EventCode::StageHazardUpdate, hazardEvent);
        }
    }

    s_HasRecordedAnyFrame = true;
    if (isCountdown)
    {
        s_CountdownCount++;
    }
    else
    {
        s_FrameNumber++;
    }
}

void RecordPauseFrame(void)
{
    if (!s_FamilyRecognized || s_FrameNumber <= 0)
    {
        return;
    }

    const int32_t lastOngoingFrame = s_FrameNumber - 1;
    const uint8_t pausingPort = ReplayMemory::ReadPausingPort();
    for (int port = 0; port < 4; port++)
    {
        const ReplayMemory::ControllerInput raw = ReplayMemory::ReadControllerDevice(port);
        PauseFrameEvent pauseEvent{};
        pauseEvent.frame       = lastOngoingFrame;
        pauseEvent.pauseIndex  = s_PauseIndex;
        pauseEvent.port        = static_cast<uint8_t>(port);
        pauseEvent.buttons     = raw.buttons;
        pauseEvent.stickX      = raw.stickX;
        pauseEvent.stickY      = raw.stickY;
        pauseEvent.pausingPort = pausingPort;
        WriteEvent(EventCode::PauseFrame, pauseEvent);
    }
    s_PauseIndex++;
}

void StepFrame(int rollbackGekkoFrame)
{
    if (s_State == State::Idle)
    {
        return;
    }

    // Track the screen on every callback, recording or not, so the seed is
    // taken on the exact callback where the VS battle scene is entered.
    const int screen = ReplayMemory::ReadCurrentScreen();
    if (screen == ReplayMemory::kVsBattleScreenId && s_PrevScreen != -1 &&
        s_PrevScreen != ReplayMemory::kVsBattleScreenId)
    {
        s_PendingSceneSeed = ReplayMemory::ReadRngSeed();
        s_PendingSceneSeedPrev = s_PrevCallbackSeed;
        s_PendingSceneFrameCounter = ReplayMemory::ReadGlobalFrameCounter();
        if (s_RomVariant == ReplayMemory::RomVariant::Remix)
        {
            auto snapshot = std::make_shared<PendingRemixSettings>();
            snapshot->toggles     = ReplayMemory::ReadRemixTogglesList();
            snapshot->cssPanel    = ReplayMemory::ReadRemixCssPanelSettings();
            snapshot->modeGlobals = ReplayMemory::ReadRemixModeGlobals();
            s_PendingRemixSettings = std::move(snapshot);
        }
        else
        {
            s_PendingRemixSettings.reset();
        }
        s_HasPendingSceneSeed = true;
    }
    else if (screen != ReplayMemory::kVsBattleScreenId)
    {
        s_HasPendingSceneSeed = false;
        s_PendingSceneFrameCounter = 0;
        s_PendingRemixSettings.reset();
    }
    s_PrevScreen = screen;
    s_PrevCallbackSeed = ReplayMemory::ReadRngSeed();

    if (screen != ReplayMemory::kVsBattleScreenId)
    {
        if (s_State == State::Recording)
        {
            ReplayMemory::MatchInfo matchInfo = ReplayMemory::ReadMatchInfo();
            FinalizeFile(0 /* aborted: left the VS match screen unexpectedly */, matchInfo, rollbackGekkoFrame);
        }
        s_State = State::WaitingForMatch;
        s_InvalidatedSawNonCountdown = false;
        return;
    }

    ReplayMemory::MatchInfo matchInfo = ReplayMemory::ReadMatchInfo();
    if (!matchInfo.valid)
    {
        return;
    }

    if (s_State == State::WaitingForNextMatch)
    {
        const bool saltyRunbackActive = ReplayMemory::IsSaltyRunbackActive();
        const bool saltyRunbackTriggered = saltyRunbackActive && !s_PrevSaltyRunbackActive;
        s_PrevSaltyRunbackActive = saltyRunbackActive;

        if (matchInfo.gameStatus == 5 || matchInfo.gameStatus == 6 || matchInfo.gameStatus == 7)
        {
            s_State = State::WaitingForMatch;
            s_InvalidatedSawNonCountdown = false;
            return;
        }
        if (saltyRunbackTriggered || (s_InvalidatedSawNonCountdown && matchInfo.gameStatus == 0))
        {
            s_State = State::WaitingForMatch;
            s_InvalidatedSawNonCountdown = false;
            if (matchInfo.gameStatus != 0)
            {
                return;
            }
            // Fall through into WaitingForMatch so the new match's first
            // countdown frame is opened and recorded immediately.
        }
        else
        {
            if (matchInfo.gameStatus != 0)
            {
                s_InvalidatedSawNonCountdown = true;
            }
            return;
        }
    }

    if (s_State == State::WaitingForMatch)
    {
        if (matchInfo.gameStatus != 0 && matchInfo.gameStatus != 1)
        {
            return;
        }
        if (!OpenNewFile(matchInfo, rollbackGekkoFrame))
        {
            // stay in WaitingForMatch and retry next frame.
            return;
        }
        s_State = State::Recording;
        // Re-baseline to whatever the flag currently reads, not
        // false - see IsSaltyRunbackActive()'s doc comment: if this
        // very match was itself opened by a runback (or two
        // runbacks happened back-to-back with the flag never
        // dropping to 0 in between), the flag may already be
        // non-zero right now. Starting from false here would
        // immediately misfire a spurious 0->1 "edge" on this
        // match's very first frame.
        s_PrevSaltyRunbackActive = ReplayMemory::IsSaltyRunbackActive();
        // Fall through so the very first game_status == 0 (or 1) frame
        // with spawned fighters is recorded instead of dropped.
    }

    // s_State == State::Recording
    //
    // Smash Remix's Salty Runback (ReplayMemory::IsSaltyRunbackActive)
    // bypasses the normal end-of-match flow: it restarts play directly
    // from the no-contest/results screen without going through the
    // character-select/results transition IsInVsMatchScreen() above would
    // catch, and game_status's transition through 5 (ended) on the way
    // may be a single-frame spike this per-frame poll can miss entirely.
    // Detected here via a 0->1 *edge*, deliberately not a level check:
    // the flag likely stays set for this match's own entire replacement
    // match too (nothing clears it until that next match's own
    // end-of-match decision runs), so a level check would immediately -
    // and repeatedly, every frame - misfire on the match this runback
    // itself just started. Edge detection means two runbacks triggered
    // back-to-back with no non-runback match end between them may not be
    // independently caught - see docs/RMGR_SPEC.md's Known Limitations.
    const bool saltyRunbackActive = ReplayMemory::IsSaltyRunbackActive();
    const bool saltyRunbackTriggered = saltyRunbackActive && !s_PrevSaltyRunbackActive;
    s_PrevSaltyRunbackActive = saltyRunbackActive;

    // Normal match end (5), pause-menu A+B+R+Z reset (2 -> 7 with is_reset),
    // or Smash Remix Salty Runback. Status 6 (BossDefeat) and trailing
    // status 7 (Set) frames are not recorded (docs/RMGR_SPEC.md section 8.5).
    if (matchInfo.gameStatus == 5 || (matchInfo.gameStatus == 7 && matchInfo.matchWasReset) || saltyRunbackTriggered)
    {
        uint8_t endReason = matchInfo.matchWasReset ? 0 : 1;
        FinalizeFile(endReason, matchInfo, rollbackGekkoFrame);
        s_State = State::WaitingForMatch;
        return;
    }

    if (matchInfo.gameStatus == 0 && !s_CountdownEnded)
    {
        if (s_CountdownCount > 0 || HasAllValidSeatedFighters(matchInfo))
        {
            RecordFrame(matchInfo, /*isCountdown=*/true);
        }
    }
    else if (matchInfo.gameStatus == 1)
    {
        RecordFrame(matchInfo, /*isCountdown=*/false);
    }
    else if (matchInfo.gameStatus == 2 || matchInfo.gameStatus == 3)
    {
        RecordPauseFrame();
    }
}
} // namespace

namespace Replay
{
CORE_EXPORT bool HookCoreLibrary(void* coreLibraryHandle)
{
    // The input plugin reads its controller profiles through RMG-Core's
    // settings (m64p::Config), so that needs to be pointed at this core too.
    const m64p_dynlib_handle handle = static_cast<m64p_dynlib_handle>(coreLibraryHandle);
    return m64p::Core.Hook(handle) && m64p::Config.Hook(handle);
}

CORE_EXPORT bool IsCoreLibraryHooked(void)
{
    return m64p::Core.IsHooked();
}

CORE_EXPORT bool IsSupportedGoodName(const std::string& goodName)
{
    return DetermineRomVariant(goodName) != ReplayMemory::RomVariant::Unknown;
}

CORE_EXPORT void OnEmulationStart(void)
{
    std::lock_guard<std::mutex> lock(s_Mutex);

    // Defensively drop any leftover buffered-but-unwritten recording from
    // an abnormal prior session end (e.g. OnEmulationStop() never ran on
    // that session) - matches this project's accepted "a crash mid-match
    // loses the recording" trade-off (docs/RMGR_SPEC.md section 2) rather
    // than trying to resurrect it here.
    s_HasPendingRecording = false;
    s_OpenedGekkoFrame = -1;
    s_PendingOutputPath.clear();
    s_EventBuffer.clear();
    s_Checkpoints.clear();
    s_PendingFinalized.clear();

    bool enabled;
    if (s_HasOverride)
    {
        enabled = s_OverrideValue;
        s_HasOverride = false; // consumed - see SetEnabledOverride's doc comment
    }
    else
    {
        enabled = CoreSettingsGetBoolValue(SettingsID::GameStats_ReplayEnabled);
    }

    // NOTE: this is a coarser gate than the format itself supports - see
    // DetermineRomVariant()'s doc comment for why core-only recording of an
    // unrecognized game isn't actually reachable yet (the recording
    // trigger below is itself a Smash-specific memory read). Once that gap
    // is closed, this early-out should only skip the extension layer, not
    // recording entirely.
    s_RomVariant = ReplayMemory::RomVariant::Unknown;
    if (enabled)
    {
        // Resolved here, once per session, and the variant pushed to
        // ReplayMemory now rather than at the first OpenNewFile(): the
        // waiting-for-match poll reads region-dependent addresses (current
        // screen, match info pointer) long before any file is opened.
        CoreRomSettings romSettings;
        if (CoreGetCurrentRomSettings(romSettings))
        {
            s_RomVariant = DetermineRomVariant(romSettings.GoodName);
        }
        ReplayMemory::SetRomVariant(s_RomVariant);
        if (s_RomVariant == ReplayMemory::RomVariant::Unknown)
        {
            CoreAddCallbackMessage(CoreDebugMessageType::Info,
                "Replay: enabled, but the loaded ROM isn't a recognized game - not recording");
            enabled = false;
        }
    }
    else
    {
        ReplayMemory::SetRomVariant(ReplayMemory::RomVariant::Unknown);
    }

    s_PrevScreen = -1;
    s_HasPendingSceneSeed = false;
    s_PendingSceneFrameCounter = 0;
    s_PendingRemixSettings.reset();

    s_State = enabled ? State::WaitingForMatch : State::Idle;
    if (enabled)
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Info,
            "Replay: enabled, watching for a match to start");
    }
    s_FrameNumber = 0;
    s_CountdownCount = 0;
    s_CountdownEnded = false;
    s_CountdownFrameOffsets.clear();
    s_HasRecordedAnyFrame = false;
    s_LastRngSeed = 0;
    s_PauseIndex = 0;
    s_InvalidatedSawNonCountdown = false;
    s_LoadedFromEmulatorState = false;
}

CORE_EXPORT void SetEnabledOverride(bool enabled)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_HasOverride = true;
    s_OverrideValue = enabled;
}

CORE_EXPORT void SetOutputPathOverride(const std::string& path)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_HasOutputPathOverride = true;
    s_OutputPathOverride = path;
    s_OverrideMatchNumber = 0;
}

CORE_EXPORT void SetPlayerNamesOverride(const std::array<std::string, 4>& names)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_HasPlayerNamesOverride = true;
    s_PlayerNamesOverride = names;
}

CORE_EXPORT void SetAppliedCheatsOverride(const std::vector<CoreAppliedCheatCode>& codes)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_HasAppliedCheatsOverride = true;
    s_AppliedCheatsOverride = codes;
}

CORE_EXPORT void SetRecordedAtBaseOverride(uint64_t krecBaseEpochSeconds, FrameIndexProvider frameIndexProvider)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_HasRecordedAtBaseOverride = true;
    s_RecordedAtBaseEpochSeconds = krecBaseEpochSeconds;
    s_RecordedAtFrameIndexProvider = frameIndexProvider;
}

CORE_EXPORT void OnEmulationStop(void)
{
    std::lock_guard<std::mutex> lock(s_Mutex);

    if (s_State == State::Recording)
    {
        ReplayMemory::MatchInfo matchInfo = ReplayMemory::ReadMatchInfo();
        FinalizeFile(0 /* aborted: emulation stopped mid-match */, matchInfo);
    }
    DispatchPendingFinalized(-1);
    s_Checkpoints.clear();
    s_OpenedGekkoFrame = -1;
    s_State = State::Idle;
    // After FinalizeFile(), which still reads region-dependent addresses.
    ReplayMemory::SetRomVariant(ReplayMemory::RomVariant::Unknown);
    s_RomVariant = ReplayMemory::RomVariant::Unknown;

    // Both overrides apply for the whole session that just ended - every
    // OpenNewFile() call in between reused them (see SetOutputPathOverride/
    // SetPlayerNamesOverride's own doc comments) - so clear them now,
    // otherwise a later, unrelated session (e.g. a plain offline ROM launch
    // with no override call of its own) would silently inherit them.
    s_HasOutputPathOverride = false;
    s_OutputPathOverride.clear();
    s_OverrideMatchNumber = 0;
    s_HasPlayerNamesOverride = false;
    s_PlayerNamesOverride = {};
    s_HasAppliedCheatsOverride = false;
    s_AppliedCheatsOverride.clear();
    s_HasRecordedAtBaseOverride = false;
    s_RecordedAtBaseEpochSeconds = 0;
    s_RecordedAtFrameIndexProvider = nullptr;
    s_LoadedFromEmulatorState = false;
}

CORE_EXPORT void MarkLoadedFromState(void)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    s_LoadedFromEmulatorState = true;
}

CORE_EXPORT void OnFrame(void)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    StepFrame(-1);
}

// Called by rmgk_gekko for every canonical rollback-timeline frame (both
// visible frames and hidden rollback re-simulation frames). Runahead is
// currently forced to 0 (gekko_set_runahead(..., 0)), so running_ahead frames
// are skipped by the caller; enabling runahead in the future would require
// keeping visible runahead steps separate from the recorded rollback timeline.
CORE_EXPORT void OnRollbackFrame(int gekkoFrame)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    if (s_State == State::Idle || gekkoFrame < 0)
    {
        return;
    }
    StepFrame(gekkoFrame);
    SaveRollbackCheckpoint(gekkoFrame);
}

CORE_EXPORT void OnRollbackLoad(int loadFrame)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    if (s_State == State::Idle)
    {
        return;
    }

    auto abortActiveOnMissingCheckpoint = [loadFrame]()
    {
        // Discard any speculatively finalized matches after loadFrame that can
        // no longer be rewound cleanly, and abort any active recording so we
        // never append duplicate/corrupted frames after speculative ones.
        while (!s_PendingFinalized.empty() && s_PendingFinalized.back().gekkoFrame > loadFrame)
        {
            PendingFinalizedMatch pm = std::move(s_PendingFinalized.back());
            s_PendingFinalized.pop_back();
            if (!pm.outputPath.empty())
            {
                std::error_code removeError;
                std::filesystem::remove(pm.outputPath, removeError);
            }
        }
        if (s_HasPendingRecording || s_State == State::Recording)
        {
            DiscardSpeculativeOpen();
        }
        // Always enter WaitingForNextMatch whenever not Idle — even if s_State
        // was WaitingForMatch (e.g. a match ended speculatively into
        // s_PendingFinalized and was just discarded above, or we rewound from
        // CSS back into an ongoing match) — so re-simulation resuming mid-match
        // (game_status == 1) never opens a bogus truncated tail replay.
        s_State = State::WaitingForNextMatch;
        s_InvalidatedSawNonCountdown = false;
        s_FrameNumber = 0;
        s_HasPendingSceneSeed = false;
        s_PendingSceneFrameCounter = 0;
        s_PendingRemixSettings.reset();
        s_PrevSaltyRunbackActive = ReplayMemory::IsSaltyRunbackActive();
        s_Checkpoints.clear();
    };

    if (s_Checkpoints.empty())
    {
        const bool hasSpeculativeFinalized =
            !s_PendingFinalized.empty() && s_PendingFinalized.back().gekkoFrame > loadFrame;
        if (s_HasPendingRecording || s_State == State::Recording || hasSpeculativeFinalized)
        {
            CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                "Replay: rollback load frame " + std::to_string(loadFrame) +
                " has no checkpoint history; discarding active recording to avoid corrupted frames");
            abortActiveOnMissingCheckpoint();
        }
        return;
    }

    auto it = std::find_if(s_Checkpoints.begin(), s_Checkpoints.end(),
        [loadFrame](const ReplayCheckpoint& cp) { return cp.gekkoFrame == loadFrame; });
    if (it == s_Checkpoints.end())
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning,
            "Replay: rollback load frame " + std::to_string(loadFrame) +
            " has no checkpoint; discarding active recording to avoid corrupted frames");
        abortActiveOnMissingCheckpoint();
        return;
    }

    const ReplayCheckpoint cp = *it;

    // Discard any active recording opened speculatively after `loadFrame`.
    if (s_HasPendingRecording && s_OpenedGekkoFrame > loadFrame)
    {
        DiscardSpeculativeOpen();
    }

    // Unwind any matches finalized speculatively after `loadFrame`: discard ones
    // that were also opened after `loadFrame`, and restore the one that was
    // already open at `loadFrame` back into the active buffer.
    while (!s_PendingFinalized.empty() && s_PendingFinalized.back().gekkoFrame > loadFrame)
    {
        PendingFinalizedMatch pm = std::move(s_PendingFinalized.back());
        s_PendingFinalized.pop_back();
        if (pm.openedGekkoFrame > loadFrame)
        {
            if (!pm.outputPath.empty())
            {
                std::error_code removeError;
                std::filesystem::remove(pm.outputPath, removeError);
            }
        }
        else
        {
            s_EventBuffer           = std::move(pm.eventBuffer);
            s_CountdownFrameOffsets = std::move(pm.countdownFrameOffsets);
            s_CountdownCount        = pm.countdownCount;
            s_PendingHeader         = pm.header;
            s_PendingOutputPath     = std::move(pm.outputPath);
            s_FamilyRecognized      = pm.familyRecognized;
            s_HasPendingRecording   = true;
            s_OpenedGekkoFrame      = pm.openedGekkoFrame;
        }
    }

    s_State                  = cp.state;
    s_FrameNumber            = cp.frameNumber;
    s_CountdownCount         = cp.countdownCount;
    s_CountdownEnded         = cp.countdownEnded;
    s_HasRecordedAnyFrame    = cp.hasRecordedAnyFrame;
    s_LastRngSeed            = cp.lastRngSeed;
    s_PauseIndex                 = cp.pauseIndex;
    s_PrevSaltyRunbackActive     = cp.prevSaltyRunbackActive;
    s_InvalidatedSawNonCountdown = cp.invalidatedSawNonCountdown;
    s_FamilyRecognized           = cp.familyRecognized;
    s_OverrideMatchNumber    = cp.overrideMatchNumber;
    s_PrevScreen             = cp.prevScreen;
    s_HasPendingSceneSeed    = cp.hasPendingSceneSeed;
    s_PendingSceneSeed       = cp.pendingSceneSeed;
    s_PendingSceneSeedPrev   = cp.pendingSceneSeedPrev;
    s_PendingSceneFrameCounter = cp.pendingSceneFrameCounter;
    s_PendingRemixSettings     = cp.pendingRemixSettings;
    s_PrevCallbackSeed       = cp.prevCallbackSeed;

    if (cp.hasPendingRecording)
    {
        if (s_HasPendingRecording &&
            cp.eventBufferSize <= s_EventBuffer.size() &&
            cp.countdownFrameOffsetsSize <= s_CountdownFrameOffsets.size())
        {
            s_EventBuffer.resize(cp.eventBufferSize);
            s_CountdownFrameOffsets.resize(cp.countdownFrameOffsetsSize);
            s_OpenedGekkoFrame = cp.openedGekkoFrame;
        }
        else
        {
            CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                "Replay: rollback checkpoint buffer mismatch at frame " + std::to_string(loadFrame) +
                "; discarding active recording");
            abortActiveOnMissingCheckpoint();
            return;
        }
    }
    else if (s_HasPendingRecording)
    {
        DiscardSpeculativeOpen();
    }

    // Drop checkpoints strictly after `loadFrame`; keep `loadFrame` itself in
    // case a deeper rollback reloads it again.
    s_Checkpoints.erase(std::next(it), s_Checkpoints.end());
}

CORE_EXPORT void OnRollbackConfirmed(int confirmedFrame)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    if (confirmedFrame < 0)
    {
        return;
    }

    DispatchPendingFinalized(confirmedFrame);

    // Keep the checkpoint at `confirmedFrame` itself: GekkoNet's HandleRollback()
    // loads sync_frame = min - 1, which can equal `confirmedFrame`.
    if (!s_Checkpoints.empty())
    {
        auto firstKeep = std::find_if(s_Checkpoints.begin(), s_Checkpoints.end(),
            [confirmedFrame](const ReplayCheckpoint& cp) { return cp.gekkoFrame >= confirmedFrame; });
        if (firstKeep == s_Checkpoints.end())
        {
            firstKeep = std::prev(s_Checkpoints.end());
        }
        if (firstKeep != s_Checkpoints.begin())
        {
            s_Checkpoints.erase(s_Checkpoints.begin(), firstKeep);
        }
    }
}

CORE_EXPORT void OnRollbackSessionReset(void)
{
    std::lock_guard<std::mutex> lock(s_Mutex);
    DispatchPendingFinalized(-1);
    s_Checkpoints.clear();
    s_OpenedGekkoFrame = -1;
}

CORE_EXPORT void FlushPendingWrites(void)
{
    std::unique_lock<std::mutex> lock(s_WriteTrackMutex);
    s_WriteTrackCv.wait(lock, []() { return s_ActiveWriteCount == 0; });
}

CORE_EXPORT bool FlushPendingWrites(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(s_WriteTrackMutex);
    return s_WriteTrackCv.wait_for(lock, timeout, []() { return s_ActiveWriteCount == 0; });
}
} // namespace Replay
