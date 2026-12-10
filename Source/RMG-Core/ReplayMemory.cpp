/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "ReplayMemory.hpp"
#include "Callback.hpp"
#include "m64p/Api.hpp"

#include <cmath>
#include <cstring>
#include <string>

namespace
{
// The nine absolute addresses that move between regions. Everything
// pointer-relative (MI_*, PORT_*, PS_*, GOBJ_*, ...) is identical on US and
// JP. Remix and the US builds share the US set; JP values come from the
// smashremix docs ram-map-vanilla-jp.md / ram-map-19xxte-jp.md and direct
// verification against the JP ROM / ssb-decomp-re.
struct RegionAddrs
{
    uint32_t currentScreen;
    uint32_t matchResetFlag;
    uint32_t matchInfoPtr;
    uint32_t rngSeed;
    uint32_t gcCommonLinks;
    uint32_t whispyStatus;
    uint32_t whispyLr;
    uint32_t controllerDevices; // gSYControllerDevices[4] (stride 0x0A)
    uint32_t pausePlayer;       // sIFCommonBattlePausePlayer (u8, 0-3)
};

// screen, reset flag, match info ptr, RNG seed, gGCCommonLinks[0],
// gGRCommonStruct (0x801313F0 US / 0x8012EF80 JP) + 0x26 / + 0x2A,
// gSYControllerDevices[0], sIFCommonBattlePausePlayer.
constexpr RegionAddrs kUsAddrs = {0x800A4AD0, 0x800A4AE2, 0x800A50E8, 0x8003B940,
                                  0x800466F0, 0x80131416, 0x8013141A,
                                  0x80045228, 0x801317E4};
constexpr RegionAddrs kJpAddrs = {0x800A2A90, 0x800A2AA2, 0x800A30A8, 0x8003BD50,
                                  0x800466E0, 0x8012EFA6, 0x8012EFAA,
                                  0x80045218, 0x8012F374};

// SYController layout (src/sys/controller.h, size 0x0A):
// +0x00 u16 button_hold, +0x02 u16 button_tap, +0x04 u16 button_update,
// +0x06 u16 button_release, +0x08 s8 stick_range.x, +0x09 s8 stick_range.y.
constexpr uint32_t SY_CONTROLLER_STRIDE      = 0x0A;
constexpr uint32_t SY_CONTROLLER_BUTTON_HOLD = 0x00;
constexpr uint32_t SY_CONTROLLER_STICK_X     = 0x08;
constexpr uint32_t SY_CONTROLLER_STICK_Y     = 0x09;

ReplayMemory::RomVariant s_RomVariantInternal = ReplayMemory::RomVariant::Unknown;

const RegionAddrs& Addrs(void)
{
    return (s_RomVariantInternal == ReplayMemory::RomVariant::VanillaJP ||
            s_RomVariantInternal == ReplayMemory::RomVariant::TE16JP)
               ? kJpAddrs : kUsAddrs;
}
// Smash Remix's "Salty Runback" feature (GameEnd.asm) - holding Start (or
// the configured combo) on the no-contest/results screen instantly
// restarts the match from scratch, bypassing the normal win/loss
// end-of-match flow entirely. GameEnd.is_salty_runback: non-zero (u32)
// once triggered, written in update_screen_'s _success branch; zeroed in
// its _end branch (every other outcome). Confirmed via a bass -sym build
// against real Remix source, not inferred. IMPORTANT: this flag is NOT
// the same as RegionAddrs::matchResetFlag above (that one is unrelated - the
// pause-menu abort combo - and is never written by this feature at all).
// See IsSaltyRunbackActive()'s doc comment for what's confirmed vs. not
// about how long this stays set.
constexpr uint32_t ADDR_SALTY_RUNBACK    = 0x8048B174;

constexpr uint32_t MI_GAME_MODE          = 0x00;
constexpr uint32_t MI_STAGE_ID           = 0x01;
constexpr uint32_t MI_TEAMS_ENABLED      = 0x02;
constexpr uint32_t MI_GAME_TYPE          = 0x03;
constexpr uint32_t MI_TIME_LIMIT         = 0x06;
constexpr uint32_t MI_STOCK_COUNT        = 0x07;
constexpr uint32_t MI_HANDICAP_MODE      = 0x08;
// SCBattleState.is_team_attack (US 0x800A4D11). Only takes effect when
// MI_TEAMS_ENABLED is also set. Remix 2.0.1 keeps it here (Global.asm).
constexpr uint32_t MI_TEAM_ATTACK        = 0x09;
constexpr uint32_t MI_DAMAGE_RATIO       = 0x0B;
// SCBattleState.item_toggles (u32 bitmask of enabled items; identical offset
// on vanilla NA/JP, 19XXTE, and Smash Remix).
constexpr uint32_t MI_ITEM_TOGGLES       = 0x0C;
constexpr uint32_t MI_GAME_STATUS        = 0x11;
constexpr uint32_t MI_ITEM_FREQUENCY     = 0x1C;
constexpr uint32_t MI_PORT_STRUCT_BASE   = 0x20;
constexpr uint32_t MI_PORT_STRUCT_STRIDE = 0x74;

// Per-port slot struct is the decomp's SCPlayerData (src/sc/sctypes.h),
// filled by the character-select screen before the match starts, so these
// are valid during the pre-match countdown too.
constexpr uint32_t PORT_CPU_LEVEL        = 0x00;
constexpr uint32_t PORT_HANDICAP         = 0x01;
constexpr uint32_t PORT_SLOT_TYPE        = 0x02;
constexpr uint32_t PORT_CHARACTER_ID     = 0x03;
// SCPlayerData.player: the team ID (0 red, 1 blue, 2 green, 3 yellow in
// Remix) in a team battle, the port index in free-for-all. The fighter's
// own team (FTStruct+0x0C) is copied from this field. SCPlayerData.team
// (0x04) is only written in team battles, so it's not used.
constexpr uint32_t PORT_TEAM             = 0x05;
constexpr uint32_t PORT_COSTUME_ID       = 0x06;
// SCPlayerData.color (SCBattlePlayerColor: 0 red, 1 blue, 2 yellow,
// 3 green, 4 CPU grey). 0x07 is SCPlayerData.shade, the alternate palette
// for duplicate characters on one team - not a team color.
constexpr uint32_t PORT_TEAM_COLOR       = 0x08;
constexpr uint32_t PORT_STOCKS_REMAINING = 0x0B;
constexpr uint32_t PORT_COMBO_DAMAGE     = 0x50;
constexpr uint32_t PORT_COMBO_HIT_COUNT  = 0x54;
constexpr uint32_t PORT_PLAYER_OBJECT    = 0x58;

constexpr uint32_t PLAYER_OBJECT_TO_STRUCT = 0x84;

constexpr uint32_t PS_ACTION_FRAME_COUNTER = 0x1C;
constexpr uint32_t PS_ACTION_STATE_ID      = 0x24;
constexpr uint32_t PS_DAMAGE_PERCENT       = 0x2C;
constexpr uint32_t PS_FACING_DIRECTION     = 0x44;
constexpr uint32_t PS_VELOCITY_X           = 0x48;
constexpr uint32_t PS_VELOCITY_Y           = 0x4C;
constexpr uint32_t PS_POSITION_PTR         = 0x78;
// A single byte (u8), NOT a u32 - confirmed via the decomp, where the very
// next byte (+0x149) is independently named `unk_ft_0x149`, a naming
// convention that literally encodes its own byte offset. +0x14A-0x14B are
// padding; +0x14C (PS_KINETIC_STATE, "ga"/Ground-Air bool below) is the
// next real field. An earlier version of this code read this as a u32,
// which - on a word-swapped emulator, where a *byte* read needs its
// address XORed with 3 to land correctly - explains the earlier symptom
// exactly (a wrong-width/wrong-swizzle read landing on the 0x14A-0x14B
// padding instead, reading a constant 0 for an entire match, both ports).
// Resets to 0 on landing, so reading 0 through most of a grounded match is
// completely normal, not a sign this is still broken.
constexpr uint32_t PS_JUMPS_USED           = 0x148;
// FTAttributes* - per-character static move data, cached once per port at
// match start (jumps_max is per-character, not universal) rather than
// re-chased every frame. See PS_ATTRIBUTES_PTR's own read site.
constexpr uint32_t PS_ATTRIBUTES_PTR       = 0x9C8;
// s32, within FTAttributes - confirmed by two independent sources
// agreeing: counting FTAttributes' fields in the decomp (all 4-byte, no
// bitfields/padding) lands on +0x64, and Smash Remix's own ASM
// independently comments this exact read ("t0 = max jumps").
constexpr uint32_t FT_ATTR_MAX_JUMPS       = 0x64;
constexpr uint32_t PS_KINETIC_STATE        = 0x14C;
// u32, FTStruct+0x18C: packed status flag bitfield; bit 0 is fp->is_hitstun.
// Verified identical across vanilla NA/JP, 19XXTE, and Smash Remix.
constexpr uint32_t PS_STATUS_FLAGS         = 0x18C;
constexpr uint32_t PS_PROCESSED_BUTTONS    = 0x1BC;
constexpr uint32_t PS_STICK_X              = 0x1C2;
constexpr uint32_t PS_STICK_Y              = 0x1C3;
constexpr uint32_t PS_HURTBOX_STATE        = 0x5BB;
// f32 (read as u32 bits), FTStruct+0x7EC: fp->damage_knockback_stack. Set on
// damage/wall-bounce hitstun (where vanilla clears fp->is_hitstun while
// hitstun_tics at +0xB1A is still live) and unconditionally cleared to 0.0F in
// ftMainSetStatus() on every action-state change.
constexpr uint32_t PS_KNOCKBACK            = 0x7EC;
// u16, FTStruct+0xB1A: low 16 bits of the fp->status_vars union (+0xB18).
// Only holds hitstun_timer while in hitstun; outside hitstun it aliases other
// status fields (including GObj* heap pointers such as Pikachu Down-B).
constexpr uint32_t PS_HITSTUN_COUNTER      = 0xB1A;
// FTStruct+0x8E8: joints[0] (TopN, the fighter's root joint) - already a DObj*,
// no extra GObj+0x74 hop. Its scale (DObj+0x40/+0x44, the same field
// ItemUpdate records) is the fighter's render size: 1.0 x Remix's Giant/Tiny
// setting normally. Remix's Size.asm (which reads this exact offset) also
// derives the ECB and ledge-grab reach from it, and Kirby's aerial up-B can
// leave it stuck above 1.0 until he respawns.
constexpr uint32_t PS_TOP_JOINT_PTR        = 0x8E8;
// s32, FTStruct+0xADC: the first word of the per-character passive_vars
// union. Samus: charge_level (0-7). DK: Giant Punch charge_level (0-10).
// Kirby: copy_id, the FTKind of the copied fighter (8 = Kirby = no copy).
// Meaningless for every other character.
constexpr uint32_t PS_PASSIVE_VAR          = 0xADC;
// s32, FTStruct+0x34: shield_health.
constexpr uint32_t PS_SHIELD_HEALTH        = 0x34;
// Low byte of special_hitstatus (s32, FTStruct+0x5AC), a GMHitStatus (0 none,
// 1 normal, 2 invincible, 3 intangible) read like PS_HURTBOX_STATE. Separate
// from the motion-script hitstatus (dodge/roll/ledge): driven by the timed
// invincible/intangible counters (respawn invincibility, wall-bounce,
// Yoshi's egg). The Star item's own star_hitstatus (+0x5B4) isn't recorded.
constexpr uint32_t PS_SPECIAL_HITSTATUS    = 0x5AF;
// f32, FTStruct+0x7E8: knockback_resist_status - temporary armor, knockback
// units subtracted from incoming knockback; cleared on every status change.
// Only Yoshi's aerial jump sets it among the original 12 (140 US / 110 JP).
constexpr uint32_t PS_KNOCKBACK_RESIST     = 0x7E8;

// GObj (universal engine object) linked lists - independent of MatchInfo,
// fixed global head pointers. See smashremix docs/ram-map.md section 10.4 -
// confirmed against the real SSB64 decompilation (VetriTheRetri/ssb-decomp-re)
// after an earlier version of that doc misdocumented GOBJ_LINK_ID as a
// 32-bit "item ID" (it's actually 4 packed single bytes; only the first,
// link_id, matters here).
//
// gGCCommonLinks is a fixed 33-entry array of *per-link_id* list heads, not
// one shared list filtered by link_id - an earlier version of this function
// walked only gGCCommonLinks[4] (the Item list) and relied on a link_id
// filter to also pick out Weapons, but structurally that list can only ever
// contain Items; Weapons (fireballs, boomerang, charge shot, PK Fire/
// Thunder, ...) live on the separate list at gGCCommonLinks[5] and were
// never actually reachable that way. See ram-map.md section 10.4 (updated).
// RegionAddrs::gcCommonLinks is gGCCommonLinks[0]; list head for link_id N is this + N*4
constexpr uint32_t GOBJ_NEXT            = 0x04;
constexpr uint32_t GOBJ_LINK_ID         = 0x0C; // u8: 3 = Fighter, 4 = Item, 5 = Weapon
constexpr uint32_t GOBJ_OBJ_PTR         = 0x74; // -> DObj (position/scale)
constexpr uint32_t GOBJ_USER_DATA_PTR   = 0x84; // -> ITStruct* (Item) or WPStruct* (Weapon)
constexpr uint8_t  GOBJ_LINK_ID_ITEM    = 4;
constexpr uint8_t  GOBJ_LINK_ID_WEAPON  = 5;
// Both ITStruct and WPStruct happen to place `kind` at the same sub-offset
// (a coincidence of parallel struct design per the ram-map, not a rule).
constexpr uint32_t IT_OR_WP_STRUCT_KIND = 0x0C; // s32: ITKind or WPKind, per GOBJ_LINK_ID
constexpr uint32_t DOBJ_POSITION_X = 0x1C;
constexpr uint32_t DOBJ_POSITION_Y = 0x20;
constexpr uint32_t DOBJ_POSITION_Z = 0x24;
// Render scale (the DObj's scale.vec.f.x/.y) - see ram-map.md section 10.4.1.
// Constant for most objects; dynamic for e.g. Samus's Charge Shot, whose
// wpSamusChargeShotProcUpdate sets x = y = gfx_size / 30 for its current
// charge level every frame while charging (docs/RMGR_SPEC.md section 5.3).
constexpr uint32_t DOBJ_SCALE_X = 0x40;
constexpr uint32_t DOBJ_SCALE_Y = 0x44;

// ITStruct+0x08 (owner_gobj) is NOT usable to detect "currently held" -
// confirmed against the decomp's itMainSetFighterRelease(): owner_gobj is
// deliberately RETAINED across the throw/drop (needed later for damage/KO
// attribution) and is only cleared by the separate, not-always-called
// itMainClearOwnerStats(). It's non-NULL for essentially an item's entire
// lifetime, held or not - an earlier version of this code used
// `owner_gobj != NULL` as a "currently held" proxy, which silently
// swallowed every thrown/dropped item for its whole flight (see git
// history for the investigation). The real per-instance flag
// (ITStruct.is_hold, a single bit inside a packed bitfield run well past
// the embedded MPCollData) doesn't have a pinned-down offset yet.
//
// What IS available today without new offset work: while held, the engine
// re-parents the item's DObj onto the holding fighter's hand-bone joint
// (lbCommonEjectTreeDObj() undoes this exactly once, in the same release
// function, writing the item's real world coordinates back), so
// GOBJ_OBJ_PTR's position reads as a small/near-zero local offset instead
// of a world coordinate for as long as it's held. IsHeldItemPosition()
// below treats "still reads as ~(0,0,0)" as the proxy for "still held" -
// imperfect (a genuinely free item passing through world-origin on all
// three axes simultaneously would be misclassified for that one frame),
// but unlike the owner_gobj proxy this one actually flips at the right
// moment. See ram-map.md section 10.4.2.
constexpr float HELD_ITEM_POSITION_EPSILON = 10.0f;

bool IsHeldItemPosition(float x, float y, float z)
{
    return std::fabs(x) < HELD_ITEM_POSITION_EPSILON &&
        std::fabs(y) < HELD_ITEM_POSITION_EPSILON &&
        std::fabs(z) < HELD_ITEM_POSITION_EPSILON;
}

// Slippi caps its own per-frame item event count at 15 (see
// rmgk-replay-file-agent-prompt.md section 4.4); reused here as a sane
// per-frame budget, mainly to bound a corrupt/cyclic list to a fixed number
// of reads rather than looping until something crashes.
constexpr int ITEM_LIST_MAX_OBJECTS = 32;

// Stage hazards. See smashremix docs/ram-map.md section 10.3 (is Whispy
// blowing) and 10.3.1 (which direction) - Dream Land's live hazard state
// lives in a fixed global that is a *union* shared by every "common
// ground" stage; these exact offsets are only valid when the current
// stage is actually Dream Land.
constexpr uint8_t  STAGE_ID_DREAM_LAND       = 0x06;
// RegionAddrs::whispyStatus: gGRCommonStruct (0x801313F0) + 0x26, Dream Land's union view
constexpr uint8_t  WHISPY_STATUS_BLOW        = 4;          // grPupupuWhispyWindStatus::Blow
// RegionAddrs::whispyLr: gGRCommonStruct + 0x2A - lr_players: 0 = blowing left, 1 = blowing right

// KSEG0, 8MB expansion-pak RDRAM window. A value outside this range means a
// pointer chase hit garbage - treat as "not currently available", not a crash.
bool IsValidRdramPointer(uint32_t ptr)
{
    return ptr >= 0x80000000u && ptr < 0x80800000u;
}

float ReadFloat(uint32_t address)
{
    uint32_t bits = m64p::Core.DebugMemRead32(address);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Walks one gGCCommonLinks[linkId] list (Items or Weapons, never mixed - see
// RegionAddrs::gcCommonLinks), invoking `visitor(objectAddress,
// userData)` for every live entry whose own link_id byte actually matches
// (defensively skipping anything else, per that list's documented
// guarantee). `userData` is that GObj's ITStruct*/WPStruct* pointer
// (GOBJ_USER_DATA_PTR), NOT validated as a real RDRAM pointer here - callers
// that dereference it must check IsValidRdramPointer() themselves.
template <typename Visitor>
void WalkGObjLinkList(uint8_t linkId, Visitor&& visitor)
{
    const uint32_t listHead = Addrs().gcCommonLinks + static_cast<uint32_t>(linkId) * 4;
    uint32_t current = m64p::Core.DebugMemRead32(listHead);
    for (int i = 0; i < ITEM_LIST_MAX_OBJECTS && IsValidRdramPointer(current); i++)
    {
        const uint32_t next = m64p::Core.DebugMemRead32(current + GOBJ_NEXT);

        const uint8_t actualLinkId = m64p::Core.DebugMemRead8(current + GOBJ_LINK_ID);
        if (actualLinkId == linkId)
        {
            const uint32_t userData = m64p::Core.DebugMemRead32(current + GOBJ_USER_DATA_PTR);
            visitor(current, userData);
        }
        // else: this list is documented to only ever contain `linkId`
        // entries - skip defensively rather than trust unexpected data.

        current = next;
    }
}

// Chases matchStruct+0x58 -> playerObject+0x84 -> playerStruct - the same
// two-hop pattern ReadPortPlayerState() needs. Returns 0 if the first hop
// (matchStruct+0x58) isn't a valid pointer; otherwise returns the second
// hop's raw value as-is, WITHOUT validating it - the caller already calls
// IsValidRdramPointer() on the result immediately, so re-checking here
// would just be redundant.
uint32_t ResolvePlayerStruct(uint32_t matchInfoPtr, int port)
{
    const uint32_t base = matchInfoPtr + MI_PORT_STRUCT_BASE +
        static_cast<uint32_t>(port) * MI_PORT_STRUCT_STRIDE;

    const uint32_t playerObject = m64p::Core.DebugMemRead32(base + PORT_PLAYER_OBJECT);
    if (!IsValidRdramPointer(playerObject))
    {
        return 0;
    }

    return m64p::Core.DebugMemRead32(playerObject + PLAYER_OBJECT_TO_STRUCT);
}

// sSYUtilsRandomSeed (src/sys/utils.c in the decomp) - vanilla SSB64 code,
// unmodified by Remix, identical across regions/versions. The single global
// seed for the whole game's RNG (a classic LCG: seed = seed*214013 +
// 2531011 mod 2^32), reused for every "random" draw anywhere (items, CPU
// decisions, hit-effect variance, damage rolls, Whispy's timing, ...) - one
// shared stream, not scoped per-mechanic. Never explicitly reset at match
// start; keeps advancing continuously from power-on, including once per
// frame per active player slot while sitting on the character-select
// screen. When the VS battle scene loads, stage setup draws from it (on
// Dream Land: Whispy's wind and blink waits, plus the background-actor
// spawner) before the recorder can look, so the value read when a file is
// opened (MatchInfo::rngSeed) is route-dependent and cannot re-simulate the
// match. The value a replayer needs is the one at the screen switch to
// kVsBattleScreenId, which Replay.cpp captures as the "scene seed".
// RegionAddrs::rngSeed

// Remix settings (Toggles.asm). Every setting - gameplay, stage, music,
// etc. - is one instance of the same struct; the address below is already
// `entry + 0x4` (the live `value` field), not the entry's own address
// (which points at `type` - `value` is the next word). All 4-byte
// big-endian words in memory; stored as u8 in the replay file since every
// range here tops out at 12. See docs/RMGR_SPEC.md for what each value
// means - this is deliberately just addresses, not semantics, to avoid
// documenting the same lookup table in two places.
//
// Gameplay Settings (31 of them):
constexpr uint32_t ADDR_REMIX_HITSTUN               = 0x804623F8;
constexpr uint32_t ADDR_REMIX_HITLAG                = 0x80462428;
constexpr uint32_t ADDR_REMIX_DI                    = 0x80462458;
constexpr uint32_t ADDR_REMIX_JAPANESE_SOUNDS       = 0x80462484;
constexpr uint32_t ADDR_REMIX_JAPANESE_STUN_SLEEP   = 0x804624BC;
constexpr uint32_t ADDR_REMIX_MOMENTUM_SLIDE        = 0x804624F8;
constexpr uint32_t ADDR_REMIX_SHIELD_STUN           = 0x80462530;
constexpr uint32_t ADDR_REMIX_Z_CANCEL              = 0x80462564;
constexpr uint32_t ADDR_REMIX_PUNISH_FAILED_Z_CANCEL = 0x80462598;
constexpr uint32_t ADDR_REMIX_IMPROVED_AI           = 0x804625D8;
constexpr uint32_t ADDR_REMIX_TRIPPING              = 0x8046260C;
constexpr uint32_t ADDR_REMIX_RAGE                  = 0x80462640;
constexpr uint32_t ADDR_REMIX_FOOTSTOOL_JUMPING     = 0x80462670;
constexpr uint32_t ADDR_REMIX_AIR_DODGING           = 0x804626AC;
constexpr uint32_t ADDR_REMIX_JAB_LOCKING           = 0x804626E0;
constexpr uint32_t ADDR_REMIX_EDGE_C_JUMPING        = 0x80462714;
constexpr uint32_t ADDR_REMIX_PERFECT_SHIELDING     = 0x8046274C;
constexpr uint32_t ADDR_REMIX_PARRYING              = 0x80462788;
constexpr uint32_t ADDR_REMIX_SPOT_DODGING          = 0x804627C0;
constexpr uint32_t ADDR_REMIX_FAST_FALL_AERIALS     = 0x804627F8;
constexpr uint32_t ADDR_REMIX_LEDGE_TRUMPING        = 0x80462834;
constexpr uint32_t ADDR_REMIX_WALL_TECHING          = 0x8046286C;
constexpr uint32_t ADDR_REMIX_CHARGE_SMASHES        = 0x804628A4;
constexpr uint32_t ADDR_REMIX_ITEM_CONTAINERS       = 0x804628DC;
constexpr uint32_t ADDR_REMIX_GAME_SPEED            = 0x80462914;
constexpr uint32_t ADDR_REMIX_SPECIAL_ZOOM          = 0x80462948;
constexpr uint32_t ADDR_REMIX_BLASTZONE_WARP        = 0x80462984;
constexpr uint32_t ADDR_REMIX_SINGLE_BUTTON_MODE    = 0x804629C4;
constexpr uint32_t ADDR_REMIX_ALL_ITEMS_R_DROP_AERIAL = 0x80462A00;
constexpr uint32_t ADDR_REMIX_MOVE_STALING          = 0x80462A44;
constexpr uint32_t ADDR_REMIX_STOPWATCH_ITEM        = 0x80462A7C;
// Stage Settings (8 of them; the ~18 named + ~170 auto-generated
// random-stage-pool toggles that follow in memory are deliberately not
// read - see docs/RMGR_SPEC.md's Known Limitations):
constexpr uint32_t ADDR_REMIX_STAGE_SELECT_LAYOUT   = 0x80466ED4;
constexpr uint32_t ADDR_REMIX_HAZARD_MODE           = 0x80466F10;
constexpr uint32_t ADDR_REMIX_WHISPY_MODE           = 0x80466F44;
constexpr uint32_t ADDR_REMIX_SAFFRON_POKEMON_RATE  = 0x80466F78;
constexpr uint32_t ADDR_REMIX_POKEMON_ANNOUNCER     = 0x80466FB8;
constexpr uint32_t ADDR_REMIX_DRAGON_KING_HUD       = 0x80466FF4;
constexpr uint32_t ADDR_REMIX_CAMERA_MODE           = 0x8046702C;
constexpr uint32_t ADDR_REMIX_YOSHI_ISLAND_CLOUD_ANIMS = 0x80467060;

// Smash Remix Global.frame_counter (monotonic VI-rate counter read by
// Global.get_random_int_safe_ and Rage smoke particles).
constexpr uint32_t ADDR_REMIX_GLOBAL_FRAME_COUNTER  = 0x8003CB30;

// Smash Remix Item.EXTENDED_ENABLED_BITMASK (high 32 bits of the 64-bit item
// switch bitmask; bit 0 = Stopwatch).
constexpr uint32_t ADDR_REMIX_EXTENDED_ITEM_TOGGLES = 0x8044571C;

// Toggles.block_head_table[0..4] on Smash Remix 2.0.1: head pointers for the
// five saved toggle lists (block_remix, block_gameplay, block_music,
// block_stage, block_pokemon). Each Menu.entry node stores u32 type at +0x00,
// u32 curr_value at +0x04, and u32 next_ptr at +0x1C.
constexpr uint32_t ADDR_REMIX_BLOCK_HEAD_TABLE      = 0x80469DEC;
constexpr size_t   REMIX_BLOCK_HEAD_COUNT           = 5;
constexpr uint32_t REMIX_MENU_ENTRY_TYPE            = 0x00;
constexpr uint32_t REMIX_MENU_ENTRY_VALUE           = 0x04;
constexpr uint32_t REMIX_MENU_ENTRY_NEXT            = 0x1C;
constexpr uint32_t REMIX_MENU_TYPE_TITLE            = 0;
constexpr uint32_t REMIX_MENU_TYPE_INPUT            = 11;
constexpr size_t   REMIX_TOGGLES_MAX_NODES          = 4096;

// Valid 4-byte-aligned KSEG0 RDRAM address with room for a 0x20-byte node
// header (reads up to node + 0x1F).
bool IsValidAlignedMenuNode(uint32_t ptr)
{
    return ptr >= 0x80000000u && ptr <= 0x807FFFE0u && (ptr & 3u) == 0u;
}

// Smash Remix 2.0.1 CharacterSelectDebugMenu per-port u32[4] override arrays
// (19 VS items, in fixed RemixSettings kind 1 order; docs/RMGR_SPEC.md 5.8).
constexpr std::array<uint32_t, 19> kRemixCssPanelAddrs = {
    0x804E0808, // 0: Shield (Shield.state_table)
    0x8050ECCC, // 1: PlayerTag (PlayerTag.enable_for_port)
    0x80506904, // 2: Visibility (CharEnvColor.state_table)
    0x804EA154, // 3: Skeleton (Skeleton.enable_for_port)
    0x80528334, // 4: ModelDisplay (Costumes.model_display_for_port)
    0x8050BEAC, // 5: InputDisplay (InputDisplay.state_table)
    0x80504F74, // 6: Size (Size.state_table)
    0x8050CD40, // 7: StockMode (StockMode.stockmode_table)
    0x8050AB20, // 8: Knockback (Knockback.state_table)
    0x8050BE9C, // 9: InputDelay (InputDelay.delay_table)
    0x8048B178, // 10: Handicap (Handicap.override_table)
    0x80453A48, // 11: StartWith (Item.start_with_item)
    0x80453CA8, // 12: TauntItem (Item.taunt_spawn_item)
    0x80443424, // 13: TauntButton (Joypad.taunt_mask_per_port)
    0x8058EF10, // 14: KirbyHat (KirbyHats.spawn_with_hat)
    0x80526D0C, // 15: DpadFunctions (DpadFunctions.dpad_macro_table)
    0x80527410, // 16: DpadControl (DpadControl.dpad_controls_table)
    0x80527438, // 17: Damage (Damage.state_table)
    0x805275D4, // 18: PoisonDmg (PoisonDmg.state_table)
};

// Smash Remix 2.0.1 scalar mode/match globals (RemixSettings kind 2).
constexpr uint32_t ADDR_REMIX_SRAM_REVISION              = 0x80444970;
constexpr uint32_t ADDR_REMIX_VS_MODE_FLAG               = 0x804F7568;
constexpr uint32_t ADDR_REMIX_TWELVE_CB_FLAG             = 0x804F7F58;
constexpr uint32_t ADDR_REMIX_KOTH_TIME                  = 0x80502304;
constexpr uint32_t ADDR_REMIX_KOTH_TEAMS                 = 0x80502308;
constexpr uint32_t ADDR_REMIX_STAMINA_TOTAL_HP           = 0x8050CE6C;
constexpr uint32_t ADDR_REMIX_STOCK_MODE_COUNT           = 0x8050CD50; // u8[4]
constexpr uint32_t ADDR_REMIX_STOCK_MODE_PREV_COUNT      = 0x8050CD54; // u8[4]
constexpr uint32_t ADDR_REMIX_TAG_TEAM_STOCKS            = 0x804FD228;
constexpr uint32_t ADDR_REMIX_SMASHKETBALL_TYPE          = 0x80503804;
constexpr uint32_t ADDR_REMIX_SMASHKETBALL_SPAWN_GOLDEN  = 0x80503808;
constexpr uint32_t ADDR_REMIX_SMASHKETBALL_WINNING_SCORE = 0x8050380C;
constexpr uint32_t ADDR_REMIX_TUG_OF_WAR_STOCKS          = 0x80504760;
constexpr uint32_t ADDR_REMIX_TUG_OF_WAR_TEAMS           = 0x80504764;
constexpr uint32_t ADDR_REMIX_TUG_OF_WAR_IS_1V1          = 0x80504788;
} // namespace

namespace ReplayMemory
{
void SetRomVariant(RomVariant variant)
{
    s_RomVariantInternal = variant;
}

bool IsInVsMatchScreen(void)
{
    return ReadCurrentScreen() == kVsBattleScreenId;
}

uint8_t ReadCurrentScreen(void)
{
    return m64p::Core.DebugMemRead8(Addrs().currentScreen);
}

int32_t ReadRngSeed(void)
{
    return static_cast<int32_t>(m64p::Core.DebugMemRead32(Addrs().rngSeed));
}

// See ADDR_SALTY_RUNBACK's own doc comment for what this flag is. Callers
// MUST treat this as a level, not an edge, and do their own 0->1
// transition detection (see Replay.cpp's OnFrame()) - two things are not
// yet confirmed and make a naive "non-zero == just happened" read unsafe:
// (1) exactly how many frames it stays non-zero (confirmed to survive
// past the immediate trigger frame, since BGM.asm reads it during the new
// match's music-init, but no exact frame count is confirmed), and (2)
// whether it's guaranteed to drop back to zero between two runbacks
// triggered back-to-back with no non-runback match end in between, or
// whether update_screen_'s _success branch just rewrites the same value 1
// - which a caller polling only the current value, not the previous one,
// would have no way to distinguish from "still the first runback".
bool IsSaltyRunbackActive(void)
{
    // Remix-only; the address is outside RDRAM on vanilla/19XXTE.
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return false;
    }
    return m64p::Core.DebugMemRead32(ADDR_SALTY_RUNBACK) != 0;
}

MatchInfo ReadMatchInfo(void)
{
    MatchInfo info{};
    info.valid = false;

    uint32_t matchInfoPtr = m64p::Core.DebugMemRead32(Addrs().matchInfoPtr);
    if (!IsValidRdramPointer(matchInfoPtr))
    {
        return info;
    }

    info.valid             = true;
    info.matchInfoPtr      = matchInfoPtr;
    info.gameMode          = m64p::Core.DebugMemRead8(matchInfoPtr + MI_GAME_MODE);
    info.stageId            = m64p::Core.DebugMemRead8(matchInfoPtr + MI_STAGE_ID);
    info.gameType            = m64p::Core.DebugMemRead8(matchInfoPtr + MI_GAME_TYPE);
    info.timeLimitMinutes    = m64p::Core.DebugMemRead8(matchInfoPtr + MI_TIME_LIMIT);
    info.stockCountSetting   = m64p::Core.DebugMemRead8(matchInfoPtr + MI_STOCK_COUNT);
    info.damageRatio         = m64p::Core.DebugMemRead8(matchInfoPtr + MI_DAMAGE_RATIO);
    info.itemToggles         = m64p::Core.DebugMemRead32(matchInfoPtr + MI_ITEM_TOGGLES);
    info.itemFrequency       = m64p::Core.DebugMemRead8(matchInfoPtr + MI_ITEM_FREQUENCY);
    info.gameStatus          = m64p::Core.DebugMemRead8(matchInfoPtr + MI_GAME_STATUS);
    info.matchWasReset       = m64p::Core.DebugMemRead8(Addrs().matchResetFlag) != 0;
    info.teamsEnabled        = m64p::Core.DebugMemRead8(matchInfoPtr + MI_TEAMS_ENABLED) != 0;
    info.handicapMode        = m64p::Core.DebugMemRead8(matchInfoPtr + MI_HANDICAP_MODE);
    info.teamAttack          = m64p::Core.DebugMemRead8(matchInfoPtr + MI_TEAM_ATTACK) != 0;
    info.rngSeed             = ReadRngSeed();
    return info;
}

PortMatchInfo ReadPortMatchInfo(uint32_t matchInfoPtr, int port)
{
    PortMatchInfo info{};
    uint32_t base = matchInfoPtr + MI_PORT_STRUCT_BASE +
        static_cast<uint32_t>(port) * MI_PORT_STRUCT_STRIDE;

    info.cpuLevel          = m64p::Core.DebugMemRead8(base + PORT_CPU_LEVEL);
    info.handicap          = m64p::Core.DebugMemRead8(base + PORT_HANDICAP);
    uint8_t slotType = m64p::Core.DebugMemRead8(base + PORT_SLOT_TYPE);
    info.slotType          = slotType;
    info.seated             = slotType != 2;
    info.isCpu               = slotType == 1;
    info.characterId          = m64p::Core.DebugMemRead8(base + PORT_CHARACTER_ID);
    info.costumeId             = m64p::Core.DebugMemRead8(base + PORT_COSTUME_ID);
    info.team                   = m64p::Core.DebugMemRead8(base + PORT_TEAM);
    info.teamColor              = m64p::Core.DebugMemRead8(base + PORT_TEAM_COLOR);
    info.stocksRemaining         = static_cast<int8_t>(m64p::Core.DebugMemRead8(base + PORT_STOCKS_REMAINING));
    info.comboDamage              = m64p::Core.DebugMemRead32(base + PORT_COMBO_DAMAGE);
    info.comboHitCount             = m64p::Core.DebugMemRead32(base + PORT_COMBO_HIT_COUNT);
    return info;
}

PortPlayerState ReadPortPlayerState(uint32_t matchInfoPtr, int port)
{
    PortPlayerState state{};
    state.valid = false;

    uint32_t playerStruct = ResolvePlayerStruct(matchInfoPtr, port);
    if (!IsValidRdramPointer(playerStruct))
    {
        return state;
    }

    state.valid               = true;
    state.actionStateId         = static_cast<uint16_t>(m64p::Core.DebugMemRead32(playerStruct + PS_ACTION_STATE_ID));
    state.actionFrameCounter    = m64p::Core.DebugMemRead32(playerStruct + PS_ACTION_FRAME_COUNTER);
    state.facingDirection        = static_cast<int32_t>(m64p::Core.DebugMemRead32(playerStruct + PS_FACING_DIRECTION));
    state.velocityX               = ReadFloat(playerStruct + PS_VELOCITY_X);
    state.velocityY                = ReadFloat(playerStruct + PS_VELOCITY_Y);
    state.groundedState              = static_cast<uint8_t>(m64p::Core.DebugMemRead32(playerStruct + PS_KINETIC_STATE));
    state.processedButtons            = m64p::Core.DebugMemRead16(playerStruct + PS_PROCESSED_BUTTONS);
    state.stickX                       = static_cast<int8_t>(m64p::Core.DebugMemRead8(playerStruct + PS_STICK_X));
    state.stickY                        = static_cast<int8_t>(m64p::Core.DebugMemRead8(playerStruct + PS_STICK_Y));
    state.hurtboxState                   = m64p::Core.DebugMemRead8(playerStruct + PS_HURTBOX_STATE);
    const uint32_t statusFlags           = m64p::Core.DebugMemRead32(playerStruct + PS_STATUS_FLAGS);
    const uint32_t knockback             = m64p::Core.DebugMemRead32(playerStruct + PS_KNOCKBACK);
    state.hitstunCounter                 = ((statusFlags & 1u) != 0u || knockback != 0u)
                                               ? m64p::Core.DebugMemRead16(playerStruct + PS_HITSTUN_COUNTER)
                                               : 0;
    state.damagePercent                    = m64p::Core.DebugMemRead32(playerStruct + PS_DAMAGE_PERCENT);
    state.characterSpecific                    = static_cast<int32_t>(m64p::Core.DebugMemRead32(playerStruct + PS_PASSIVE_VAR));
    state.shieldHealth                         = static_cast<int32_t>(m64p::Core.DebugMemRead32(playerStruct + PS_SHIELD_HEALTH));
    state.specialHitStatus                     = m64p::Core.DebugMemRead8(playerStruct + PS_SPECIAL_HITSTATUS);
    state.knockbackResist                      = ReadFloat(playerStruct + PS_KNOCKBACK_RESIST);

    // Left at 0 (not a plausible scale) if the joint pointer is unreadable,
    // rather than guessing 1.0.
    const uint32_t topJoint = m64p::Core.DebugMemRead32(playerStruct + PS_TOP_JOINT_PTR);
    if (IsValidRdramPointer(topJoint))
    {
        state.scaleX = ReadFloat(topJoint + DOBJ_SCALE_X);
        state.scaleY = ReadFloat(topJoint + DOBJ_SCALE_Y);
    }

    uint32_t positionPtr = m64p::Core.DebugMemRead32(playerStruct + PS_POSITION_PTR);
    if (IsValidRdramPointer(positionPtr))
    {
        state.positionX = ReadFloat(positionPtr + 0x00);
        state.positionY = ReadFloat(positionPtr + 0x04);
    }

    // jumps_used resets to 0 on landing and is a per-instance counter, not
    // per-character, so it's cheap to just read fresh every frame. jumps_max
    // IS per-character (FTAttributes is shared static move data), so chase
    // it here rather than hardcoding 2 - Remix also writes jumps_used ==
    // jumps_max in some places to deliberately exhaust jumps (e.g. certain
    // up-specials), so jumpsRemaining can legitimately hit 0 without that
    // many real jump inputs.
    const uint8_t jumpsUsed = m64p::Core.DebugMemRead8(playerStruct + PS_JUMPS_USED);
    const uint32_t attributesPtr = m64p::Core.DebugMemRead32(playerStruct + PS_ATTRIBUTES_PTR);
    if (IsValidRdramPointer(attributesPtr))
    {
        const int32_t jumpsMax = static_cast<int32_t>(m64p::Core.DebugMemRead32(attributesPtr + FT_ATTR_MAX_JUMPS));
        state.jumpsRemaining = jumpsMax - static_cast<int32_t>(jumpsUsed);
    }

    return state;
}

ControllerInput ReadControllerDevice(int port)
{
    ControllerInput input{};
    if (port < 0 || port >= 4)
    {
        return input;
    }

    const uint32_t base = Addrs().controllerDevices + static_cast<uint32_t>(port) * SY_CONTROLLER_STRIDE;
    input.buttons = m64p::Core.DebugMemRead16(base + SY_CONTROLLER_BUTTON_HOLD);
    input.stickX  = static_cast<int8_t>(m64p::Core.DebugMemRead8(base + SY_CONTROLLER_STICK_X));
    input.stickY  = static_cast<int8_t>(m64p::Core.DebugMemRead8(base + SY_CONTROLLER_STICK_Y));
    return input;
}

uint8_t ReadPausingPort(void)
{
    return m64p::Core.DebugMemRead8(Addrs().pausePlayer);
}

std::vector<ItemObject> ReadItemObjects(void)
{
    std::vector<ItemObject> objects;

    auto collectNonHeld = [&](uint8_t linkId)
    {
        WalkGObjLinkList(linkId, [&](uint32_t current, uint32_t userData)
        {
            int32_t kind = 0;
            if (IsValidRdramPointer(userData))
            {
                kind = static_cast<int32_t>(m64p::Core.DebugMemRead32(userData + IT_OR_WP_STRUCT_KIND));
            }

            // Position has to be read before the held-item check can even
            // run (see IsHeldItemPosition's doc comment) - an invalid DObj
            // pointer means there's no reliable position either way, so
            // skip the object entirely rather than recording a
            // meaningless (0,0,0).
            const uint32_t dObj = m64p::Core.DebugMemRead32(current + GOBJ_OBJ_PTR);
            if (!IsValidRdramPointer(dObj))
            {
                return;
            }

            const float posX = ReadFloat(dObj + DOBJ_POSITION_X);
            const float posY = ReadFloat(dObj + DOBJ_POSITION_Y);
            const float posZ = ReadFloat(dObj + DOBJ_POSITION_Z);

            if (linkId == GOBJ_LINK_ID_ITEM && IsHeldItemPosition(posX, posY, posZ))
            {
                return;
            }

            ItemObject object{};
            object.objectAddress = current;
            object.linkId        = linkId;
            object.kind          = kind;
            object.positionX     = posX;
            object.positionY     = posY;
            object.positionZ     = posZ;
            object.scaleX        = ReadFloat(dObj + DOBJ_SCALE_X);
            object.scaleY        = ReadFloat(dObj + DOBJ_SCALE_Y);
            objects.push_back(object);
        });
    };

    collectNonHeld(GOBJ_LINK_ID_ITEM);
    collectNonHeld(GOBJ_LINK_ID_WEAPON);

    return objects;
}

StageHazards ReadStageHazards(uint8_t stageId)
{
    StageHazards hazards{};
    if (stageId == STAGE_ID_DREAM_LAND)
    {
        hazards.whispyBlowing =
            m64p::Core.DebugMemRead8(Addrs().whispyStatus) == WHISPY_STATUS_BLOW;
        // Read unconditionally (cheap, single byte) even when not currently
        // blowing - the engine holds the last-decided direction steady
        // between blows too (see ram-map.md section 10.3.1), harmless to
        // read regardless; only meaningful to a caller when whispyBlowing
        // is true.
        hazards.whispyBlowingRight =
            m64p::Core.DebugMemRead8(Addrs().whispyLr) != 0;
    }
    return hazards;
}

RemixSettings ReadRemixSettings(void)
{
    RemixSettings settings{};
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return settings;
    }
    settings.hitstun             = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_HITSTUN));
    settings.hitlag              = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_HITLAG));
    settings.di                  = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_DI));
    settings.japaneseSounds      = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_JAPANESE_SOUNDS));
    settings.japaneseStunSleep   = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_JAPANESE_STUN_SLEEP));
    settings.momentumSlide       = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_MOMENTUM_SLIDE));
    settings.shieldStun          = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_SHIELD_STUN));
    settings.zCancel             = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_Z_CANCEL));
    settings.punishFailedZCancel = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_PUNISH_FAILED_Z_CANCEL));
    settings.improvedAI          = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_IMPROVED_AI));
    settings.tripping            = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_TRIPPING));
    settings.rage                = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_RAGE));
    settings.footstoolJumping    = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_FOOTSTOOL_JUMPING));
    settings.airDodging          = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_AIR_DODGING));
    settings.jabLocking          = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_JAB_LOCKING));
    settings.edgeCJumping        = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_EDGE_C_JUMPING));
    settings.perfectShielding    = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_PERFECT_SHIELDING));
    settings.parrying            = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_PARRYING));
    settings.spotDodging         = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_SPOT_DODGING));
    settings.fastFallAerials     = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_FAST_FALL_AERIALS));
    settings.ledgeTrumping       = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_LEDGE_TRUMPING));
    settings.wallTeching         = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_WALL_TECHING));
    settings.chargeSmashes       = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_CHARGE_SMASHES));
    settings.itemContainers      = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_ITEM_CONTAINERS));
    settings.gameSpeed           = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_GAME_SPEED));
    settings.specialZoom         = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_SPECIAL_ZOOM));
    settings.blastzoneWarp       = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_BLASTZONE_WARP));
    settings.singleButtonMode    = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_SINGLE_BUTTON_MODE));
    settings.allItemsRDropAerial = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_ALL_ITEMS_R_DROP_AERIAL));
    settings.moveStaling         = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_MOVE_STALING));
    settings.stopwatchItem       = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_STOPWATCH_ITEM));

    settings.stageSelectLayout    = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_STAGE_SELECT_LAYOUT));
    settings.hazardMode           = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_HAZARD_MODE));
    settings.whispyMode           = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_WHISPY_MODE));
    settings.saffronPokemonRate   = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_SAFFRON_POKEMON_RATE));
    settings.pokemonAnnouncer     = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_POKEMON_ANNOUNCER));
    settings.dragonKingHUD        = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_DRAGON_KING_HUD));
    settings.cameraMode           = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_CAMERA_MODE));
    settings.yoshiIslandCloudAnims = static_cast<uint8_t>(m64p::Core.DebugMemRead32(ADDR_REMIX_YOSHI_ISLAND_CLOUD_ANIMS));
    return settings;
}

