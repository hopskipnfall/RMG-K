/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef REPLAY_MEMORY_HPP
#define REPLAY_MEMORY_HPP

#include <array>
#include <cstdint>
#include <vector>

// Smash Remix (N64) memory-layout reader for the replay-file feature.
// Every address/offset here comes from the hand-derived RAM map in
// rmgk-replay-file-agent-prompt.md section 6 - do not re-derive.
namespace ReplayMemory
{
struct PortMatchInfo
{
    uint8_t  cpuLevel;   // SCPlayerData.level (+0x00), 1-9 vanilla / 1-10 Remix; meaningless for human ports
    uint8_t  handicap;   // SCPlayerData.handicap (+0x01), 1-9 (default 9); meaningful when handicapMode != 0
    uint8_t  slotType;   // 0 human, 1 CPU, 2 empty (raw value read from memory)
    bool     seated;     // slotType != 2
    bool     isCpu;      // slotType == 1
    uint8_t  characterId;
    uint8_t  costumeId;
    uint8_t  team;       // team ID in a team battle, port index in free-for-all
    uint8_t  teamColor;  // 0 red, 1 blue, 2 yellow, 3 green, 4 CPU grey
    int8_t   stocksRemaining;
    // Native engine combo tracking, not mod-added - tracked with the combo
    // meter display toggle off too. Belongs to the victim (this port), not
    // the attacker: how many hits *this port* has taken in its current
    // unbroken chain. 0 = no active chain, 1 = a single hit (not yet a
    // "combo" by convention), 2+ = an actual combo. Both zero the instant
    // the chain breaks. See docs/RMGR_SPEC.md section 5.2 / smashremix
    // docs/ram-map.md section 13.
    uint32_t comboHitCount;
    uint32_t comboDamage;
};

struct PortPlayerState
{
    bool     valid;     // false if the player-object/player-struct pointer
                         // chase failed (port not currently in a live match)
    // No characterId here - it's the exact same base+PORT_CHARACTER_ID
    // read as PortMatchInfo::characterId; callers that need both should
    // read PortMatchInfo, not duplicate the read.
    uint16_t actionStateId;
    uint32_t actionFrameCounter;
    int32_t  facingDirection; // 1 = right, -1 = left
    float    velocityX;
    float    velocityY;
    float    positionX;
    float    positionY;
    // jumpsMax (per-character, from FTAttributes) minus jumps_used
    // (playerStruct+0x148, a u8 that resets to 0 on landing) - see
    // ReadPortPlayerState()'s own comments for the read-width bug this
    // fixed and the two behavioral caveats (0 through most of a grounded
    // match is normal; Remix can force this to 0 without that many real
    // jump inputs, e.g. certain up-specials).
    int32_t  jumpsRemaining;
    uint8_t  groundedState;    // 0 grounded, 1 airborne
    uint16_t processedButtons; // works for human AND CPU ports
    int8_t   stickX;
    int8_t   stickY;
    uint8_t  hurtboxState;
    uint16_t hitstunCounter;
    uint32_t damagePercent;
    // Render scale of the fighter's root joint (DObj scale x/y) - 1.0 x
    // Remix's Giant/Tiny setting normally; 0 if unreadable. See
    // PS_TOP_JOINT_PTR in the .cpp.
    float    scaleX;
    float    scaleY;
    // passive_vars' first word - Samus/DK charge level, Kirby copy_id; see
    // PS_PASSIVE_VAR in the .cpp.
    int32_t  characterSpecific;
    // See PS_SHIELD_HEALTH / PS_SPECIAL_HITSTATUS / PS_KNOCKBACK_RESIST in
    // the .cpp.
    int32_t  shieldHealth;
    uint8_t  specialHitStatus;
    float    knockbackResist;
};

// One live entry from the Item or Weapon GObj list (see ReadItemObjects()
// below) - Items and Weapons live on two separate lists (gGCCommonLinks[4]
// and gGCCommonLinks[5] respectively), not one shared list filtered by
// link_id. "Weapon" is the engine's own term for a free-flying character
// special-move projectile (boomerang, fireball, charge shot, ...); "Item"
// covers thrown/spawned items and hazard objects (bananas, Poké Balls,
// Waddle Dees, and some fighter-held things like Link's pulled bomb). See
// smashremix docs/ram-map.md section 10.4. `objectAddress` is that GObj's
// own RDRAM address, the closest thing to a stable per-object identity
// available - stable for as long as the object is alive, but not a
// semantic "spawn ID" the engine itself assigns.
//
// A held Item (e.g. Link's bomb while still in his hand) is never returned
// here at all: while held, its position isn't a world coordinate (see
// ReadItemObjects()'s doc comment), so there's nothing meaningful to report
// for it until it's thrown/dropped.
struct ItemObject
{
    uint32_t objectAddress;
    // GObjLinkID: 4 = Item (kind is an ITKind value), 5 = Weapon (kind is a
    // WPKind value) - which enum `kind` means depends on this.
    uint8_t  linkId;
    // ITKind (linkId == 4) or WPKind (linkId == 5) - see docs/RMGR_SPEC.md
    // section 8.6 for both enums.
    int32_t  kind;
    float    positionX;
    float    positionY;
    float    positionZ; // confirmed exactly via the decomp - see ram-map.md section 10.4.1
    // Render scale (DObj scale x/y, ram-map.md section 10.4.1) - constant for
    // most objects, grows with charge for Samus's Charge Shot.
    float    scaleX;
    float    scaleY;
};

// Live stage-hazard state. Currently just Whispy Woods' wind on Dream Land
// - see ReadStageHazards() below. More hazards (Zebes' acid, Duel Zone's
// platforms, ...) can be added here later the same way, per smashremix
// docs/ram-map.md section 10.5.
struct StageHazards
{
    bool whispyBlowing;      // Dream Land only; always false on any other stage
    bool whispyBlowingRight; // Only meaningful when whispyBlowing is true - see
                              // smashremix docs/ram-map.md section 10.3.1. true =
                              // blowing right (pushes players right of Whispy
                              // further right), false = blowing left.
};

struct MatchInfo
{
    bool     valid;
    uint32_t matchInfoPtr;
    uint8_t  gameMode;
    uint8_t  stageId;
    uint8_t  gameType;         // 1 time, 2 stock, 3 both
    uint8_t  timeLimitMinutes; // 100 = infinite
    uint8_t  stockCountSetting;
    uint8_t  damageRatio;      // 50 = 50%, 200 = 200%
    uint32_t itemToggles;      // SCBattleState.item_toggles (+0x0C), low 32 bits of item switch bitmask
    uint8_t  itemFrequency;
    uint8_t  gameStatus;       // 0 pre-match countdown, 1 ongoing, 2 paused, 5 ended
    bool     matchWasReset;
    bool     teamsEnabled;
    bool     teamAttack;       // friendly fire; only applies when teamsEnabled
    uint8_t  handicapMode;     // 0 off, 1 on, 2 auto
    // sSYUtilsRandomSeed as of whenever the recorder opened the file - after
    // stage setup may already have drawn from it, so NOT enough to
    // re-simulate the match. The seed a replayer needs is the scene seed
    // (Replay.cpp, captured at the VS battle screen switch); see
    // docs/RMGR_SPEC.md section 5.1.
    int32_t  rngSeed;
};

// Remix's Toggles.asm-based settings (gameplay mutators + stage config),
// read once at match start - NOT per-frame. Every value here is a raw u8
// enum/flag read from a 4-byte word in memory (every range tops out at
// 12); see docs/RMGR_SPEC.md for what each value means per field - this
// struct intentionally carries no semantic comments of its own, to avoid
// documenting the same lookup tables in two places.
struct RemixSettings
{
    // Gameplay Settings (31)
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
    // Stage Settings (8)
    uint8_t stageSelectLayout;
    uint8_t hazardMode;
    uint8_t whispyMode;
    uint8_t saffronPokemonRate;
    uint8_t pokemonAnnouncer;
    uint8_t dragonKingHUD;
    uint8_t cameraMode;
    uint8_t yoshiIslandCloudAnims;
};

// Which Smash 64 build is loaded. The core engine addresses this reader uses
// (screen, match info, GObj links, FTStruct offsets, ...) are identical on
// the US-layout builds; JP builds move seven absolute addresses (see
// RegionAddrs in the .cpp). The variant also gates what is Remix-specific (Salty Runback,
// the Toggles.asm settings). Set once per session by Replay.cpp.
enum class RomVariant
{
    Unknown,
    Remix,      // Smash Remix 2.0.1
    VanillaUS,  // Super Smash Bros. (U) v1.0
    TE16,       // 19XXTE 1.6 (vanilla layout + tournament patches)
    VanillaJP,  // Nintendo All-Star! Dairantou Smash Brothers (J) [!]
    TE16JP      // 19XXTE-JP (mupen64plus.ini GoodName "19XXTEJ 1.1")
};

void SetRomVariant(RomVariant variant);

// current_screen == 0x16 ("in a VS match")
bool IsInVsMatchScreen(void);

// SCKind id of the VS battle scene (nSCKindVSBattle in the decomp, 0x16 on
// US and JP; Smash Remix's Global.screen.VS_BATTLE is the same value).
constexpr uint8_t kVsBattleScreenId = 0x16;

// The raw current-screen byte (gSCManagerSceneData.scene_curr).
uint8_t ReadCurrentScreen(void);

// sSYUtilsRandomSeed right now. See ReadMatchInfo()'s rngSeed and
// docs/RMGR_SPEC.md section 5.1 for why the value captured with the rest of
// the match info is not the one a replayer needs.
int32_t ReadRngSeed(void);

// Smash Remix's "Salty Runback" feature (always false on other variants) - see the .cpp's own doc comment
// (on ADDR_SALTY_RUNBACK and this function) for exactly what's confirmed,
// and why a caller must do its own 0->1 edge detection rather than
// treating "non-zero" alone as "a runback just happened".
bool IsSaltyRunbackActive(void);

// Reads the match info block at *0x800A50E8. MatchInfo::valid is false if
// the pointer isn't in the valid KSEG0 RDRAM window (0x80000000-0x80800000).
MatchInfo ReadMatchInfo(void);

// Cheap per-port fields, no further pointer chasing.
// port is 0-3. matchInfoPtr must come from a valid ReadMatchInfo() result.
PortMatchInfo ReadPortMatchInfo(uint32_t matchInfoPtr, int port);

// Chases matchStruct+0x58 -> playerObject+0x84 -> playerStruct. Returns
// PortPlayerState::valid == false (not a crash) if that port isn't
// currently seated in a live match.
PortPlayerState ReadPortPlayerState(uint32_t matchInfoPtr, int port);

// Raw device controller state read from gSYControllerDevices[port]
// (SYController: button_hold, stick_range.x, stick_range.y). Unlike
// PortPlayerState's FTStruct->input.pl, this is updated every frame even
// while fighters are control-locked (countdown and frame 0) or paused
// (game_status 2 and 3), and has no R->A|Z expansion or +-80 stick clamp.
struct ControllerInput
{
    uint16_t buttons;
    int8_t   stickX;
    int8_t   stickY;
};

// Reads gSYControllerDevices[port] (raw device state consumed on this frame)
// for any port 0-3 (seated or unseated, human or CPU).
ControllerInput ReadControllerDevice(int port);

// Reads sIFCommonBattlePausePlayer (0-3): the controller port that initiated
// and controls the active pause.
uint8_t ReadPausingPort(void);

// Walks the Item list (gGCCommonLinks[4]) and the Weapon list
// (gGCCommonLinks[5]) - two separate fixed-address GObj linked lists,
// independent of MatchInfo - and returns every live, non-held entry found
// across both. See smashremix docs/ram-map.md section 10.4. Each list is
// documented to only ever contain GObjs of its own link_id; an unexpected
// link_id found while walking one is skipped defensively rather than
// trusted. A held Item (e.g. Link's bomb while still in his hand) is also
// skipped: the engine re-parents a held item's DObj onto the holding
// fighter's hand-bone joint, so its position stops being a world coordinate
// and reads as a meaningless local offset near (0,0,0) instead -
// IsHeldItemPosition() in the .cpp uses "position still reads near
// (0,0,0)" as the proxy for "currently held" (NOT ITStruct::owner_gobj,
// which decomp confirms stays non-NULL for essentially an item's whole
// lifetime regardless of held/thrown - see that function's doc comment for
// the full story). Weapons are never held, so this check doesn't apply to
// them. Empty if both lists are empty or their head pointers are invalid.
// Each list's walk is capped at a fixed number of iterations
// (ITEM_LIST_MAX_OBJECTS in the .cpp) so a corrupt or unexpectedly-cyclic
// list can never hang recording - it doesn't specifically detect/dedupe a
// cycle, just guarantees termination.
std::vector<ItemObject> ReadItemObjects(void);

// Reads live stage-hazard state for the given stage. `stageId` comes from
// MatchInfo::stageId - the live per-frame hazard fields live in a
// stage-common union whose byte layout is different per stage (smashremix
// docs/ram-map.md section 10.3's caveat), so the caller's stageId must be
// checked before any hazard-specific offset is trusted; this function does
// that internally and returns all-false for a stage it doesn't know yet.
StageHazards ReadStageHazards(uint8_t stageId);

// Fixed global Toggles.asm addresses, independent of MatchInfo - always
// readable regardless of match state (these are menu-configured settings,
// not live match state). Called once at match start, alongside
// ReadMatchInfo() - see RemixSettings's own doc comment. All zeros unless
// the variant is Remix (the addresses lie outside a 4 MB RDRAM elsewhere).
RemixSettings ReadRemixSettings(void);

// Smash Remix Global.frame_counter (0x8003CB30, monotonic VI-rate counter used
// by Global.get_random_int_safe_ and Rage smoke). Returns 0 on non-Remix
// builds (vanilla NA/JP and 19XXTE do not read it for gameplay or RNG).
uint32_t ReadGlobalFrameCounter(void);

// Smash Remix Item.EXTENDED_ENABLED_BITMASK (0x8044571C, high 32 bits of the
// 64-bit item switch bitmask; bit 0 = Stopwatch). Returns 0 on non-Remix builds.
uint32_t ReadExtendedItemToggles(void);

// Walks Smash Remix's Toggles.block_head_table[0..4] (0x80469DEC on Remix
// 2.0.1) in list order, skipping TITLE (0) and INPUT (11) entries, and returns
// every live entry+0x04 value word (531 u32s on Remix 2.0.1). Empty on
// non-Remix builds. Bounded and pointer-validated against corrupt/cyclic lists.
std::vector<uint32_t> ReadRemixTogglesList(void);

// Number of u32 elements in RemixSettings kind 1 (19 VS CharacterSelectDebugMenu
// per-port arrays x 4 ports, item-major) and kind 2 (22 scalar Remix mode/match
// globals, starting with SRAM.REVISION).
constexpr size_t kRemixCssPanelElementCount = 19 * 4;
constexpr size_t kRemixModeGlobalCount      = 22;

// Reads the 19 VS CharacterSelectDebugMenu per-port u32[4] override arrays in
// item-major order (item * 4 + port). All zeros on non-Remix builds.
std::array<uint32_t, kRemixCssPanelElementCount> ReadRemixCssPanelSettings(void);

// Reads the 22 scalar Remix mode/match globals (sramRevision, vsModeFlag,
// twelveCbFlag, KOTH, Stamina, StockMode byte tables zero-extended to u32,
// TagTeam, Smashketball, TugOfWar, isSaltyRunback). All zeros on non-Remix
// builds.
std::array<uint32_t, kRemixModeGlobalCount> ReadRemixModeGlobals(void);
} // namespace ReplayMemory

#endif // REPLAY_MEMORY_HPP