uint32_t ReadGlobalFrameCounter(void)
{
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return 0;
    }
    return m64p::Core.DebugMemRead32(ADDR_REMIX_GLOBAL_FRAME_COUNTER);
}

uint32_t ReadExtendedItemToggles(void)
{
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return 0;
    }
    return m64p::Core.DebugMemRead32(ADDR_REMIX_EXTENDED_ITEM_TOGGLES);
}

std::vector<uint32_t> ReadRemixTogglesList(void)
{
    std::vector<uint32_t> values;
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return values;
    }

    size_t walkedNodes = 0;
    for (size_t listIdx = 0; listIdx < REMIX_BLOCK_HEAD_COUNT; listIdx++)
    {
        uint32_t node = m64p::Core.DebugMemRead32(
            ADDR_REMIX_BLOCK_HEAD_TABLE + static_cast<uint32_t>(listIdx) * 4u);
        while (node != 0)
        {
            if (!IsValidAlignedMenuNode(node))
            {
                CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                    "Replay: Remix Toggles.asm walk aborted on invalid node pointer in list " +
                    std::to_string(listIdx) + "; emitting empty RemixSettings kind 0");
                return {};
            }
            if (walkedNodes >= REMIX_TOGGLES_MAX_NODES)
            {
                CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                    "Replay: Remix Toggles.asm walk hit node limit (" +
                    std::to_string(REMIX_TOGGLES_MAX_NODES) +
                    ") in list " + std::to_string(listIdx) + "; emitting empty RemixSettings kind 0");
                return {};
            }
            walkedNodes++;

            const uint32_t type = m64p::Core.DebugMemRead32(node + REMIX_MENU_ENTRY_TYPE);
            const uint32_t val  = m64p::Core.DebugMemRead32(node + REMIX_MENU_ENTRY_VALUE);
            const uint32_t next = m64p::Core.DebugMemRead32(node + REMIX_MENU_ENTRY_NEXT);
            if (type != REMIX_MENU_TYPE_TITLE && type != REMIX_MENU_TYPE_INPUT)
            {
                values.push_back(val);
            }
            node = next;
        }
    }
    return values;
}

std::array<uint32_t, kRemixCssPanelElementCount> ReadRemixCssPanelSettings(void)
{
    std::array<uint32_t, kRemixCssPanelElementCount> values{};
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return values;
    }

    size_t outIdx = 0;
    for (uint32_t baseAddr : kRemixCssPanelAddrs)
    {
        for (uint32_t port = 0; port < 4; port++)
        {
            values[outIdx++] = m64p::Core.DebugMemRead32(baseAddr + port * 4u);
        }
    }
    return values;
}

std::array<uint32_t, kRemixModeGlobalCount> ReadRemixModeGlobals(void)
{
    std::array<uint32_t, kRemixModeGlobalCount> values{};
    if (s_RomVariantInternal != RomVariant::Remix)
    {
        return values;
    }

    values[0]  = m64p::Core.DebugMemRead32(ADDR_REMIX_SRAM_REVISION);
    values[1]  = m64p::Core.DebugMemRead32(ADDR_REMIX_VS_MODE_FLAG);
    values[2]  = m64p::Core.DebugMemRead32(ADDR_REMIX_TWELVE_CB_FLAG);
    values[3]  = m64p::Core.DebugMemRead32(ADDR_REMIX_KOTH_TIME);
    values[4]  = m64p::Core.DebugMemRead32(ADDR_REMIX_KOTH_TEAMS);
    values[5]  = m64p::Core.DebugMemRead32(ADDR_REMIX_STAMINA_TOTAL_HP);
    for (uint32_t port = 0; port < 4; port++)
    {
        values[6 + port]  = static_cast<uint32_t>(m64p::Core.DebugMemRead8(ADDR_REMIX_STOCK_MODE_COUNT + port));
        values[10 + port] = static_cast<uint32_t>(m64p::Core.DebugMemRead8(ADDR_REMIX_STOCK_MODE_PREV_COUNT + port));
    }
    values[14] = m64p::Core.DebugMemRead32(ADDR_REMIX_TAG_TEAM_STOCKS);
    values[15] = m64p::Core.DebugMemRead32(ADDR_REMIX_SMASHKETBALL_TYPE);
    values[16] = m64p::Core.DebugMemRead32(ADDR_REMIX_SMASHKETBALL_SPAWN_GOLDEN);
    values[17] = m64p::Core.DebugMemRead32(ADDR_REMIX_SMASHKETBALL_WINNING_SCORE);
    values[18] = m64p::Core.DebugMemRead32(ADDR_REMIX_TUG_OF_WAR_STOCKS);
    values[19] = m64p::Core.DebugMemRead32(ADDR_REMIX_TUG_OF_WAR_TEAMS);
    values[20] = m64p::Core.DebugMemRead32(ADDR_REMIX_TUG_OF_WAR_IS_1V1);
    values[21] = m64p::Core.DebugMemRead32(ADDR_SALTY_RUNBACK);
    return values;
}
} // namespace ReplayMemory
